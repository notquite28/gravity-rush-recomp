/* Standalone regression, from the repository root on Linux:
 * gcc -O2 -pthread -include stdint.h runtime/core/test/fiber_stack_test.c \
 *     runtime/core/{fiber,hostfiber,mem}.c -Wl,--wrap=hf_switch -o fiber_stack_test
 * ./fiber_stack_test
 */
#include "../rt.h"
#include "../hostfiber.h"

#include <assert.h>
#include <stdlib.h>

extern const RtExport rt_exports_core_fiber[];
static __thread GuestCtx guest;
enum {
    OBJECT = GMAP_RTHEAP_BASE,
    OOM_EXISTING = OBJECT + 0x80,
    OOM_NEW = OBJECT + 0x100,
    HANDOFF_FROM = OBJECT + 0x180,
    HANDOFF_TO = OBJECT + 0x200,
    STACK_ALIAS = OBJECT + 0x280,
    STACK_SIZE = 64 * 1024,
};
static uint32_t expected_alias_sp;

enum HandoffStage { SOURCE_LEAVING = 1, DESTINATION_ENTERED, DESTINATION_LEAVING };
static pthread_mutex_t handoff_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t handoff_cond = PTHREAD_COND_INITIALIZER;
static enum HandoffStage reached, released;
static __thread enum HandoffStage pause_before_switch;

GuestCtx *rt_current_ctx(void) { return &guest; }
KThread *kthread_self(void) { return NULL; }
void rt_log(int level, const char *fmt, ...) { (void)level; (void)fmt; }
void rt_fatal(const char *fmt, ...) { (void)fmt; abort(); }

static void pause_at(enum HandoffStage stage) {
    pthread_mutex_lock(&handoff_lock);
    reached = stage;
    pthread_cond_signal(&handoff_cond);
    while (released < stage) pthread_cond_wait(&handoff_cond, &handoff_lock);
    pthread_mutex_unlock(&handoff_lock);
}

static void wait_for(enum HandoffStage stage) {
    pthread_mutex_lock(&handoff_lock);
    while (reached < stage) pthread_cond_wait(&handoff_cond, &handoff_lock);
    assert(reached == stage);
    pthread_mutex_unlock(&handoff_lock);
}

static void release(enum HandoffStage stage) {
    pthread_mutex_lock(&handoff_lock);
    released = stage;
    pthread_cond_signal(&handoff_cond);
    pthread_mutex_unlock(&handoff_lock);
}

void __real_hf_switch(HostFiber *from, HostFiber *to);
void __wrap_hf_switch(HostFiber *from, HostFiber *to) {
    if (pause_before_switch) {
        enum HandoffStage stage = pause_before_switch;
        pause_before_switch = 0;
        pause_at(stage);
    }
    __real_hf_switch(from, to);
}

static uint32_t call(uint32_t nid) {
    for (const RtExport *entry = rt_exports_core_fiber; entry->fn; ++entry) {
        if (entry->nid == nid) {
            entry->fn(&guest);
            return guest.r[0];
        }
    }
    abort();
}

static uint32_t initialize_range(uint32_t object, uint32_t stack, uint32_t size) {
    guest.r[0] = object;
    guest.r[1] = 0;
    guest.r[2] = object;
    guest.r[3] = 0;
    uint32_t *sp = (uint32_t *)(guest.mem + guest.r[13]);
    sp[0] = stack;
    sp[1] = size;
    sp[2] = 0;
    return call(NID__sceFiberInitializeImpl);
}

static uint32_t initialize(uint32_t object, uint32_t stack) {
    return initialize_range(object, stack, stack ? STACK_SIZE : 0);
}

static uint32_t finalize(uint32_t object) {
    guest.r[0] = object;
    return call(NID_sceFiberFinalize);
}

static uint32_t run(uint32_t object) {
    guest.r[0] = object;
    guest.r[1] = guest.r[2] = 0;
    return call(NID_sceFiberRun);
}

uint32_t rt_call_guest(GuestCtx *ctx, uint32_t addr, int nargs, ...) {
    (void)nargs;
    switch (addr) {
    case OBJECT:
        assert(finalize(OBJECT) == 0x80590004);
        return 0;
    case OOM_EXISTING:
        assert(ctx->r[13] == GMAP_USER_BASE + STACK_SIZE);
        return 0;
    case STACK_ALIAS:
        assert(ctx->r[13] == expected_alias_sp);
        return 0;
    case HANDOFF_FROM:
        pause_before_switch = SOURCE_LEAVING;
        guest.r[0] = HANDOFF_TO;
        guest.r[1] = guest.r[2] = 0;
        call(NID_sceFiberSwitch);
        abort(); /* The other thread finalizes this suspended fiber. */
    case HANDOFF_TO:
        pause_at(DESTINATION_ENTERED);
        pause_before_switch = DESTINATION_LEAVING;
        return 0;
    default:
        abort();
    }
}

static void test_reuse(void) {
    assert(initialize(OBJECT, 0) == 0);
    for (unsigned i = 0; i < 4000; ++i) assert(initialize(OBJECT, 0) == 0);
    uint32_t probe = mem_region_alloc(0, STACK_SIZE, 0x1000);
    assert(probe == GMAP_USER_BASE + STACK_SIZE);
    mem_region_free(probe);

    assert(run(OBJECT) == 0);
    assert(finalize(OBJECT) == 0);
    assert(finalize(OBJECT) == 0x80590002);
    probe = mem_region_alloc(0, STACK_SIZE, 0x1000);
    assert(probe == GMAP_USER_BASE);
    mem_region_free(probe);

    assert(initialize(OBJECT, 0) == 0);
    uint32_t supplied = mem_region_alloc(0, STACK_SIZE, 0x1000);
    assert(supplied == GMAP_USER_BASE + STACK_SIZE);
    assert(initialize(OBJECT, supplied) == 0);
    probe = mem_region_alloc(0, STACK_SIZE, 0x1000);
    assert(probe == GMAP_USER_BASE);
    assert(finalize(OBJECT) == 0);
    uint32_t next = mem_region_alloc(0, STACK_SIZE, 0x1000);
    assert(next == supplied + STACK_SIZE);
    mem_region_free(next);
    mem_region_free(probe);
    mem_region_free(supplied);
}

