/* rt_log.c — runtime log (file + stderr/logcat via platform), fatal errors, crash handler. */
#include "rt.h"
#include "../platform.h"
#include <stdarg.h>
#ifdef __ANDROID__
#include <dlfcn.h>
#endif
#include <stdlib.h>
#include <time.h>
#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#else
#  include <signal.h>
#  include <unistd.h>
#  ifdef __APPLE__
#    include <sys/ucontext.h>
#  endif
#endif

static FILE *g_logf;
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_log_level = RT_LOG_INFO;
static char g_meta_dir[1024] = ".";

void rt_set_meta_dir(const char *dir) { snprintf(g_meta_dir, sizeof g_meta_dir, "%s", dir); }
const char *rt_meta_dir(void) { return g_meta_dir; }

void log_open(const char *path) {
    g_logf = fopen(path, "w");
    const char *lv = getenv("GR_LOG_LEVEL");
    if (lv) g_log_level = atoi(lv);
}

static __thread GuestCtx *t_ctx;
void rt_ctx_bind(GuestCtx *c) { t_ctx = c; }
GuestCtx *rt_current_ctx(void) { return t_ctx; }

static void vlog(int level, const char *fmt, va_list ap) {
    if (level < g_log_level) return;
    char buf[2048];
    static const char lv[] = "DIWE";
    double t = rt_time_us() / 1e6;
    int tid = (t_ctx && t_ctx->thread) ? ((KThread *)t_ctx->thread)->uid & 0xffff : 0;
    int n = snprintf(buf, sizeof buf, "[%9.3f %c %04x] ", t, lv[level & 3], tid);
    vsnprintf(buf + n, sizeof buf - (size_t)n, fmt, ap);
    pthread_mutex_lock(&g_log_lock);
    if (g_logf) { fputs(buf, g_logf); fputc('\n', g_logf); fflush(g_logf); }
    plat_log(level, buf);
    pthread_mutex_unlock(&g_log_lock);
}

void rt_log(int level, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vlog(level, fmt, ap); va_end(ap);
}

/* ---- guest state dump ---- */
static const char *host_to_guest_fn(void *host_pc, uint32_t *gaddr);

static void dump_guest(FILE *f, GuestCtx *c) {
    if (!c) { fprintf(f, "(no guest context on this thread)\n"); return; }
    KThread *t = (KThread *)c->thread;
    fprintf(f, "guest thread: %s (uid %08x)\n", t ? t->name : "?", t ? (unsigned)t->uid : 0);
    for (int i = 0; i < 16; i += 4)
        fprintf(f, "  r%-2d %08x  r%-2d %08x  r%-2d %08x  r%-2d %08x\n", i, c->r[i], i + 1, c->r[i + 1], i + 2, c->r[i + 2], i + 3, c->r[i + 3]);
    fprintf(f, "  nzcv %d%d%d%d tls %08x\n", c->n, c->z, c->c, c->v, c->tls);
    const char *ln = loader_func_name(c->r[14]);
    fprintf(f, "  lr %08x in %s\n", c->r[14], ln ? ln : "?");
    /* heuristic guest call chain: scan the guest stack for code addresses with the thumb bit */
    fprintf(f, "  stack scan (possible return addresses):\n");
    uint32_t sp = c->r[13];
    int found = 0;
    for (uint32_t a = sp; a < sp + 0x1000 && found < 24; a += 4) {
        if (!mem_is_committed(a)) break;
        uint32_t v = rt_r32_g(a);
        if ((v & 1) && v >= GMAP_EBOOT_BASE && v < GMAP_EBOOT_BASE + g_eboot.seg_memsz[0]) {
            const char *nm = loader_func_name(v);
            fprintf(f, "    [sp+%03x] %08x %s\n", a - sp, v, nm ? nm : "");
            found++;
        }
    }
}

