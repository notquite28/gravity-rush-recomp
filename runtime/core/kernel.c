/* kernel.c — threads (host thread per guest thread), TLS, time, memblocks, process/misc kernel. */
#ifdef __ANDROID__
#  ifndef _GNU_SOURCE
#    define _GNU_SOURCE 1
#  endif
#endif
#include "rt.h"
#include "rt_setjmp.h"
#include "../platform.h"
#include <stdlib.h>
#include <time.h>
#include <errno.h>
#ifndef _WIN32
#include <sched.h>
#endif
#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#else
#  include <unistd.h>
#endif

pthread_mutex_t g_klock = PTHREAD_MUTEX_INITIALIZER;
volatile int g_process_exit;
static int g_exit_code;
static KThread *g_threads;          /* all threads (protected by g_klock) */
static pthread_cond_t g_exit_cv = PTHREAD_COND_INITIALIZER;

/* ---------------- time ---------------- */
static uint64_t g_t0;
uint64_t rt_time_us(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq;
    LARGE_INTEGER now;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    uint64_t us = (uint64_t)((double)now.QuadPart * 1e6 / (double)freq.QuadPart);
#else
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t us = (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
#endif
    if (!g_t0) g_t0 = us - 1;
    return us - g_t0 + 10000000ull;   /* start at 10s so "time since boot" never looks like 0 */
}

static void host_sleep_us(uint64_t us) {
#ifdef _WIN32
    if (us >= 2000) Sleep((DWORD)(us / 1000));
    else if (us) { uint64_t e = rt_time_us() + us; while (rt_time_us() < e) SwitchToThread(); }
    else SwitchToThread();
#else
    struct timespec ts = { (time_t)(us / 1000000u), (long)(us % 1000000u) * 1000 };
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
#endif
}

/* Guest spin loops (see GSPIN in guest.h): called every 1024 iterations with level = iterations/1024.
 * The first ~65k iterations are free; then yield; after long spins sleep briefly so idle Havok workers
 * (lock-free "decrement if positive" semaphore spin) do not burn a core / starve the other threads. */
void rt_spin_wait(uint32_t level) {
    if (level < 64) return;
    if (level < 2048) {                       /* 65k..2M iterations: just give the core away */
#ifdef _WIN32
        SwitchToThread();
#else
        sched_yield();
#endif
        return;
    }
    /* > ~2M iterations (several ms) of pure spinning: the thread is idle (e.g. Havok worker between physics jobs) */
#ifdef _WIN32
    static __thread HANDLE tm; 
    if (!tm) tm = CreateWaitableTimerExW(NULL, NULL, 0x2 /*HIGH_RESOLUTION*/, TIMER_ALL_ACCESS);
    if (tm) { LARGE_INTEGER due; due.QuadPart = -1000; /* 100 us */ SetWaitableTimer(tm, &due, 0, NULL, NULL, FALSE); WaitForSingleObject(tm, 5); }
    else SwitchToThread();
#else
    struct timespec ts = { 0, 50000 };
    nanosleep(&ts, NULL);
#endif
}

/* absolute deadline for pthread_cond_timedwait (CLOCK_REALTIME based) */
static struct timespec deadline_ts(uint64_t us) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t ns = (uint64_t)ts.tv_nsec + (us % 1000000u) * 1000u;
    ts.tv_sec += (time_t)(us / 1000000u + ns / 1000000000u);
    ts.tv_nsec = (long)(ns % 1000000000u);
    return ts;
}

/* Wait on cv (g_klock held). timeout_ptr: guest SceUInt32* µs or 0 (infinite).
 * Returns 0 when woken, 1 on timeout. Writes the remaining time back like the Vita does. */
int kwait(pthread_cond_t *cv, uint32_t timeout_ptr, GuestCtx *c, uint64_t *deadline) {
    (void)c;
    if (!timeout_ptr) { pthread_cond_wait(cv, &g_klock); return 0; }
    uint64_t now = rt_time_us();
    if (!*deadline) *deadline = now + rt_r32_g(timeout_ptr);
    if (now >= *deadline) { rt_w32_g(timeout_ptr, 0); return 1; }
    struct timespec ts = deadline_ts(*deadline - now);
    int r = pthread_cond_timedwait(cv, &g_klock, &ts);
    now = rt_time_us();
    rt_w32_g(timeout_ptr, now >= *deadline ? 0 : (uint32_t)(*deadline - now));
    if (r == ETIMEDOUT || now >= *deadline) { rt_w32_g(timeout_ptr, 0); return 1; }
    return 0;
}

