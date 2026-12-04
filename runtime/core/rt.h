/* rt.h — runtime-core internal declarations (not for other subsystems; they use rt_export.h). */
#ifndef RT_CORE_H
#define RT_CORE_H

#include "rt_export.h"
#include <stdbool.h>
#include <stdio.h>
#include <pthread.h>
#include "nid_ids.h"

/* export table entry by name: NID from nid_ids.h (the game's imported NID when it imports it) */
#define E(name, fn) { NID_##name, #name, fn }

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- guest memory map ---------------- */
#define GMAP_THUNK_BASE    0x80000000u   /* native thunks: 4 bytes each */
#define GMAP_THUNK_SIZE    0x00010000u
#define GMAP_RTHEAP_BASE   0x80010000u   /* runtime-internal guest heap */
#define GMAP_RTHEAP_SIZE   0x00FF0000u   /* .. 0x81000000 */
#define GMAP_EBOOT_BASE    0x81000000u
#define GMAP_USER_BASE     0x82000000u   /* sceKernelAllocMemBlock USER_* / PHYCONT, thread stacks */
#define GMAP_USER_SIZE     0x1E000000u   /* .. 0xA0000000 (480MB) */
#define GMAP_CDRAM_BASE    0x70000000u   /* USER_CDRAM_RW */
#define GMAP_CDRAM_SIZE    0x10000000u
#define GMAP_RET_MAGIC     0xFFFFFFF0u   /* LR used by rt_call_guest (never a real function) */

static inline uint8_t  rt_r8_g (uint32_t a) { return g_mem[a]; }
static inline uint16_t rt_r16_g(uint32_t a) { uint16_t v; memcpy(&v, g_mem + a, 2); return v; }
static inline uint32_t rt_r32_g(uint32_t a) { uint32_t v; memcpy(&v, g_mem + a, 4); return v; }
static inline void     rt_w32_g(uint32_t a, uint32_t v) { memcpy(g_mem + a, &v, 4); }
static inline void     rt_w16_g(uint32_t a, uint16_t v) { memcpy(g_mem + a, &v, 2); }
static inline void     rt_w64_g(uint32_t a, uint64_t v) { memcpy(g_mem + a, &v, 8); }
static inline void    *rt_g2h(uint32_t a) { return g_mem + a; }

bool     mem_init(void);
bool     mem_commit(uint32_t addr, uint32_t size);
void     mem_decommit(uint32_t addr, uint32_t size);
bool     mem_is_committed(uint32_t addr);

/* range allocator for a guest region (memblocks, stacks) */
uint32_t mem_region_alloc(int region, uint32_t size, uint32_t align);  /* 0=user, 1=cdram */
void     mem_region_free(uint32_t addr);

/* ---------------- guest heap (in-band allocator over a guest range) ---------------- */
typedef struct GHeap GHeap;
GHeap   *gheap_create(uint32_t base, uint32_t size, const char *name);
void     gheap_destroy(GHeap *h);
uint32_t gheap_alloc(GHeap *h, uint32_t size, uint32_t align);
void     gheap_free(GHeap *h, uint32_t p);
uint32_t gheap_realloc(GHeap *h, uint32_t p, uint32_t size);
uint32_t gheap_usable(GHeap *h, uint32_t p);
void     gheap_stats(GHeap *h, uint32_t *total, uint32_t *used, uint32_t *max_free);
bool     gheap_owns(GHeap *h, uint32_t p);

/* ---------------- loader ---------------- */
typedef struct ModuleImage {
    uint32_t seg_vaddr[4], seg_memsz[4], seg_count;
    uint32_t module_start, module_stop, module_info;
    uint32_t tls_init, tls_filesz, tls_memsz;
    uint32_t proc_param;
    uint32_t main_prio, main_stack, main_attr, main_affinity;
    char     main_name[32];
    uint32_t libc_heap_size;
} ModuleImage;
extern ModuleImage g_eboot;
bool        loader_load_eboot(const char *path);
uint32_t    loader_stub_to_nid(uint32_t stub_addr);         /* 0 if not an import stub */
const char *loader_nid_lib(uint32_t nid);                   /* library name of an imported NID */
uint32_t    loader_var_addr(uint32_t nid);                  /* placeholder address of a var import */
const char *loader_func_name(uint32_t addr);                /* from meta/functions.json if loaded */
void        loader_load_symbols(const char *functions_json);

/* ---------------- imports / dispatch ---------------- */
void        imports_init(const struct GuestFnEntry *functions, uint32_t count);
const char *imports_name(uint32_t nid);
void        imports_dump_recent(FILE *f);
uint32_t    imports_trampoline(uint32_t nid);   /* guest address that calls the import (for fn pointers) */
GuestFn     rt_lookup(uint32_t addr);
RtImportFn  rt_import_prev(uint32_t nid);   /* implementation an override replaced (NULL if none) */