/* guest stack words that point at printable strings (error messages, file names) */
static void dump_stack_strings(FILE *f, GuestCtx *c) {
    if (!c) return;
    fprintf(f, "  strings referenced from the guest stack:\n");
    uint32_t sp = c->r[13]; int n = 0;
    for (uint32_t a = sp; a < sp + 0x800 && n < 24; a += 4) {
        if (!mem_is_committed(a)) break;
        uint32_t v = rt_r32_g(a);
        if (v < 0x80000000u || !mem_is_committed(v)) continue;
        const char *s = (const char *)(g_mem + v);
        int k = 0; while (k < 160 && s[k] >= 0x20 && s[k] < 0x7f) k++;
        if (k >= 6 && (s[k] == 0 || k == 160)) { fprintf(f, "    [sp+%03x] %08x \"%.*s\"\n", a - sp, v, k, s); n++; }
    }
}

void rt_dump_context(const char *why) {
    rt_log(RT_LOG_WARN, "context dump: %s", why);
    pthread_mutex_lock(&g_log_lock);
    FILE *fs[2] = { g_logf, stderr };
    for (int i = 0; i < 2; i++) if (fs[i]) { dump_guest(fs[i], t_ctx); dump_stack_strings(fs[i], t_ctx); fflush(fs[i]); }
    pthread_mutex_unlock(&g_log_lock);
}

static void dump_all(FILE *f, void *host_pc) {
    if (host_pc) {
        uint32_t ga = 0;
        const char *n = host_to_guest_fn(host_pc, &ga);
        fprintf(f, "host pc %p -> guest function %08x %s\n", host_pc, ga, n ? n : "");
    }
    dump_guest(f, t_ctx);
    dump_stack_strings(f, t_ctx);
    imports_dump_recent(f);
}

void rt_fatal(const char *fmt, ...) {
    char msg[1024];
    va_list ap; va_start(ap, fmt); vsnprintf(msg, sizeof msg, fmt, ap); va_end(ap);
    rt_log(RT_LOG_ERROR, "FATAL: %s", msg);
    pthread_mutex_lock(&g_log_lock);
    if (g_logf) { dump_all(g_logf, NULL); fflush(g_logf); }
    dump_all(stderr, NULL);
    pthread_mutex_unlock(&g_log_lock);
    plat_fatal(msg);
    _exit(3);
}

/* ---- host pc -> guest function (active guest table sorted by host pointer) ---- */
typedef struct { uintptr_t host; uint32_t guest; } HostMap;
static HostMap *g_hmap; static uint32_t g_nhmap;
static int hm_cmp(const void *a, const void *b) {
    uintptr_t x = ((const HostMap *)a)->host, y = ((const HostMap *)b)->host; return x < y ? -1 : x > y;
}
static void build_hmap(const struct GuestFnEntry *functions, uint32_t count) {
    g_nhmap = count;
    if (!g_nhmap) return;
    g_hmap = (HostMap *)malloc(sizeof(HostMap) * g_nhmap);
    for (uint32_t i = 0; i < g_nhmap; i++) { g_hmap[i].host = (uintptr_t)functions[i].fn; g_hmap[i].guest = functions[i].addr; }
    qsort(g_hmap, g_nhmap, sizeof(HostMap), hm_cmp);
}
static const char *host_to_guest_fn(void *pc, uint32_t *gaddr) {
    if (!g_hmap) return NULL;
    uintptr_t p = (uintptr_t)pc;
    int lo = 0, hi = (int)g_nhmap - 1, best = -1;
    while (lo <= hi) { int m = (lo + hi) >> 1; if (g_hmap[m].host <= p) { best = m; lo = m + 1; } else hi = m - 1; }
    if (best < 0) return NULL;
    *gaddr = g_hmap[best].guest;
    return loader_func_name(g_hmap[best].guest);
}