/* ---------------- TLS ---------------- */
#define KTLS_SIZE 0x800u
uint32_t kthread_alloc_tls(void) {
    uint32_t msz = (g_eboot.tls_memsz + 15) & ~15u;
    uint32_t blk = rt_galloc(KTLS_SIZE + msz + 16, 16);
    uint32_t tp = blk + KTLS_SIZE;
    if (g_eboot.tls_init && g_eboot.tls_filesz) memcpy(g_mem + tp, g_mem + g_eboot.tls_init, g_eboot.tls_filesz);
    return tp;
}
static void tls_slot_set(uint32_t tp, int idx, uint32_t v) { rt_w32_g(tp - KTLS_SIZE + 4u * (uint32_t)idx, v); }

/* ---------------- threads ---------------- */
static __thread KThread *t_self;
KThread *kthread_self(void) { return t_self; }

static KThread *kt_get(int32_t uid) {
    if (uid == 0) return t_self;
    return (KThread *)rt_uid_get(uid, UID_THREAD);
}

int32_t kthread_create(const char *name, uint32_t entry, int prio, uint32_t stack, uint32_t attr, uint32_t affinity) {
    KThread *t = (KThread *)calloc(1, sizeof *t);
    snprintf(t->name, sizeof t->name, "%s", name ? name : "thread");
    t->entry = entry; t->init_prio = t->prio = (uint32_t)prio; t->attr = attr; t->affinity = affinity;
    if (stack < 0x1000) stack = 0x1000;
    t->stack_size = (stack + 0xfff) & ~0xfffu;
    t->stack_base = mem_region_alloc(0, t->stack_size, 0x1000);
    if (!t->stack_base) { free(t); return (int32_t)SCE_KERNEL_ERROR_NO_MEMORY; }
    t->tls_block = kthread_alloc_tls();
    pthread_cond_init(&t->cv, NULL);
    t->uid = rt_uid_alloc(t, UID_THREAD);
    uint32_t tp = t->tls_block;
    tls_slot_set(tp, 1, (uint32_t)t->uid);
    tls_slot_set(tp, 2, t->stack_base + t->stack_size);
    tls_slot_set(tp, 3, t->stack_base);
    tls_slot_set(tp, 6, 0xFEFA7314u);
    tls_slot_set(tp, 7, 0x5E1EC7EDu);
    tls_slot_set(tp, 8, t->prio);
    tls_slot_set(tp, 9, affinity << 16);
    pthread_mutex_lock(&g_klock);
    t->next = g_threads; g_threads = t;
    pthread_mutex_unlock(&g_klock);
    RT_LOGI("thread create '%s' uid %08x entry %08x prio %d stack %x@%08x", t->name, (unsigned)t->uid, entry, prio, t->stack_size, t->stack_base);
    return t->uid;
}

static void thread_finish(KThread *t, int32_t status) {
    pthread_mutex_lock(&g_klock);
    t->exit_status = status;
    t->state = 2;
    pthread_cond_broadcast(&t->cv);
    pthread_cond_broadcast(&g_exit_cv);
    pthread_mutex_unlock(&g_klock);
}


