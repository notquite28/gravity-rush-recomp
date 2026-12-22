/* fiber.c — SceFiber on host fibers. One GuestCtx per host thread: a switch saves the register file
 * of the context being left and the resumed context restores its own (register locals of generated
 * code are flushed to/reloaded from c around every import call, so swapping c's contents is enough).
 * Each guest fiber runs on the guest stack the game supplies (addrContext/sizeContext) plus a host
 * stack for the generated C frames. */
#include "rt.h"
#include "hostfiber.h"
#include <stdlib.h>

typedef struct {
    uint32_t r[16]; uint32_t n, z, cf, v, q, ge; uint64_t d[32]; uint32_t fpscr;
} RegSave;

enum { FALLBACK_STACK_SIZE = 64 * 1024 };

typedef struct Fiber {
    uint32_t gaddr;            /* guest SceFiber* */
    char name[32];
    uint32_t entry, arg_init, stack, stack_size;
    uint32_t fallback_stack;   /* owned reservation base, independent of the active stack */
    HostFiber *host;
    KThread *thread;
    RegSave regs;
    uint32_t incoming;         /* arg delivered by the context that switched to us */
    int started, finished;
    bool active;
    struct Fiber *next;
} Fiber;

/* per-thread "thread context" record */
typedef struct { RegSave regs; uint32_t incoming; uint32_t ret_ptr; } ThreadCtxRec;
static __thread ThreadCtxRec t_threadrec;
static __thread Fiber *t_cur;           /* running fiber, NULL = thread context */
static __thread Fiber *t_departed;      /* kept active until the destination is on its own stack */

static Fiber *g_fibers;
static pthread_mutex_t g_fiber_lock = PTHREAD_MUTEX_INITIALIZER;

/* Caller holds g_fiber_lock. */
static Fiber **fiber_find(uint32_t gaddr) {
    Fiber **link = &g_fibers;
    while (*link && (*link)->gaddr != gaddr) link = &(*link)->next;
    return link;
}

static void finish_switch(void) {
    if (!t_departed) return;
    pthread_mutex_lock(&g_fiber_lock);
    t_departed->active = false;
    t_departed = NULL;
    pthread_mutex_unlock(&g_fiber_lock);
}

static void regs_save(GuestCtx *c, RegSave *s) {
    memcpy(s->r, c->r, sizeof s->r);
    s->n = c->n; s->z = c->z; s->cf = c->c; s->v = c->v; s->q = c->q; s->ge = c->ge;
    memcpy(s->d, c->vfp.d, sizeof s->d); s->fpscr = c->fpscr;
}
static void regs_load(GuestCtx *c, const RegSave *s) {
    memcpy(c->r, s->r, sizeof s->r);
    c->n = s->n; c->z = s->z; c->c = s->cf; c->v = s->v; c->q = s->q; c->ge = s->ge;
    memcpy(c->vfp.d, s->d, sizeof s->d); c->fpscr = s->fpscr;
}

static void fiber_main(void *arg);

/* leave the current context (save regs), enter `to` (NULL = thread). Returns when resumed;
 * the caller then restores its own registers. */
static void switch_to(GuestCtx *c, Fiber *to, uint32_t arg) {
    Fiber *from = t_cur;
    HostFiber *from_h = from ? from->host : hf_thread();
    regs_save(c, from ? &from->regs : &t_threadrec.regs);
    t_cur = to;
    t_departed = from;
    if (to) {
        to->incoming = arg;
        if (!to->started) {
            to->started = 1;
            to->host = hf_create(16u << 20, fiber_main, to);
            if (!to->host) rt_fatal("fiber: cannot create host fiber");
        }
        hf_switch(from_h, to->host);
    } else {
        t_threadrec.incoming = arg;
        hf_switch(from_h, hf_thread());
    }
    finish_switch();
    /* resumed: restore our own registers */
    t_cur = from;
    regs_load(c, from ? &from->regs : &t_threadrec.regs);
}

static void fiber_main(void *arg) {
    Fiber *f = (Fiber *)arg;
    finish_switch();
    GuestCtx *c = rt_current_ctx();
    /* fresh register state on the fiber's guest stack */
    memset(c->r, 0, sizeof c->r);
    c->r[13] = (f->stack + f->stack_size) & ~7u;
    rt_call_guest(c, f->entry, 2, f->arg_init, f->incoming);
    /* entry returned: behave like sceFiberReturnToThread(0) and never come back */
    pthread_mutex_lock(&g_fiber_lock);
    f->finished = 1;
    pthread_mutex_unlock(&g_fiber_lock);
    RT_LOGI("fiber '%s' entry returned", f->name);
    for (;;) switch_to(c, NULL, 0);
}