static volatile int g_in_crash;
static void crash_report(const char *what, void *pc, void *fault_addr) {
    if (g_in_crash++) _exit(4);
    uintptr_t fa = (uintptr_t)fault_addr;
    char extra[128] = "";
    if (g_mem && fa >= (uintptr_t)g_mem && fa < (uintptr_t)g_mem + 0x100000000ull)
        snprintf(extra, sizeof extra, " (guest address %08x)", (unsigned)(fa - (uintptr_t)g_mem));
    uintptr_t img = 0;
#ifdef _WIN32
    img = (uintptr_t)pc - (uintptr_t)GetModuleHandleA(NULL) + 0x140000000ull;   /* for addr2line -e grport.exe */
#endif
#ifdef __ANDROID__
    {   /* load base of the lib containing the pc, so addr2line/ndk-stack can symbolise: offset = pc - base */
        Dl_info dl; memset(&dl, 0, sizeof dl);
        if (dladdr(pc, &dl) && dl.dli_fbase) {
            img = (uintptr_t)pc - (uintptr_t)dl.dli_fbase;
            rt_log(RT_LOG_ERROR, "CRASH: pc is in %s, load base %p, offset in lib %llx", dl.dli_fname ? dl.dli_fname : "?", dl.dli_fbase, (unsigned long long)img);
        }
    }
#endif
    rt_log(RT_LOG_ERROR, "CRASH: %s at host pc %p (image %llx), fault address %p%s", what, pc, (unsigned long long)img, fault_addr, extra);
    if (g_logf) { dump_all(g_logf, pc); fflush(g_logf); }
    dump_all(stderr, pc);
    char msg[256]; snprintf(msg, sizeof msg, "crash: %s%s", what, extra);
    plat_fatal(msg);
}

#ifdef _WIN32
static LONG WINAPI veh(EXCEPTION_POINTERS *ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    const char *what = NULL;
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION: what = "access violation"; break;
    case EXCEPTION_ILLEGAL_INSTRUCTION: what = "illegal instruction"; break;
    case EXCEPTION_INT_DIVIDE_BY_ZERO: what = "integer divide by zero"; break;
    case EXCEPTION_STACK_OVERFLOW: what = "host stack overflow"; break;
    case EXCEPTION_PRIV_INSTRUCTION: what = "privileged instruction"; break;
    default: return EXCEPTION_CONTINUE_SEARCH;
    }
    void *fa = NULL;
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2)
        fa = (void *)ep->ExceptionRecord->ExceptionInformation[1];
    crash_report(what, ep->ExceptionRecord->ExceptionAddress, fa);
    TerminateProcess(GetCurrentProcess(), 5);
    return EXCEPTION_CONTINUE_SEARCH;
}
void crash_install(const struct GuestFnEntry *functions, uint32_t count) {
    build_hmap(functions, count);
    AddVectoredExceptionHandler(0, veh);   /* 0 = last: lets other handlers (debuggers) go first */
}
#else
static void sig_handler(int sig, siginfo_t *si, void *uc) {
    (void)uc;
    const char *what = sig == SIGSEGV ? "SIGSEGV" : sig == SIGBUS ? "SIGBUS" : sig == SIGILL ? "SIGILL" :
                       sig == SIGFPE ? "SIGFPE" : sig == SIGABRT ? "SIGABRT" : "signal";
    void *pc = NULL;
#if defined(__APPLE__) && defined(__aarch64__)
    pc = (void *)(uintptr_t)__darwin_arm_thread_state64_get_pc(((ucontext_t *)uc)->uc_mcontext->__ss);
#elif defined(__aarch64__)
    pc = (void *)((ucontext_t *)uc)->uc_mcontext.pc;
#elif defined(__x86_64__) && defined(__linux__)
    pc = (void *)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
#endif
    crash_report(what, pc, si ? si->si_addr : NULL);
    signal(sig, SIG_DFL);
    raise(sig);
}
void crash_install(const struct GuestFnEntry *functions, uint32_t count) {
    build_hmap(functions, count);
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = sig_handler; sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
    for (unsigned i = 0; i < sizeof sigs / sizeof sigs[0]; i++) sigaction(sigs[i], &sa, NULL);
}
#endif