/* ---------------- host thread tuning (Android): names, nice, CPU affinity ---------------- */
#ifdef __ANDROID__
#  include <sched.h>
#  include <sys/resource.h>
#  include <sys/prctl.h>
#  include <sys/syscall.h>
static uint64_t g_mask_fast, g_mask_top;   /* cores >= 70% / >= 90% of the fastest core's max frequency */
static pthread_once_t g_topo_once = PTHREAD_ONCE_INIT;
static void topo_init(void) {
    long ncpu = sysconf(_SC_NPROCESSORS_CONF); if (ncpu > 64) ncpu = 64;
    long f[64]; long fmax = 0;
    for (long i = 0; i < ncpu; i++) {
        char p[96]; snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%ld/cpufreq/cpuinfo_max_freq", i);
        FILE *fp = fopen(p, "r"); f[i] = 0;
        if (fp) { if (fscanf(fp, "%ld", &f[i]) != 1) f[i] = 0; fclose(fp); }
        if (f[i] > fmax) fmax = f[i];
    }
    char buf[256]; int o = 0;
    for (long i = 0; i < ncpu; i++) {
        if (!fmax) { g_mask_fast |= 1ull << i; g_mask_top |= 1ull << i; continue; }
        if (f[i] * 10 >= fmax * 7) g_mask_fast |= 1ull << i;
        if (f[i] * 10 >= fmax * 9) g_mask_top |= 1ull << i;
        o += snprintf(buf + o, sizeof buf - (size_t)o, " cpu%ld=%ldMHz", i, f[i] / 1000);
    }
    if (!g_mask_fast) g_mask_fast = ~0ull;
    if (!g_mask_top) g_mask_top = g_mask_fast;
    RT_LOGI("cpu topology:%s -> fast mask %llx, top mask %llx", buf, (unsigned long long)g_mask_fast, (unsigned long long)g_mask_top);
}
static void set_affinity(uint64_t m) {
    cpu_set_t set; CPU_ZERO(&set);
    for (int i = 0; i < 64; i++) if (m & (1ull << i)) CPU_SET(i, &set);
    sched_setaffinity(0, sizeof set, &set);
}
/* class: 0 = other, 1 = critical (main/draw/gfx/display), 2 = audio, 3 = background */
static void thread_tune(const char *name, uint32_t prio) {
    pthread_once(&g_topo_once, topo_init);
    int cls = 0, nice_v = 0; uint64_t mask = g_mask_fast;
    if (!strcmp(name, "GraviteMain") || !strcmp(name, "DrawThread")) { cls = 1; nice_v = -8; mask = g_mask_top; }
    else if (!strcmp(name, "SceGxmDisplayQueue") || !strncmp(name, "Gfx::", 5)) { cls = 1; nice_v = -6; }
    else if (!strncmp(name, "sndx", 4) || !strcmp(name, "SoundTick") || !strncmp(name, "MovieAudio", 10)) { cls = 2; nice_v = -4; }
    else if (!strncmp(name, "Background", 10) || !strncmp(name, "savedata", 8) || !strncmp(name, "FIOS2", 5)) { cls = 3; nice_v = 4; }
    else if (prio <= 150) nice_v = -2;
    char nm[16]; snprintf(nm, sizeof nm, "%s", name);
    prctl(PR_SET_NAME, nm, 0, 0, 0);
    set_affinity(mask);
    int r = setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), nice_v);
    static int logged_fail;
    if (r != 0 && !logged_fail++) RT_LOGW("setpriority(%d) failed (errno %d): thread priorities unavailable on this device", nice_v, errno);
    RT_LOGI("thread tune '%s' class %d nice %d mask %llx%s", name, cls, nice_v, (unsigned long long)mask, r ? " (nice failed)" : "");
}
#else
static void thread_tune(const char *name, uint32_t prio) { (void)name; (void)prio; }
#endif

typedef struct { intptr_t jb[RT_SJ_WORDS]; } ExitJmp;
static __thread ExitJmp *t_exitjmp;

static void *thread_main(void *arg) {
    KThread *t = (KThread *)arg;
    t_self = t;
    thread_tune(t->name, t->prio);
    GuestCtx *c = &t->ctx;
    rt_ctx_bind(c);
    ExitJmp ej; t_exitjmp = &ej;
    if (RT_SJ_SET(ej.jb) == 0) {
        rt_log(RT_LOG_INFO, "thread '%s' start entry %08x", t->name, t->entry);
        uint32_t r = rt_call_guest(c, t->entry, 2, t->arg_len, t->arg_ptr);
        rt_log(RT_LOG_INFO, "thread '%s' returned %08x", t->name, r);
        thread_finish(t, (int32_t)r);
    }
    return NULL;
}

static void ctx_init(KThread *t) {
    GuestCtx *c = &t->ctx;
    memset(c, 0, sizeof *c);
    c->mem = g_mem;
    c->thread = t;
    c->tls = t->tls_block;
    c->r[13] = t->stack_base + t->stack_size;
    c->fpscr = 0x03000000;   /* RunFast-ish: FZ + DN as on the Vita user default */
}