static void test_subrange(void) {
    uint32_t base = GMAP_USER_BASE, subrange = base + 0x1000;
    uint32_t size = STACK_SIZE / 2;
    assert(initialize(STACK_ALIAS, 0) == 0);
    assert(initialize_range(STACK_ALIAS, subrange, size) == 0);
    uint32_t probe = mem_region_alloc(0, STACK_SIZE, 0x1000);
    assert(probe == base + STACK_SIZE);
    mem_region_free(probe);

    assert(initialize_range(STACK_ALIAS, base - 0x1000, size) == SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    assert(initialize_range(STACK_ALIAS, subrange, STACK_SIZE) == SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    assert(initialize_range(STACK_ALIAS, base, STACK_SIZE + 0x1000) == SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    expected_alias_sp = subrange + size;
    assert(run(STACK_ALIAS) == 0);
    assert(finalize(STACK_ALIAS) == 0);
    probe = mem_region_alloc(0, STACK_SIZE, 0x1000);
    assert(probe == base);
    mem_region_free(probe);

    assert(initialize(STACK_ALIAS, 0) == 0);
    assert(initialize_range(STACK_ALIAS, subrange, size) == 0);
    assert(initialize(STACK_ALIAS, 0) == 0);
    expected_alias_sp = base + STACK_SIZE;
    assert(run(STACK_ALIAS) == 0);
    assert(finalize(STACK_ALIAS) == 0);
    probe = mem_region_alloc(0, STACK_SIZE, 0x1000);
    assert(probe == base);
    mem_region_free(probe);
}

static void test_oom(void) {
    uint32_t supplied = mem_region_alloc(0, STACK_SIZE, 0x1000);
    assert(supplied == GMAP_USER_BASE);
    assert(initialize(OOM_EXISTING, supplied) == 0);

    /* Leave 60 KiB gaps so the real allocator fails without backing the whole window. */
    uint32_t first = supplied + STACK_SIZE, end = GMAP_USER_BASE + GMAP_USER_SIZE;
    for (uint32_t addr = first; addr < end; addr += STACK_SIZE)
        assert(mem_region_alloc(0, 0x1000, STACK_SIZE) == addr);

    guest.mem[OOM_NEW] = 0xa5;
    assert(initialize(OOM_NEW, 0) == SCE_KERNEL_ERROR_NO_MEMORY);
    assert(guest.mem[OOM_NEW] == 0xa5);
    assert(finalize(OOM_NEW) == 0x80590002);
    assert(initialize(OOM_EXISTING, 0) == SCE_KERNEL_ERROR_NO_MEMORY);
    assert(run(OOM_EXISTING) == 0);

    mem_region_free(first);
    assert(initialize(OOM_NEW, 0) == 0);
    assert(finalize(OOM_NEW) == 0);
    assert(finalize(OOM_EXISTING) == 0);
    for (uint32_t addr = first + STACK_SIZE; addr < end; addr += STACK_SIZE)
        mem_region_free(addr);
    mem_region_free(supplied);
}

static void *run_handoff(void *arg) {
    (void)arg;
    guest.mem = g_mem;
    guest.r[13] = OBJECT + 0x900;
    assert(run(HANDOFF_FROM) == 0);
    return NULL;
}

static void test_handoff(void) {
    pthread_t worker;
    assert(initialize(HANDOFF_FROM, 0) == 0);
    assert(initialize(HANDOFF_TO, 0) == 0);
    assert(pthread_create(&worker, NULL, run_handoff, NULL) == 0);

    wait_for(SOURCE_LEAVING);
    /* Source is still on its host stack, even though t_cur already names the destination. */
    assert(finalize(HANDOFF_FROM) == 0x80590004);
    assert(initialize(HANDOFF_FROM, 0) == 0x80590004);
    assert(run(HANDOFF_FROM) == 0x80590004);
    assert(finalize(HANDOFF_TO) == 0x80590004);
    release(SOURCE_LEAVING);

    wait_for(DESTINATION_ENTERED);
    assert(finalize(HANDOFF_FROM) == 0);
    assert(finalize(HANDOFF_TO) == 0x80590004);
    release(DESTINATION_ENTERED);

    wait_for(DESTINATION_LEAVING);
    assert(finalize(HANDOFF_TO) == 0x80590004);
    release(DESTINATION_LEAVING);
    assert(pthread_join(worker, NULL) == 0);
    assert(finalize(HANDOFF_TO) == 0);
}

int main(int argc, char **argv) {
    const struct { const char *name; void (*fn)(void); } cases[] = {
        { "reuse", test_reuse }, { "subrange", test_subrange },
        { "oom", test_oom }, { "handoff", test_handoff },
    };
    if (argc > 2) return 2;
    assert(mem_init());
    assert(mem_commit(OBJECT, 0x1000));
    guest.mem = g_mem;
    guest.r[13] = OBJECT + 0x800;

    for (unsigned i = 0; i < sizeof cases / sizeof *cases; ++i) {
        if (argc == 2 && strcmp(argv[1], cases[i].name) != 0) continue;
        cases[i].fn();
        printf("PASS fiber %s\n", cases[i].name);
        if (argc == 2) return 0;
    }
    return argc == 2 ? 2 : 0;
}
