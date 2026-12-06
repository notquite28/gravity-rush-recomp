# Gravity Rush (PCSA00011) native Android port — design

This document records the original design, including the Windows test host.
See [current platform status](PROGRESS.md#windows-desktop-status) and
[build instructions](BUILD.md) for current support and releases.

## Hard rule
NO EMULATION in the shipped port. Game code is statically recompiled ARMv7 -> C -> native (arm64 Android,
x86_64 Windows/Android-emulator for testing). Every Sony API the game imports is reimplemented natively
in our own runtime. Vita3K (port/vita3k, GPLv2) is REFERENCE ONLY for understanding Vita behaviour:
read it, don't copy its architecture or link it. Unicorn may be used ONLY inside the recompiler's test
harness (never shipped).

The bootstrap can parse key material from Vita3K source files during PKG import. It does not run or link Vita3K. It caches only the generated bundle after a successful import, in app-private storage excluded from backups. See [the import guide](BUILD.md#import-a-pkg-and-license).

Targets: 60 fps, resolution scaling (e.g. 2x = 1920x1088), gyro via Android sensors.
Test device: Samsung S25+ (Snapdragon 8 Elite, Adreno 830, arm64-only, Vulkan 1.3), via a friend + logs.
Day-to-day: Windows desktop build and x86_64 Android emulator.

## Inputs
- reverse/PCSA00011/eboot.bin.elf — decrypted, e_type 0xFE00 (ET_SCE_EXEC, FIXED address)
  seg0 RX vaddr 0x81000000 filesz 0x5253c8 ; seg1 RW vaddr 0x81526000 filesz 0x816f4 memsz 0x1867d4
  module_info at file-relative 0x480740 of seg0. No relocations -> function pointers found by scanning.
- reverse/PCSA00011/sce_module/{libc,libfios2,libult}.suprx.elf — relocatable; we load them at fixed
  addresses of our choosing and recompile, OR replace their exports natively (decided per library).
- reverse/GravityRush.pkg + reverse/work.bin — encrypted assets + license (user's own).
- vita-headers-master/, port/meta/db.yml — NIDs and API prototypes.
- Ghidra 12.1.3 + VitaLoaderRedux.

## Layout
port/meta/      analysis outputs (functions/imports/jumptables JSON, decomp, notes)
port/recomp/    recompiler (Python 3.11 + capstone): `python recomp/main.py` -> port/gen/*.c
port/recomp/test/ differential tester (unicorn vs compiled generated C)
port/gen/       generated C (never hand-edit)
port/runtime/   native runtime (C/C++17): guest.h ABI, kernel, fibers, io, gxm->vulkan, audio, input, motion
port/android/   Android app (NativeActivity, Vulkan swapchain, sensors, logging, Share-log button)
port/desktop/   Windows test host (SDL2 or GLFW + Vulkan)

## Guest ABI (port/runtime/guest.h) — contract between recompiler and runtime
```c
typedef struct GuestCtx {
    uint32_t r[16];            // r13=sp, r14=lr; r15 unused by generated code
    uint32_t n, z, c, v, q;    // flags, each 0/1
    uint32_t ge;               // GE[3:0]
    union { uint32_t s[64]; uint64_t d[32]; float f[64]; double fd[32]; } vfp; // s0..s31 alias d0..d15, q[n]=d[2n],d[2n+1]
    uint32_t fpscr;
    uint8_t *mem;              // guest address space base: host = mem + (uint32_t)guest (4GB reserved)
    void *thread;              // runtime-owned
    uint32_t tls;              // value returned for TPIDRURO (mrc p15,0,rX,c13,c0,3)
    uint32_t excl_addr; int excl_valid;  // LDREX/STREX monitor
} GuestCtx;
typedef void (*GuestFn)(GuestCtx *);
```
- Memory: `R8/R16/R32/R64(c,a)`, `W8/W16/W32/W64(c,a,v)`; little-endian; unaligned allowed (memcpy).
- One C function per guest function: `void f_<hexaddr>(GuestCtx *c)` (addr w/o Thumb bit).
- Direct BL/BLX to known function -> set c->r[14] = return addr (with thumb bit), then `f_xxx(c);`
- Indirect call/branch out of function -> `rt_call(c, target)` (runtime looks up g_func_table incl. Thumb bit;
  missing target = fatal log "missing function 0x..." so it can be added; NO fallback interpreter).
- Import stub call -> `rt_import(c, nid)`; runtime dispatches to native implementation by NID
  (integer/pointer args in r0-r3 + stack, return in r0/r1). The Vita ABI is HARD-FLOAT, including for imports:
  float/double args arrive in s0../d0.. (c->vfp.f[] / c->vfp.fd[]) and float/double results must be written to
  s0/d0, not r0/r1. Every native implementation taking or returning float/double must use c->vfp.
- Return (`bx lr`, `pop {...,pc}`, `ldr pc,[sp],#4`, `mov pc,lr`) -> `return;`
  If returned PC != expected LR, call `rt_bad_return(c, pc)`.
- Intra-function branches -> `goto L_<addr>;` Computed jumps -> switch over targets from meta/jumptables.json.
- SVC/UDF/unknown -> `rt_trap(c, addr)`. Tail calls -> `f_xxx(c); return;`
- Emitted table: `const struct GuestFnEntry { uint32_t addr; GuestFn fn; } g_func_table[]` sorted.
- VFP/NEON semantics in plain C (runtime/guest_fp.h); ignoring FPSCR flush/default-NaN initially is OK
  (mark with `ponytail:` comment).
- setjmp/longjmp: runtime implements guest setjmp/longjmp with host setjmp/longjmp + guest register save.
- Fibers (libfiber): each guest fiber gets a host stack (ucontext-equivalent / hand-rolled asm switch).

## Runtime conventions (all runtime agents)
Import inventory: port/meta/imports_raw.json (508 imports, 38 libs; produced by port/tools/imports.py).
Native implementations register through per-subsystem tables (runtime/core/rt_export.h, owned by core runtime):
```c
typedef void (*RtImportFn)(GuestCtx *c);
typedef struct RtExport { uint32_t nid; const char *name; RtImportFn fn; } RtExport;
#define ARG(i)   ((i) < 4 ? c->r[i] : R32(c, c->r[13] + 4u*((i)-4)))
#define G2H(a)   ((void *)(c->mem + (uint32_t)(a)))   // guest -> host pointer
#define RET(v)   (c->r[0] = (uint32_t)(v))
#define RET64(v) (c->r[0] = (uint32_t)(v), c->r[1] = (uint32_t)((uint64_t)(v) >> 32))
// each subsystem: extern const RtExport rt_exports_<sub>[];  terminated by {0,0,0}
// call guest code from native (thread entry, callbacks): uint32_t rt_call_guest(GuestCtx *c, uint32_t addr, int nargs, ...);
```
Unimplemented NIDs: log once with library+name, return 0. Directory ownership:
- runtime/core/   loader, memory, kernel/threads/sync, TLS, fibers, libc/libm/libstdcxx, io/fios2, sysmodule, power,
                  appmgr, savedata/apputil, Np/Net/Http stubs, logging, desktop host main, top-level CMakeLists.txt
- runtime/gxm/    SceGxm + SceDisplay -> Vulkan (consumes shaders from shadertool output)
- shadertool/     offline GXP (USSE) -> SPIR-V translator + shader cache format
- runtime/media/  audio out, audiodec (ATRAC9 etc), mp4/videodec, jpeg, pvf (fonts), screenshot, common dialog
- runtime/input/  ctrl, touch (front/back), motion (gyro/accel)
Platform services (window, Vulkan surface, input/sensor snapshot, audio device, file root) come from a small C
interface runtime/platform.h implemented by port/desktop (Windows, SDL2) and port/android.

## Verification
recomp/test: for each function / random instruction sequences, run unicorn vs compiled generated C from
identical random GuestCtx + memory; compare regs/flags/memory. Host compiler: WinLibs mingw-w64 (gcc/clang)
installed via winget, or NDK clang.

## Logging (from day one)
Runtime log file + ring buffer of last N imports; crash handler prints current guest function (name+addr),
backtrace of guest call chain, last imports. Android: "Share log" button.