int kthread_start(int32_t uid, uint32_t arglen, uint32_t argp) {
    KThread *t = kt_get(uid);
    if (!t) return (int)SCE_KERNEL_ERROR_UNKNOWN_UID;
    pthread_mutex_lock(&g_klock);
    if (t->state == 1) { pthread_mutex_unlock(&g_klock); return (int)SCE_KERNEL_ERROR_NOT_DORMANT; }
    t->state = 1;
    pthread_mutex_unlock(&g_klock);
    ctx_init(t);
    t->arg_len = 0; t->arg_ptr = 0;
    if (argp && arglen) {
        uint32_t sp = (t->ctx.r[13] - ((arglen + 15) & ~15u));
        memcpy(g_mem + sp, g_mem + argp, arglen);
        t->ctx.r[13] = sp;
        t->arg_len = arglen; t->arg_ptr = sp;
    }
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 32u << 20);   /* generated code can recurse deeply */
    int r = pthread_create(&t->host, &a, thread_main, t);
    pthread_attr_destroy(&a);
    if (r) { RT_LOGE("pthread_create failed %d", r); return (int)SCE_KERNEL_ERROR_ERROR; }
    pthread_detach(t->host);
    return 0;
}

void kthread_run_main(void) {
    int32_t uid = kthread_create(g_eboot.main_name, g_eboot.module_start, (int)g_eboot.main_prio,
                                 g_eboot.main_stack, g_eboot.main_attr, g_eboot.main_affinity);
    /* module_start(SceSize args, void *argp): the eboot gets the argument block (none for us) */
    kthread_start(uid, 0, 0);
}

int kthread_wait_all(void) {
    /* host main thread: pump platform events until the process exits */
    while (!g_process_exit) {
        plat_pump_events();
        if (plat_should_quit()) { RT_LOGI("quit requested by platform"); rt_process_exit(0); break; }
        host_sleep_us(4000);
    }
    return g_exit_code;
}

void rt_process_exit(int code) {
    RT_LOGI("process exit (%d)", code);
    g_exit_code = code;
    g_process_exit = 1;
}

