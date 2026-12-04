/* rt_imports.c — NID dispatch (merged subsystem export tables), import ring buffer, rt_call,
 * rt_call_guest, native thunks, UID table. */
#include "rt.h"
#include <stdarg.h>
#include <stdlib.h>
#include <stdatomic.h>

/* ---- NID names (generated) ---- */
typedef struct { uint32_t nid; const char *lib, *name; int var; } NidName;
static const NidName g_nid_names[] = {
#include "nid_names.inc"
};
#define NNID ((int)(sizeof g_nid_names / sizeof g_nid_names[0]))

static const NidName *nid_info(uint32_t nid) {
    for (int i = 0; i < NNID; i++) if (g_nid_names[i].nid == nid) return &g_nid_names[i];
    return NULL;
}
const char *imports_name(uint32_t nid) { const NidName *n = nid_info(nid); return n ? n->name : "?"; }

/* ---- subsystem tables (present only if their subdirectory was built) ---- */
#ifdef RT_HAVE_GXM
extern const RtExport rt_exports_gxm[];
#endif
#ifdef RT_HAVE_MEDIA
extern const RtExport rt_exports_media[];
#endif
#ifdef RT_HAVE_INPUT
extern const RtExport rt_exports_input[];
#endif

/* ---- hash table nid -> export ---- */
#define HBITS 12
#define HSIZE (1u << HBITS)
typedef struct { uint32_t nid; RtImportFn fn; const char *name; const char *sub; atomic_int warned; } HEnt;
static HEnt g_hash[HSIZE];
static int g_hash_used;
static pthread_mutex_t g_tab_lock = PTHREAD_MUTEX_INITIALIZER;   /* hash inserts, thunks, uids */

static HEnt *hfind(uint32_t nid, int insert) {
    uint32_t h = (nid * 2654435761u) >> (32 - HBITS);
    for (uint32_t i = 0; i < HSIZE; i++) {
        HEnt *e = &g_hash[(h + i) & (HSIZE - 1)];
        if (e->nid == nid && (e->fn || e->name)) return e;
        if (!e->nid && !e->fn && !e->name) {
            if (!insert) return NULL;
            e->nid = nid; g_hash_used++;
            return e;
        }
    }
    return NULL;
}

/* functions replaced by the core-override table, so overrides can chain to the subsystem version */
static struct { uint32_t nid; RtImportFn fn; } g_prev[64]; static int g_nprev;
RtImportFn rt_import_prev(uint32_t nid) {
    for (int i = 0; i < g_nprev; i++) if (g_prev[i].nid == nid) return g_prev[i].fn;
    return NULL;
}
static void merge(const RtExport *t, const char *sub) {
    if (!t) return;
    int n = 0;
    for (; t->nid || t->fn; t++, n++) {
        HEnt *e = hfind(t->nid, 1);
        if (!e) { RT_LOGE("imports: hash full"); return; }
        if (!strcmp(sub, "core-override") && g_nprev < 64) { g_prev[g_nprev].nid = t->nid; g_prev[g_nprev].fn = e->fn; g_nprev++; }
        if (e->fn && strcmp(e->sub, sub) != 0)
            RT_LOGD("imports: %s overrides %s for %s", sub, e->sub, t->name);
        e->fn = t->fn; e->name = t->name; e->sub = sub;
    }
    RT_LOGI("imports: %d exports from %s", n, sub);
}

static const struct GuestFnEntry *g_guest_functions;
static uint32_t g_guest_function_count;

void imports_init(const struct GuestFnEntry *functions, uint32_t count) {
    g_guest_functions = functions;
    g_guest_function_count = count;
    merge(rt_exports_core_stubs, "core");
    merge(rt_exports_core_kernel, "core");
    merge(rt_exports_core_sync, "core");
    merge(rt_exports_core_libc, "core");
    merge(rt_exports_core_io, "core");
    merge(rt_exports_core_fios, "core");
    merge(rt_exports_core_fiber, "core");
#ifdef RT_HAVE_GXM
    merge(rt_exports_gxm, "gxm");
#endif
#ifdef RT_HAVE_MEDIA
    merge(rt_exports_media, "media");
#endif
#ifdef RT_HAVE_INPUT
    merge(rt_exports_input, "input");
#endif
    merge(rt_exports_core_overrides, "core-override");
    int impl = 0;
    for (int i = 0; i < NNID; i++) { HEnt *e = hfind(g_nid_names[i].nid, 0); if (e && e->fn) impl++; }
    RT_LOGI("imports: %d/%d game imports implemented", impl, NNID);
}