/* ---------------- threads ---------------- */
typedef struct KThread KThread;
struct KThread {
    int32_t   uid;
    char      name[32];
    uint32_t  entry, init_prio, prio, stack_size, attr, affinity;
    uint32_t  stack_base, tls_block;
    GuestCtx  ctx;
    pthread_t host;
    int       state;          /* 0 dormant, 1 running, 2 dead */
    int32_t   exit_status;
    uint32_t  arg_len, arg_ptr;
    pthread_cond_t cv;        /* used for waits on this thread (uses g_klock) */
    int       wake_count;     /* sceKernelWakeupThread */
    struct HostFiber *fiber_host;  /* host fiber of the thread itself (when fibers in use) */
    uint32_t  cur_fiber;      /* guest SceFiber* currently running, 0 = thread context */
    struct KThread *next;
    /* callbacks */
    int       cb_notify;
    /* diagnostics (watchdog thread dump) */
    const char *wait_kind; uint32_t wait_obj;
    uint32_t  last_nid, last_lr; uint64_t last_t;
    volatile uint32_t in_nid;  /* NID of the import this thread is inside (0 = running guest code); perf sampler */
};
extern pthread_mutex_t g_klock;      /* the big kernel lock: protects all kernel objects */
KThread *kthread_self(void);
void     kthread_dump_all(const char *why);
void     watchdog_start(void);
void     kthread_init_main(void);
int32_t  kthread_create(const char *name, uint32_t entry, int prio, uint32_t stack, uint32_t attr, uint32_t affinity);
int      kthread_start(int32_t uid, uint32_t arglen, uint32_t argp);
void     kthread_run_main(void);     /* creates + starts the eboot main thread, returns immediately */
int      kthread_wait_all(void);     /* host main loop: returns when process exits */
void     rt_process_exit(int code);
extern volatile int g_process_exit;
int      kwait(pthread_cond_t *cv, uint32_t timeout_ptr_guest, GuestCtx *c, uint64_t *deadline_out); /* helper */
void     rt_ctx_bind(GuestCtx *c);   /* set rt_current_ctx for this host thread */
uint32_t kthread_alloc_tls(void);    /* allocate TLS block, returns TPIDRURO value */

/* ---------------- io ---------------- */
void        io_init(const char *app_root, const char *data_root);
bool        io_translate(const char *guest_path, char *host, size_t hostsz);  /* device path -> host path */
const char *io_app_root(void);
const char *io_data_root(void);

/* ---------------- misc ---------------- */
void        rt_set_meta_dir(const char *dir);
const char *rt_meta_dir(void);
void        crash_install(const struct GuestFnEntry *functions, uint32_t count);
void        rt_dump_context(const char *why);   /* guest regs + stack scan + stack strings to the log */
void        log_open(const char *path);
void        rt_note_missing(uint32_t target);
uint32_t    libc_heap_init(void);
void        libc_init(void);

/* export tables of core sub-files */
extern const RtExport rt_exports_core_kernel[];
extern const RtExport rt_exports_core_sync[];
extern const RtExport rt_exports_core_libc[];
extern const RtExport rt_exports_core_io[];
extern const RtExport rt_exports_core_fios[];
extern const RtExport rt_exports_core_fiber[];
extern const RtExport rt_exports_core_stubs[];
extern const RtExport rt_exports_core_overrides[];

/* Vita error codes we use */
#define SCE_OK                              0
#define SCE_KERNEL_ERROR_ERROR              0x80020001
#define SCE_KERNEL_ERROR_INVALID_ARGUMENT   0x80020003
#define SCE_KERNEL_ERROR_ILLEGAL_SIZE       0x80020005
#define SCE_KERNEL_ERROR_NO_MEMORY          0x80020190
#define SCE_KERNEL_ERROR_UNKNOWN_UID        0x800201A0
#define SCE_KERNEL_ERROR_ILLEGAL_THREAD_ID  0x80028001
#define SCE_KERNEL_ERROR_NOT_DORMANT        0x80028019
#define SCE_KERNEL_ERROR_WAIT_TIMEOUT       0x80028005
#define SCE_KERNEL_ERROR_WAIT_CANCEL        0x80028006
#define SCE_KERNEL_ERROR_WAIT_DELETE        0x80028007
#define SCE_KERNEL_ERROR_SEMA_ZERO          0x80028041
#define SCE_KERNEL_ERROR_SEMA_OVF           0x80028042
#define SCE_KERNEL_ERROR_EVF_COND           0x80028047
#define SCE_KERNEL_ERROR_EVF_MULTI          0x80028046
#define SCE_KERNEL_ERROR_MUTEX_RECURSIVE    0x800280C2
#define SCE_KERNEL_ERROR_MUTEX_LOCK_OVF     0x800280C3
#define SCE_KERNEL_ERROR_MUTEX_UNLOCK_UDF   0x800280C4
#define SCE_KERNEL_ERROR_MUTEX_FAILED_TO_OWN 0x800280C6
#define SCE_KERNEL_ERROR_MUTEX_NOT_OWNED    0x800280C7
#define SCE_KERNEL_ERROR_LW_MUTEX_RECURSIVE 0x800281C2
#define SCE_KERNEL_ERROR_LW_MUTEX_LOCK_OVF  0x800281C3
#define SCE_KERNEL_ERROR_LW_MUTEX_UNLOCK_UDF 0x800281C4
#define SCE_KERNEL_ERROR_LW_MUTEX_FAILED_TO_OWN 0x800281C6
#define SCE_KERNEL_ERROR_LW_MUTEX_NOT_OWNED 0x800281C7

#define SCE_ERROR_ERRNO_ENOENT   0x80010002
#define SCE_ERROR_ERRNO_EBADF    0x80010009
#define SCE_ERROR_ERRNO_EACCES   0x8001000D
#define SCE_ERROR_ERRNO_EEXIST   0x80010011
#define SCE_ERROR_ERRNO_EINVAL   0x80010016
#define SCE_ERROR_ERRNO_EMFILE   0x80010018
#define SCE_ERROR_ERRNO_ENOTDIR  0x80010014

/* UID object types */
enum { UID_THREAD = 1, UID_SEMA, UID_EVF, UID_MUTEX, UID_COND, UID_LWMUTEX, UID_LWCOND, UID_MSGPIPE,
       UID_CALLBACK, UID_MEMBLOCK, UID_FILE, UID_DIR, UID_OTHER };

#ifdef __cplusplus
}
#endif
#endif
