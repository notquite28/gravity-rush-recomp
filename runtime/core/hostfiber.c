/* hostfiber.c — host stack switching for SceFiber. Windows: Fibers API. Others: tiny asm switch
 * (aarch64 / x86_64 SysV). */
#include "hostfiber.h"
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
struct HostFiber { void *h; void (*fn)(void *); void *arg; int is_thread; };
static __thread HostFiber *t_thread_fiber;

HostFiber *hf_thread(void) {
    if (!t_thread_fiber) {
        t_thread_fiber = (HostFiber *)calloc(1, sizeof(HostFiber));
        t_thread_fiber->is_thread = 1;
        t_thread_fiber->h = IsThreadAFiber() ? GetCurrentFiber() : ConvertThreadToFiber(NULL);
    }
    return t_thread_fiber;
}
static VOID CALLBACK fiber_proc(LPVOID p) { HostFiber *f = (HostFiber *)p; f->fn(f->arg); abort(); }
HostFiber *hf_create(size_t stack, void (*fn)(void *), void *arg) {
    hf_thread();
    HostFiber *f = (HostFiber *)calloc(1, sizeof(HostFiber));
    f->fn = fn; f->arg = arg;
    f->h = CreateFiberEx(64 * 1024, stack, FIBER_FLAG_FLOAT_SWITCH, fiber_proc, f);
    if (!f->h) { free(f); return NULL; }
    return f;
}
void hf_switch(HostFiber *from, HostFiber *to) { (void)from; SwitchToFiber(to->h); }
void hf_destroy(HostFiber *f) { if (f && !f->is_thread) { DeleteFiber(f->h); free(f); } }

#else
#include <sys/mman.h>
struct HostFiber { void *sp; void *stack; size_t size; void (*fn)(void *); void *arg; };
static __thread HostFiber *t_thread_fiber;
void hf_asm_switch(void **save_sp, void *load_sp);
void hf_asm_trampoline(void);

#if defined(__aarch64__)
#ifdef __APPLE__
#define HF_ASM_ENTRY(name) ".globl _" #name "\n_" #name ":\n"
#else
#define HF_ASM_ENTRY(name) ".global " #name "\n.type " #name ",%function\n" #name ":\n"
#endif
__asm__(
    ".text\n" HF_ASM_ENTRY(hf_asm_switch)
    "  sub sp, sp, #176\n"
    "  stp x19, x20, [sp, #0]\n  stp x21, x22, [sp, #16]\n  stp x23, x24, [sp, #32]\n"
    "  stp x25, x26, [sp, #48]\n  stp x27, x28, [sp, #64]\n  stp x29, x30, [sp, #80]\n"
    "  stp d8, d9, [sp, #96]\n  stp d10, d11, [sp, #112]\n  stp d12, d13, [sp, #128]\n  stp d14, d15, [sp, #144]\n"
    "  mov x2, sp\n  str x2, [x0]\n  mov sp, x1\n"
    "  ldp x19, x20, [sp, #0]\n  ldp x21, x22, [sp, #16]\n  ldp x23, x24, [sp, #32]\n"
    "  ldp x25, x26, [sp, #48]\n  ldp x27, x28, [sp, #64]\n  ldp x29, x30, [sp, #80]\n"
    "  ldp d8, d9, [sp, #96]\n  ldp d10, d11, [sp, #112]\n  ldp d12, d13, [sp, #128]\n  ldp d14, d15, [sp, #144]\n"
    "  add sp, sp, #176\n  ret\n"
    HF_ASM_ENTRY(hf_asm_trampoline)
#ifdef __APPLE__
    "  stp xzr, xzr, [sp, #-16]!\n  mov x29, sp\n"   /* terminating frame record */
#endif
    "  mov x0, x20\n  blr x19\n  brk #0\n");
#undef HF_ASM_ENTRY
static void *init_stack(HostFiber *f) {
    uint8_t *top = (uint8_t *)f->stack + f->size;
    top = (uint8_t *)((uintptr_t)top & ~(uintptr_t)15);
    uint64_t *frame = (uint64_t *)(top - 176);
    memset(frame, 0, 176);
    frame[0] = (uint64_t)(uintptr_t)f->fn;      /* x19 */
    frame[1] = (uint64_t)(uintptr_t)f->arg;     /* x20 */
    frame[11] = (uint64_t)(uintptr_t)hf_asm_trampoline;   /* x30 */
    return frame;
}
#elif defined(__x86_64__)
__asm__(
    ".text\n.global hf_asm_switch\nhf_asm_switch:\n"
    "  pushq %rbp\n  pushq %rbx\n  pushq %r12\n  pushq %r13\n  pushq %r14\n  pushq %r15\n"
    "  movq %rsp, (%rdi)\n  movq %rsi, %rsp\n"
    "  popq %r15\n  popq %r14\n  popq %r13\n  popq %r12\n  popq %rbx\n  popq %rbp\n  ret\n"
    ".global hf_asm_trampoline\nhf_asm_trampoline:\n"
    "  movq %r13, %rdi\n  call *%r12\n  ud2\n");
static void *init_stack(HostFiber *f) {
    uint8_t *top = (uint8_t *)f->stack + f->size;
    top = (uint8_t *)((uintptr_t)top & ~(uintptr_t)15);
    uint64_t *s = (uint64_t *)top;
    *--s = (uint64_t)(uintptr_t)hf_asm_trampoline;   /* after ret rsp%16==0, so `call` aligns fn correctly */
    *--s = 0;                                   /* rbp */
    *--s = 0;                                   /* rbx */
    *--s = (uint64_t)(uintptr_t)f->fn;          /* r12 */
    *--s = (uint64_t)(uintptr_t)f->arg;         /* r13 */
    *--s = 0; *--s = 0;                         /* r14 r15 */
    return s;
}
#else
#error "hostfiber: unsupported architecture"
#endif

HostFiber *hf_thread(void) {
    if (!t_thread_fiber) t_thread_fiber = (HostFiber *)calloc(1, sizeof(HostFiber));
    return t_thread_fiber;
}
HostFiber *hf_create(size_t stack, void (*fn)(void *), void *arg) {
    HostFiber *f = (HostFiber *)calloc(1, sizeof(HostFiber));
    f->size = stack; f->fn = fn; f->arg = arg;
    f->stack = mmap(NULL, stack, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (f->stack == MAP_FAILED) { free(f); return NULL; }
    f->sp = init_stack(f);
    return f;
}
void hf_switch(HostFiber *from, HostFiber *to) { hf_asm_switch(&from->sp, to->sp); }
void hf_destroy(HostFiber *f) { if (f && f->stack) { munmap(f->stack, f->size); free(f); } }
#endif