/* ---- ring buffer of recent imports ---- */
typedef struct { uint32_t nid, r0, r1, r2, r3, lr; int32_t tid; uint64_t t; } Recent;
#define NRECENT 256
static Recent g_recent[NRECENT];
static atomic_uint g_recent_idx;

void imports_dump_recent(FILE *f) {
    unsigned end = atomic_load(&g_recent_idx);
    unsigned n = end < NRECENT ? end : NRECENT;
    fprintf(f, "---- last %u imports (oldest first) ----\n", n);
    for (unsigned i = end - n; i != end; i++) {
        Recent *r = &g_recent[i % NRECENT];
        const NidName *nn = nid_info(r->nid);
        fprintf(f, "  [%10.3f ms] thr %08x %s::%s(%08x, %08x, %08x, %08x) lr=%08x\n", r->t / 1000.0, (unsigned)r->tid,
                nn ? nn->lib : "?", nn ? nn->name : "?", r->r0, r->r1, r->r2, r->r3, r->lr);
    }
}

int g_trace_imports;   /* set by GR_TRACE_IMPORTS=1 */

void rt_import(GuestCtx *c, uint32_t nid) {
    unsigned i = atomic_fetch_add(&g_recent_idx, 1) % NRECENT;
    Recent *r = &g_recent[i];
    r->nid = nid; r->r0 = c->r[0]; r->r1 = c->r[1]; r->r2 = c->r[2]; r->r3 = c->r[3]; r->lr = c->r[14];
    r->tid = c->thread ? ((KThread *)c->thread)->uid : 0; r->t = rt_time_us();
    if (c->thread) { KThread *kt = (KThread *)c->thread; kt->last_nid = nid; kt->last_lr = c->r[14]; kt->last_t = r->t; }
    HEnt *e = hfind(nid, 0);
    if (g_trace_imports) {
        const NidName *nn = nid_info(nid);
        rt_log(RT_LOG_DEBUG, "call %s(%08x, %08x, %08x, %08x) lr=%08x", nn ? nn->name : "?", c->r[0], c->r[1], c->r[2], c->r[3], c->r[14]);
    }
    if (e && e->fn) {
        KThread *kt2 = (KThread *)c->thread; uint32_t prev_in = 0;
        if (kt2) { prev_in = kt2->in_nid; kt2->in_nid = nid; }
        e->fn(c);
        if (kt2) kt2->in_nid = prev_in;
        if (g_trace_imports >= 2) { const NidName *nn = nid_info(nid); rt_log(RT_LOG_DEBUG, "  ret %s -> %08x", nn ? nn->name : "?", c->r[0]); }
        return;
    }
    if (!e) {
        pthread_mutex_lock(&g_tab_lock);
        e = hfind(nid, 1);
        if (e && !e->name) { const NidName *nn = nid_info(nid); e->name = nn ? nn->name : "?"; e->sub = "unimpl"; }
        pthread_mutex_unlock(&g_tab_lock);
    }
    if (e && atomic_exchange(&e->warned, 1) == 0) {
        const NidName *nn = nid_info(nid);
        RT_LOGW("UNIMPL %s::%s (nid %08x) args %08x %08x %08x %08x lr=%08x", nn ? nn->lib : loader_nid_lib(nid),
                nn ? nn->name : "?", nid, c->r[0], c->r[1], c->r[2], c->r[3], c->r[14]);
    }
    c->r[0] = 0;
}

/* ---- function table lookup ---- */
static struct { uint32_t addr; GuestFn fn; } *g_lk_tab;   /* open-addressed hash for indirect calls */
static uint32_t g_lk_mask;
/* Direct-mapped table over the code segment: index (addr - LK_BASE) >> 1 -> 1 + index in the
 * active guest table (0 = none). The hash is for addresses outside the segment. */