/* ---------------- exports: threads ---------------- */
static void k_CreateThread(GuestCtx *c) {
    /* (name, entry, initPriority, stackSize, attr, cpuAffinityMask, option) */
    int prio = (int)ARG(2);
    if (prio > 0x10000000 || prio < 0) prio = 160;   /* SCE_KERNEL_DEFAULT_PRIORITY_USER relative values */
    RET(kthread_create(G2HS(ARG(0)), ARG(1), prio, ARG(3), ARG(4), ARG(5)));
}
static void k_StartThread(GuestCtx *c) { RET(kthread_start((int32_t)ARG(0), ARG(1), ARG(2))); }
void kthread_exit_current(int32_t status) {
    KThread *t = t_self;
    RT_LOGI("thread '%s' exit %d", t ? t->name : "?", (int)status);
    if (t) thread_finish(t, status);
    if (t_exitjmp) RT_SJ_LONG(t_exitjmp->jb);
    pthread_exit(NULL);
}
static void k_ExitThread(GuestCtx *c) { kthread_exit_current((int32_t)ARG(0)); }
static void k_DeleteThread(GuestCtx *c) {
    KThread *t = kt_get((int32_t)ARG(0));
    if (!t) { RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    if (t->state == 1) { RET(SCE_KERNEL_ERROR_NOT_DORMANT); return; }
    rt_uid_free(t->uid);   /* ponytail: KThread + stack leaked (rare) */
    RET(0);
}
static void k_ExitDeleteThread(GuestCtx *c) { k_ExitThread(c); }
static void k_DelayThread(GuestCtx *c) { KThread *t = t_self; if (t) t->wait_kind = "delay"; host_sleep_us(ARG(0)); if (t) t->wait_kind = NULL; RET(0); }
static void k_WaitThreadEnd(GuestCtx *c) {
    KThread *t = kt_get((int32_t)ARG(0));
    if (!t) { RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    /* thid 0 / own uid would wait for ourselves forever; the Vita kernel rejects it (avPlayer Close waits on a
     * never-created decoder thread slot == 0 when a movie was opened but never started) */
    if (t == t_self) { RET(SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID); return; }
    uint64_t dl = 0; int to = 0;
    pthread_mutex_lock(&g_klock);
    while (t->state == 1 && !(to = kwait(&t->cv, ARG(2), c, &dl))) {}
    int32_t st = t->exit_status;
    int dead = t->state != 1;
    pthread_mutex_unlock(&g_klock);
    if (!dead) { RET(SCE_KERNEL_ERROR_WAIT_TIMEOUT); return; }
    if (ARG(1)) W32(c, ARG(1), st);
    RET(st);
}
static void k_GetThreadId(GuestCtx *c) { RET(t_self ? t_self->uid : 0); }
static void k_GetThreadInfo(GuestCtx *c) {
    KThread *t = kt_get((int32_t)ARG(0));
    uint32_t p = ARG(1);
    if (!t || !p) { RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    uint32_t size = R32(c, p);
    memset(G2H(p + 4), 0, size > 4 ? size - 4 : 0);
    W32(c, p + 4, 0x10001);
    snprintf((char *)G2H(p + 8), 32, "%s", t->name);
    W32(c, p + 0x28, t->attr);
    W32(c, p + 0x2c, t->state == 1 ? (t == t_self ? 1 : 8) : t->state == 2 ? 0x10 : 0x10);
    W32(c, p + 0x30, t->entry);
    W32(c, p + 0x34, t->stack_base);
    W32(c, p + 0x38, t->stack_size);
    W32(c, p + 0x3c, t->init_prio);
    W32(c, p + 0x40, t->prio);
    W32(c, p + 0x44, t->affinity);
    W32(c, p + 0x48, t->affinity);
    RET(0);
}
static void k_GetThreadCurrentPriority(GuestCtx *c) { RET(t_self ? t_self->prio : 160); }
static void k_ChangeThreadPriority(GuestCtx *c) {
    KThread *t = kt_get((int32_t)ARG(0)); if (t) t->prio = ARG(1); RET(0);
}
static void k_ChangeThreadVfpException(GuestCtx *c) { RET(0); }
static void k_GetProcessTimeWide(GuestCtx *c) { RET64(rt_time_us()); }
static void k_GetProcessTimeLow(GuestCtx *c) { RET((uint32_t)rt_time_us()); }
static void k_GetProcessTime(GuestCtx *c) { if (ARG(0)) W64(c, ARG(0), rt_time_us()); RET(0); }
static void k_GetSystemTimeWide(GuestCtx *c) { RET64(rt_time_us()); }
static void k_PowerTick(GuestCtx *c) { RET(0); }
static void k_GetTLSAddr(GuestCtx *c) { RET(c->tls - KTLS_SIZE + 4u * (ARG(0) & 0xff)); }
static void k_CheckCallback(GuestCtx *c) { RET(0); }
static void k_GetProcessId(GuestCtx *c) { RET(0x10001); }

/* ---------------- memblocks ---------------- */
typedef struct { uint32_t base, size, type; char name[32]; int region; } MemBlock;
static void k_AllocMemBlock(GuestCtx *c) {
    /* (name, type, size, opt) */
    uint32_t type = ARG(1), size = ARG(2);
    int region = 0; uint32_t align = 0x1000;
    switch (type) {
    case 0x09408060: region = 1; align = 0x40000; break;   /* USER_CDRAM_RW */
    case 0x0C208060: region = 0; align = 0x1000; break;    /* USER_RW */
    case 0x0C20D060: region = 0; align = 0x1000; break;    /* USER_RW_UNCACHE */
    case 0x0C80D060: region = 0; align = 0x100000; break;  /* USER_MAIN_PHYCONT_NC_RW */
    case 0x0D808060: region = 0; align = 0x100000; break;  /* USER_MAIN_PHYCONT_RW */
    default: RT_LOGW("AllocMemBlock: unknown type %08x, using USER_RW", type);
    }
    if (ARG(3)) {   /* SceKernelAllocMemBlockOpt: size, attr, alignment */
        uint32_t attr = R32(c, ARG(3) + 4);
        if (attr & 4) { uint32_t al = R32(c, ARG(3) + 8); if (al > align) align = al; }
    }
    MemBlock *b = (MemBlock *)calloc(1, sizeof *b);
    b->base = mem_region_alloc(region, size, align);
    if (!b->base) { free(b); RET(SCE_KERNEL_ERROR_NO_MEMORY); return; }
    b->size = size; b->type = type; b->region = region;
    snprintf(b->name, sizeof b->name, "%s", G2HS(ARG(0)) ? G2HS(ARG(0)) : "");
    int32_t uid = rt_uid_alloc(b, UID_MEMBLOCK);
    RT_LOGI("AllocMemBlock '%s' type %08x size %x -> %08x uid %08x", b->name, type, size, b->base, (unsigned)uid);
    RET(uid);
}
static void k_FreeMemBlock(GuestCtx *c) {
    MemBlock *b = (MemBlock *)rt_uid_get((int32_t)ARG(0), UID_MEMBLOCK);
    if (!b) { RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    mem_region_free(b->base);
    rt_uid_free((int32_t)ARG(0));
    free(b);
    RET(0);
}
static void k_GetMemBlockBase(GuestCtx *c) {
    MemBlock *b = (MemBlock *)rt_uid_get((int32_t)ARG(0), UID_MEMBLOCK);
    if (!b) { RET(SCE_KERNEL_ERROR_UNKNOWN_UID); return; }
    W32(c, ARG(1), b->base);
    RET(0);
}
static void k_GetFreeMemorySize(GuestCtx *c) {
    /* SceKernelFreeMemorySizeInfo { size, size_user, size_cdram, size_phycont } */
    uint32_t p = ARG(0);
    if (p) { W32(c, p + 4, 200u << 20); W32(c, p + 8, 100u << 20); W32(c, p + 12, 20u << 20); }
    RET(0);
}

/* ---------------- sceClib (SceLibKernel string helpers) are in libc.c ---------------- */

const RtExport rt_exports_core_kernel[] = {
    E(sceKernelCreateThread, k_CreateThread),
    E(sceKernelStartThread, k_StartThread),
    E(sceKernelExitThread, k_ExitThread),
    E(sceKernelDeleteThread, k_DeleteThread),
    E(sceKernelExitDeleteThread, k_ExitDeleteThread),
    E(sceKernelDelayThread, k_DelayThread),
    E(sceKernelDelayThreadCB, k_DelayThread),
    E(sceKernelWaitThreadEnd, k_WaitThreadEnd),
    E(sceKernelWaitThreadEndCB, k_WaitThreadEnd),
    E(sceKernelGetThreadId, k_GetThreadId),
    E(sceKernelGetThreadInfo, k_GetThreadInfo),
    E(sceKernelGetThreadCurrentPriority, k_GetThreadCurrentPriority),
    E(ksceKernelGetThreadCurrentPriority, k_GetThreadCurrentPriority),
    E(sceKernelChangeThreadPriority, k_ChangeThreadPriority),
    E(sceKernelChangeThreadVfpException, k_ChangeThreadVfpException),
    E(sceKernelGetProcessTimeWide, k_GetProcessTimeWide),
    E(sceKernelGetProcessTimeLow, k_GetProcessTimeLow),
    E(sceKernelGetProcessTime, k_GetProcessTime),
    E(sceKernelGetSystemTimeWide, k_GetSystemTimeWide),
    E(sceKernelPowerTick, k_PowerTick),
    E(sceKernelGetTLSAddr, k_GetTLSAddr),
    E(sceKernelCheckCallback, k_CheckCallback),
    E(sceKernelGetProcessId, k_GetProcessId),
    E(sceKernelAllocMemBlock, k_AllocMemBlock),
    E(sceKernelFreeMemBlock, k_FreeMemBlock),
    E(sceKernelGetMemBlockBase, k_GetMemBlockBase),
    E(sceKernelGetFreeMemorySize, k_GetFreeMemorySize),
    { 0, 0, 0 }
};

/* ---------------- diagnostics: thread dump + watchdog ---------------- */
void kthread_dump_all(const char *why) {
    uint64_t now = rt_time_us();
    rt_log(RT_LOG_INFO, "==== thread dump (%s) ====", why);
    pthread_mutex_lock(&g_klock);
    for (KThread *t = g_threads; t; t = t->next) {
        const char *st = t->state == 0 ? "dormant" : t->state == 1 ? "running" : "dead";
        rt_log(RT_LOG_INFO, "  %-28s uid %08x %-7s prio %3u | %s%s%08x | last import %s lr=%08x %.1fs ago | sp=%08x lr=%08x",
               t->name, (unsigned)t->uid, st, t->prio,
               t->wait_kind ? "WAIT " : "", t->wait_kind ? t->wait_kind : "", t->wait_kind ? t->wait_obj : 0,
               t->last_nid ? imports_name(t->last_nid) : "-", t->last_lr, t->last_t ? (now - t->last_t) / 1e6 : 0.0,
               t->ctx.r[13], t->ctx.r[14]);
    }
    pthread_mutex_unlock(&g_klock);
}

static void *watchdog_main(void *arg) {
    (void)arg;
    const char *e = getenv("GR_WATCHDOG");
    int interval = e ? atoi(e) : 30;
    char trig[1200]; snprintf(trig, sizeof trig, "%s/dump_threads", io_data_root());
    uint64_t last = rt_time_us();
    while (!g_process_exit) {
        host_sleep_us(500000);
        FILE *f = fopen(trig, "r");
        if (f) { fclose(f); remove(trig); kthread_dump_all("on demand"); }
        if (interval > 0 && rt_time_us() - last >= (uint64_t)interval * 1000000u) { last = rt_time_us(); kthread_dump_all("periodic"); }
    }
    return NULL;
}

/* ---------------- perf sampler: where do the guest threads spend their time? ----------------
 * Every 50 ms each running guest thread is classified as: waiting (kernel object wait / delay), inside an import
 * (sceGxm*, sceDisplay*, I/O ... that blocks in our runtime), or executing recompiled guest code. Every GR_PERF seconds
 * (default 10, 0 = off) the busiest threads are logged with their host CPU usage. */
#if defined(__linux__)
#include <sys/resource.h>
#define PF_MAXT 64
typedef struct {
    int32_t uid; char name[32]; uint64_t cpu_prev_ns; uint32_t n, guest;
    struct { const char *k; uint32_t cnt; } wait[6];
    struct { uint32_t nid; uint32_t cnt; } imp[6];
    uint32_t cpu_pct10; int used;
} PfT;
static PfT g_pf[PF_MAXT];
static void pf_add_wait(PfT *p, const char *k) {
    int free_i = -1;
    for (int i = 0; i < 6; i++) { if (p->wait[i].k == k) { p->wait[i].cnt++; return; } if (!p->wait[i].k && free_i < 0) free_i = i; }
    if (free_i >= 0) { p->wait[free_i].k = k; p->wait[free_i].cnt = 1; }
}
static void pf_add_imp(PfT *p, uint32_t nid) {
    int free_i = -1;
    for (int i = 0; i < 6; i++) { if (p->imp[i].nid == nid) { p->imp[i].cnt++; return; } if (!p->imp[i].nid && free_i < 0) free_i = i; }
    if (free_i >= 0) { p->imp[free_i].nid = nid; p->imp[free_i].cnt = 1; }
}
static int pf_cmp(const void *a, const void *b) { return (int)((const PfT *)b)->cpu_pct10 - (int)((const PfT *)a)->cpu_pct10; }
static void pf_report(double secs) {
    PfT sorted[PF_MAXT]; int n = 0;
    for (int i = 0; i < PF_MAXT; i++) if (g_pf[i].used && g_pf[i].n) sorted[n++] = g_pf[i];
    qsort(sorted, (size_t)n, sizeof sorted[0], pf_cmp);
    struct rusage ru; getrusage(RUSAGE_SELF, &ru);
    static double last_cpu; double cpu = ru.ru_utime.tv_sec + ru.ru_utime.tv_usec * 1e-6 + ru.ru_stime.tv_sec + ru.ru_stime.tv_usec * 1e-6;
    rt_log(RT_LOG_INFO, "PERF %.1fs window: process CPU %.0f%% of one core (user+sys), %d guest threads sampled", secs, (cpu - last_cpu) / secs * 100.0, n);
    last_cpu = cpu;
    for (int i = 0; i < n && i < 14; i++) {
        PfT *p = &sorted[i];
        char line[400]; int o = snprintf(line, sizeof line, "PERF   %-26s cpu %3u.%u%% | guest-code %3u%%", p->name, p->cpu_pct10 / 10, p->cpu_pct10 % 10, p->guest * 100 / p->n);
        for (int k = 0; k < 3; k++) {   /* top 3 imports and top 3 waits */
            int best = -1; uint32_t bc = 0;
            for (int j = 0; j < 6; j++) if (p->imp[j].nid && p->imp[j].cnt > bc) { bc = p->imp[j].cnt; best = j; }
            if (best < 0) break;
            o += snprintf(line + o, sizeof line - (size_t)o, " | %s %u%%", imports_name(p->imp[best].nid), p->imp[best].cnt * 100 / p->n);
            p->imp[best].nid = 0;
        }
        for (int k = 0; k < 3; k++) {
            int best = -1; uint32_t bc = 0;
            for (int j = 0; j < 6; j++) if (p->wait[j].k && p->wait[j].cnt > bc) { bc = p->wait[j].cnt; best = j; }
            if (best < 0) break;
            o += snprintf(line + o, sizeof line - (size_t)o, " | wait:%s %u%%", p->wait[best].k, p->wait[best].cnt * 100 / p->n);
            p->wait[best].k = NULL;
        }
        rt_log(RT_LOG_INFO, "%s", line);
    }
    for (int i = 0; i < PF_MAXT; i++) { PfT *p = &g_pf[i]; if (p->used) { p->n = p->guest = 0; memset(p->wait, 0, sizeof p->wait); memset(p->imp, 0, sizeof p->imp); } }
}
static void *perf_main(void *arg) {
    int interval = (int)(intptr_t)arg;
    uint64_t t_last = rt_time_us();
    while (!g_process_exit) {
        host_sleep_us(50000);
        pthread_mutex_lock(&g_klock);
        for (KThread *t = g_threads; t; t = t->next) {
            if (t->state != 1) continue;
            PfT *p = NULL;
            for (int i = 0; i < PF_MAXT; i++) if (g_pf[i].used && g_pf[i].uid == t->uid) { p = &g_pf[i]; break; }
            if (!p) for (int i = 0; i < PF_MAXT; i++) if (!g_pf[i].used) { p = &g_pf[i]; memset(p, 0, sizeof *p); p->used = 1; p->uid = t->uid; snprintf(p->name, sizeof p->name, "%s", t->name); break; }
            if (!p) continue;
            p->n++;
            const char *wk = t->wait_kind; uint32_t in = t->in_nid;
            if (wk) pf_add_wait(p, wk); else if (in) pf_add_imp(p, in); else p->guest++;
        }
        pthread_mutex_unlock(&g_klock);
        uint64_t now = rt_time_us();
        if (now - t_last >= (uint64_t)interval * 1000000u) {
            double secs = (double)(now - t_last) / 1e6; t_last = now;
            pthread_mutex_lock(&g_klock);
            for (KThread *t = g_threads; t; t = t->next) {
                if (t->state != 1) continue;
                for (int i = 0; i < PF_MAXT; i++) if (g_pf[i].used && g_pf[i].uid == t->uid) {
                    clockid_t cid; struct timespec ts;
                    if (pthread_getcpuclockid(t->host, &cid) == 0 && clock_gettime(cid, &ts) == 0) {
                        uint64_t ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
                        g_pf[i].cpu_pct10 = (uint32_t)((double)(ns - g_pf[i].cpu_prev_ns) / (secs * 1e9) * 1000.0);
                        g_pf[i].cpu_prev_ns = ns;
                    }
                }
            }
            pthread_mutex_unlock(&g_klock);
            pf_report(secs);
        }
    }
    return NULL;
}
static void perf_start(void) {
    const char *e = getenv("GR_PERF");
    int interval = e ? atoi(e) : 10;
    if (interval <= 0) return;
    pthread_t th;
    if (pthread_create(&th, NULL, perf_main, (void *)(intptr_t)interval) == 0) pthread_detach(th);
}
#else
static void perf_start(void) {}
#endif
void watchdog_start(void) {
    perf_start();
    pthread_t th;
    if (pthread_create(&th, NULL, watchdog_main, NULL) == 0) pthread_detach(th);
}