static void fb_Initialize(GuestCtx *c) {
    /* (SceFiber *fiber, name, entry, argOnInitialize, addrContext, sizeContext, optParam) */
    uint32_t g = ARG(0);
    uint32_t stack = ARG(4), size = ARG(5);
    const char *name = G2HS(ARG(1));
    if (!name) name = "fiber";
    pthread_mutex_lock(&g_fiber_lock);
    Fiber **link = fiber_find(g), *f = *link;
    if (f && f->active) {
        pthread_mutex_unlock(&g_fiber_lock);
        RET(0x80590004);
        return;
    }
    if (!f) {
        f = (Fiber *)calloc(1, sizeof *f);
        if (!f) {
            pthread_mutex_unlock(&g_fiber_lock);
            RT_LOGE("MEM fiber allocation failed: object=%08x size=%u caller=fb_Initialize guest_lr=%08x",
                    g, (unsigned)sizeof *f, c->r[14]);
            RET(SCE_KERNEL_ERROR_NO_MEMORY);
            return;
        }
    }
    uint32_t fallback = f->fallback_stack;
    if (!stack || !size) {
        size = FALLBACK_STACK_SIZE;
        stack = fallback ? fallback : mem_region_alloc(0, size, 0x1000);
        if (!stack) {
            if (!*link) free(f);
            pthread_mutex_unlock(&g_fiber_lock);
            RT_LOGE("MEM fiber stack allocation failed: fiber='%s' object=%08x size=%u guest_lr=%08x",
                    name, g, size, c->r[14]);
            RET(SCE_KERNEL_ERROR_NO_MEMORY);
            return;
        }
        if (fallback) memset(G2H(stack), 0, size);
        fallback = stack;
    } else if (fallback) {
        uint32_t fallback_end = fallback + FALLBACK_STACK_SIZE;
        uint64_t end = (uint64_t)stack + size;
        if (stack >= fallback_end || end <= fallback) {
            fallback = 0;
        } else if (stack < fallback || end > fallback_end) {
            pthread_mutex_unlock(&g_fiber_lock);
            RET(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
            return;
        }
    }
    if (f->host) hf_destroy(f->host);
    if (f->fallback_stack && !fallback) mem_region_free(f->fallback_stack);
    f->fallback_stack = fallback;
    f->host = NULL;
    f->thread = NULL;
    f->gaddr = g;
    snprintf(f->name, sizeof f->name, "%s", name);
    f->entry = ARG(2); f->arg_init = ARG(3); f->stack = stack; f->stack_size = size;
    f->started = f->finished = 0;
    *link = f;
    memset(G2H(g), 0, 128);
    snprintf((char *)G2H(g), 32, "%s", f->name);
    RT_LOGI("fiber init '%s' @%08x entry %08x stack %08x+%x", f->name, g, f->entry, f->stack, f->stack_size);
    pthread_mutex_unlock(&g_fiber_lock);
    RET(0);
}
static void fb_Finalize(GuestCtx *c) {
    pthread_mutex_lock(&g_fiber_lock);
    Fiber **link = fiber_find(ARG(0)), *f = *link;
    if (!f || f->active) {
        RET(f ? 0x80590004 : 0x80590002);
        pthread_mutex_unlock(&g_fiber_lock);
        return;
    }
    if (f->host) hf_destroy(f->host);
    if (f->fallback_stack) mem_region_free(f->fallback_stack);
    *link = f->next;
    free(f);
    pthread_mutex_unlock(&g_fiber_lock);
    RET(0);
}

static Fiber *fiber_enter(GuestCtx *c, const char *operation) {
    pthread_mutex_lock(&g_fiber_lock);
    Fiber *f = *fiber_find(ARG(0));
    if (!f || f->finished || f->active) {
        RET(f && f->active ? 0x80590004 : 0x80590002);
        pthread_mutex_unlock(&g_fiber_lock);
        return NULL;
    }
    if (f->started && f->thread && f->thread != kthread_self())
        RT_LOGW("fiber '%s' migrates between threads (%s)", f->name, operation);
    f->thread = kthread_self();
    f->active = true;
    pthread_mutex_unlock(&g_fiber_lock);
    return f;
}

static void fb_Run(GuestCtx *c) {
    /* (fiber, argOnRunTo, SceUInt32 *argOnReturn) : thread -> fiber */
    if (t_cur) { RET(0x80590004 /* SCE_FIBER_ERROR_PERMISSION */); return; }
    Fiber *f = fiber_enter(c, "run");
    if (!f) return;
    uint32_t retp = ARG(2);
    switch_to(c, f, ARG(1));
    if (retp) W32(c, retp, t_threadrec.incoming);
    RET(0);
}
static void fb_Switch(GuestCtx *c) {
    /* (fiber, argOnRunTo, SceUInt32 *argOnRun) : fiber -> fiber */
    if (!t_cur) { RET(0x80590004); return; }
    Fiber *f = fiber_enter(c, "switch");
    if (!f) return;
    uint32_t runp = ARG(2);
    Fiber *self = t_cur;
    switch_to(c, f, ARG(1));
    if (runp) W32(c, runp, self->incoming);
    RET(0);
}
static void fb_ReturnToThread(GuestCtx *c) {
    /* (argOnReturn, SceUInt32 *argOnRun) */
    Fiber *self = t_cur;
    if (!self) { RET(0x80590004); return; }
    uint32_t runp = ARG(1);
    switch_to(c, NULL, ARG(0));
    if (runp) W32(c, runp, self->incoming);
    RET(0);
}
static void fb_GetSelf(GuestCtx *c) { if (ARG(0)) W32(c, ARG(0), t_cur ? t_cur->gaddr : 0); RET(t_cur ? 0 : 0x80590004); }

const RtExport rt_exports_core_fiber[] = {
    E(_sceFiberInitializeImpl, fb_Initialize), E(sceFiberFinalize, fb_Finalize), E(sceFiberRun, fb_Run),
    E(sceFiberSwitch, fb_Switch), E(sceFiberReturnToThread, fb_ReturnToThread), E(sceFiberGetSelf, fb_GetSelf),
    { 0, 0, 0 }
};