#define LK_BASE 0x81000000u
static uint32_t *g_lk_dm; static uint32_t g_lk_dm_n;
static pthread_once_t g_lk_once = PTHREAD_ONCE_INIT;
static void lk_build(void) {
    const struct GuestFnEntry *functions = g_guest_functions;
    uint32_t count = g_guest_function_count;
    uint32_t sz = 1; while (sz < count * 2u + 16u) sz <<= 1;
    __typeof__(g_lk_tab) tab = calloc(sz, sizeof *tab); g_lk_mask = sz - 1;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t a = functions[i].addr & ~1u, h = (a * 2654435761u) >> 7;
        while (tab[h & g_lk_mask].addr) h++;
        tab[h & g_lk_mask].addr = a; tab[h & g_lk_mask].fn = functions[i].fn;
    }
    uint32_t hi = 0;
    for (uint32_t i = 0; i < count; i++) { uint32_t a = functions[i].addr & ~1u; if (a >= LK_BASE && a - LK_BASE < 0x04000000u && a > hi) hi = a; }
    if (hi) {
        uint32_t n = ((hi - LK_BASE) >> 1) + 1; uint32_t *dm = calloc(n, sizeof *dm);
        if (dm) {
            for (uint32_t i = 0; i < count; i++) { uint32_t a = functions[i].addr & ~1u; if (a >= LK_BASE && a - LK_BASE < 0x04000000u) if (!dm[(a - LK_BASE) >> 1]) dm[(a - LK_BASE) >> 1] = i + 1; }
            g_lk_dm = dm; g_lk_dm_n = n;
        }
    }
    __atomic_store_n(&g_lk_tab, tab, __ATOMIC_RELEASE);
}
GuestFn rt_lookup(uint32_t addr) {
    addr &= ~1u;
    if (G_UNLIKELY(!__atomic_load_n(&g_lk_tab, __ATOMIC_ACQUIRE))) pthread_once(&g_lk_once, lk_build);
    uint32_t off = (addr - LK_BASE) >> 1;
    if (G_LIKELY(addr >= LK_BASE && off < g_lk_dm_n)) { uint32_t i = g_lk_dm[off]; return i ? g_guest_functions[i - 1].fn : NULL; }
    uint32_t h = (addr * 2654435761u) >> 7;
    for (;;) {
        uint32_t a = g_lk_tab[h & g_lk_mask].addr;
        if (a == addr) return g_lk_tab[h & g_lk_mask].fn;
        if (!a) return NULL;
        h++;
    }
}

/* ---- native thunks ---- */
typedef struct { RtImportFn fn; const char *name; } Thunk;
static Thunk g_thunks[GMAP_THUNK_SIZE / 4];
static int g_nthunks;
uint32_t rt_make_thunk(RtImportFn fn, const char *name) {
    pthread_mutex_lock(&g_tab_lock);
    int i = g_nthunks++;
    g_thunks[i].fn = fn; g_thunks[i].name = name;
    pthread_mutex_unlock(&g_tab_lock);
    return GMAP_THUNK_BASE + 4u * (uint32_t)i;
}

static pthread_mutex_t g_missing_lock = PTHREAD_MUTEX_INITIALIZER;
void rt_note_missing(uint32_t target) {
    pthread_mutex_lock(&g_missing_lock);
    char path[1024];
    snprintf(path, sizeof path, "%s/missing_functions.txt", rt_meta_dir());
    int dup = 0;
    FILE *f = fopen(path, "r");
    if (f) {
        char line[64]; unsigned v;
        while (fgets(line, sizeof line, f)) if (sscanf(line, "%x", &v) == 1 && v == (target & ~1u)) { dup = 1; break; }
        fclose(f);
    }
    if (!dup && (f = fopen(path, "a"))) { fprintf(f, "0x%08x%s\n", target & ~1u, (target & 1) ? " thumb" : " arm"); fclose(f); }
    pthread_mutex_unlock(&g_missing_lock);
}

void rt_call(GuestCtx *c, uint32_t target) {
    GuestFn fn = rt_lookup(target);
    if (fn) { fn(c); return; }
    uint32_t a = target & ~1u;
    if (a >= GMAP_THUNK_BASE && a < GMAP_THUNK_BASE + GMAP_THUNK_SIZE) {
        Thunk *t = &g_thunks[(a - GMAP_THUNK_BASE) / 4];
        if (t->fn) { t->fn(c); return; }
    }
    uint32_t nid = loader_stub_to_nid(a);
    if (nid) { rt_import(c, nid); return; }
    rt_note_missing(target);
    rt_fatal("missing function 0x%08x (called from lr=%08x)", target, c->r[14]);
}

void rt_bad_return(GuestCtx *c, uint32_t pc) {
    /* A guest function returned to an address other than the one it was called from
     * (longjmp-like control flow or a tail return into a different frame). Continue by calling it. */
    static atomic_int n;
    if (pc == GMAP_RET_MAGIC) return;
    if (atomic_fetch_add(&n, 1) < 50) RT_LOGW("bad return to %08x (lr=%08x sp=%08x)", pc, c->r[14], c->r[13]);
    rt_call(c, pc);
}

void rt_trap(GuestCtx *c, uint32_t addr) {
    rt_fatal("trap at %08x (unsupported/undefined instruction; r0=%08x lr=%08x sp=%08x)", addr, c->r[0], c->r[14], c->r[13]);
}

/* ---- calling guest code ---- */
static uint64_t call_guest_v(GuestCtx *c, uint32_t addr, int nargs, va_list ap) {
    uint32_t saved[16];
    memcpy(saved, c->r, sizeof saved);
    uint32_t args[16];
    if (nargs > 16) nargs = 16;
    for (int i = 0; i < nargs; i++) args[i] = va_arg(ap, uint32_t);
    for (int i = 0; i < nargs && i < 4; i++) c->r[i] = args[i];
    uint32_t sp = c->r[13];
    if (nargs > 4) {
        sp -= 4u * (uint32_t)(nargs - 4);
        sp &= ~7u;
        for (int i = 4; i < nargs; i++) rt_w32(c, sp + 4u * (uint32_t)(i - 4), args[i]);
    } else sp &= ~7u;
    c->r[13] = sp;
    c->r[14] = GMAP_RET_MAGIC;
    rt_call(c, addr);
    uint64_t res = (uint64_t)c->r[0] | ((uint64_t)c->r[1] << 32);
    memcpy(c->r + 2, saved + 2, sizeof(uint32_t) * 14);
    return res;
}
uint32_t rt_call_guest(GuestCtx *c, uint32_t addr, int nargs, ...) {
    va_list ap; va_start(ap, nargs);
    uint64_t r = call_guest_v(c, addr, nargs, ap);
    va_end(ap);
    return (uint32_t)r;
}
uint64_t rt_call_guest64(GuestCtx *c, uint32_t addr, int nargs, ...) {
    va_list ap; va_start(ap, nargs);
    uint64_t r = call_guest_v(c, addr, nargs, ap);
    va_end(ap);
    return r;
}

/* ---- UID table ---- */
#define NUID 65536
static struct { void *obj; int type; } g_uids[NUID];
static int g_uid_next = 1;
#define UID_BASE 0x40010000
int32_t rt_uid_alloc(void *obj, int type) {
    pthread_mutex_lock(&g_tab_lock);
    for (int n = 0; n < NUID; n++) {
        int i = g_uid_next;
        g_uid_next = (g_uid_next + 1) % NUID; if (!g_uid_next) g_uid_next = 1;
        if (!g_uids[i].obj) {
            g_uids[i].obj = obj; g_uids[i].type = type;
            pthread_mutex_unlock(&g_tab_lock);
            return UID_BASE + i * 2 + 1;
        }
    }
    pthread_mutex_unlock(&g_tab_lock);
    return (int32_t)SCE_KERNEL_ERROR_NO_MEMORY;
}
static int uid_index(int32_t uid) {
    int32_t i = (uid - UID_BASE - 1);
    if (i < 0 || (i & 1)) return -1;
    i >>= 1;
    return i < NUID ? i : -1;
}
void *rt_uid_get(int32_t uid, int type) {
    int i = uid_index(uid);
    if (i < 0) return NULL;
    if (type && g_uids[i].type != type) return NULL;
    return g_uids[i].obj;
}
void rt_uid_free(int32_t uid) {
    int i = uid_index(uid);
    if (i >= 0) { g_uids[i].obj = NULL; g_uids[i].type = 0; }
}
