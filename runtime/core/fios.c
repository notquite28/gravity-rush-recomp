/* fios.c — native SceFios2 (replaces game-shipped libfios2.suprx).
 * All operations complete synchronously; async variants return an op handle whose result is kept
 * until sceFiosOpDelete. Archives mounted with sceFiosArchiveMountSync (PSARC dearchiver filter)
 * are served by psarc.c; everything else maps to host files through io_translate().
 *
 * ABI notes (AAPCS softfp): SceFiosSize/SceFiosOffset are int64 -> even register pair or 8-aligned
 * stack slot; SceFiosBuffer {void*,size_t} by value takes 2 words. */
#include "rt.h"
#include "psarc.h"
#include <stdlib.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>
#ifndef _WIN32
#include <unistd.h>   /* ftruncate (Android/bionic needs it explicitly) */
#endif

#define FIOS_OK                 0
/* Confirmed from game code: EOF = 0x80820010 (DHRead loop at 0x810039d8), BAD_OP = 0x8082000A (op-done
 * poll at 0x810034bc treats "op no longer exists" as finished). The numbering matches the PS3 FIOS list
 * shifted by one, which gives the others (BAD_PATH/BAD_FH/NOENT are inferred). */
#define FIOS_ERROR_TOO_MANY     0x80820002
#define FIOS_ERROR_BAD_PATH     0x80820005
#define FIOS_ERROR_BAD_OP       0x8082000A
#define FIOS_ERROR_BAD_FH       0x8082000B
#define FIOS_ERROR_EOF          0x80820010
#define FIOS_ERROR_NOENT        0x80820005   /* = BAD_PATH; the game asserts (spins at 0x81001aa8) on anything but 5, 0xB, 0xC */
#define FIOS_ERROR_ACCESS       0x8082000C

typedef struct {
    const char *name;
    uint32_t size, offset, length;
    uint8_t original[16];
    const uint8_t *replacement;   /* NULL clears the range */
} SplashPatch;

typedef struct { int used; FILE *f; Psarc *arc; int entry; uint64_t pos, size; char path[512]; int is_mount; const SplashPatch *splash; } FFh;
typedef struct { int used; DIR *d; Psarc *arc; char dir[512]; int idx; char host[1024]; PsarcChild *kids; int nkids; } FDh;
typedef struct { int used; int32_t id; int64_t result; uint32_t err; } FOp;
typedef struct { char point[256]; size_t len; Psarc *arc; int32_t fh; } FMount;

#define NFH 512
#define NDH 64
#define NOP 1024
static FFh g_fh[NFH]; static FDh g_dh[NDH]; static FOp g_op[NOP];
static FMount g_mounts[16]; static int g_nmounts;
static pthread_mutex_t g_flock = PTHREAD_MUTEX_INITIALIZER;
static int g_psarc_filter;
static int g_skip_startup_splashes;

/* PCSA00011 01.01: return immediately from warning() and sce_logo().
 * The Japan Studio logo is a texture in the apple scene; clear only its
 * pixels so the camera, fades and touch prompt still run normally. */
static const uint8_t lua_return[] = {0x1e, 0x00, 0x80, 0x00};  /* RETURN R0 1 */
static const SplashPatch splash_patches[] = {
    {"lua/Game/World/Title/Setup.lua", 4677, 563, sizeof(lua_return),
     {0x05, 0x00, 0x00, 0x00, 0x0b, 0x40, 0x40, 0x00, 0x81, 0x80, 0x00, 0x00, 0x1c, 0x80, 0x80, 0x01}, lua_return},
    {"lua/Game/World/Title/new_game.lua", 1151, 108, sizeof(lua_return),
     {0x05, 0x00, 0x00, 0x00, 0x0b, 0x40, 0x40, 0x00, 0x81, 0x80, 0x00, 0x00, 0x1c, 0x80, 0x80, 0x01}, lua_return},
    {"tex/gp_m_jstudio_logo.gfx", 699392, 320, 0xaaab0,
     {0x47, 0x58, 0x54, 0x00, 0x02, 0x00, 0x00, 0x10, 0x01, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00}, NULL},
};

static const SplashPatch *splash_patch_for(FFh *f) {
    if (!g_skip_startup_splashes) return NULL;
    for (size_t i = 0; i < sizeof splash_patches / sizeof splash_patches[0]; i++) {
        const SplashPatch *p = &splash_patches[i];
        if (f->size != p->size || psarc_find(f->arc, p->name) != f->entry) continue;
        uint8_t original[sizeof p->original];
        /* The texture signature is at the start of the embedded GXT header. */
        uint32_t check_offset = p->replacement ? p->offset : p->offset - 64;
        if (psarc_read(f->arc, f->entry, check_offset, original, sizeof original) != sizeof original ||
            memcmp(original, p->original, sizeof original)) {
            RT_LOGW("fios: unexpected startup splash asset %s", p->name);
            return NULL;
        }
        RT_LOGI("fios: skipping startup splash in %s", p->name);
        return p;
    }
    return NULL;
}

static int32_t g_op_next = 1;
/* op handles are unique (never reused while the game might still poll an old one): slot = id % NOP */
static int32_t op_new(int64_t result, uint32_t err) {
    pthread_mutex_lock(&g_flock);
    for (int n = 0; n < NOP; n++) {
        int32_t id = g_op_next++;
        if (g_op_next <= 0) g_op_next = 1;
        FOp *o = &g_op[id % NOP];
        if (o->used || id % NOP == 0) continue;
        o->used = 1; o->id = id; o->result = result; o->err = err;
        pthread_mutex_unlock(&g_flock); return id;
    }
    pthread_mutex_unlock(&g_flock);
    RT_LOGE("fios: op table full");
    return 0;
}
static FOp *op_get(int32_t op) { FOp *o = op > 0 ? &g_op[op % NOP] : NULL; return (o && o->used && o->id == op) ? o : NULL; }


/* ---------------- completion callbacks ----------------
 * SceFiosOpAttr: +0 s64 deadline, +8 pCallback, +0xC pCallbackContext, +0x10 prio|flags, ...
 * callback(int)(void *ctx, SceFiosOp op, SceFiosOpEvent event, int err); event 1 = COMPLETE.
 * Real FIOS calls it from its own thread after the op finishes; we queue and run them on a
 * runtime-created guest thread so the op handle is already returned to the caller. */
typedef struct CbItem { uint32_t cb, ctx; int32_t op; uint32_t err; struct CbItem *next; } CbItem;
static CbItem *g_cbq_head, *g_cbq_tail;
static pthread_mutex_t g_cbq_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cbq_cv = PTHREAD_COND_INITIALIZER;
static int g_cb_thread;

static void fios_cb_thread(GuestCtx *c) {
    for (;;) {
        pthread_mutex_lock(&g_cbq_lock);
        while (!g_cbq_head) pthread_cond_wait(&g_cbq_cv, &g_cbq_lock);
        CbItem *it = g_cbq_head; g_cbq_head = it->next; if (!g_cbq_head) g_cbq_tail = NULL;
        pthread_mutex_unlock(&g_cbq_lock);
        rt_call_guest(c, it->cb, 4, it->ctx, (uint32_t)it->op, 1u, it->err);
        free(it);
    }
}
static int32_t op_done(GuestCtx *c, uint32_t attr, int64_t result, uint32_t err) {
    int32_t op = op_new(result, err);
    uint32_t cb = attr ? R32(c, attr + 8) : 0;
    if (cb && op) {
        if (!g_cb_thread) {
            g_cb_thread = 1;
            int32_t t = kthread_create("FIOS2 callback (rt)", rt_make_thunk(fios_cb_thread, "fios_cb_thread"), 140, 0x10000, 0, 0);
            kthread_start(t, 0, 0);
        }
        CbItem *it = (CbItem *)calloc(1, sizeof *it);
        it->cb = cb; it->ctx = R32(c, attr + 0xC); it->op = op; it->err = err;
        pthread_mutex_lock(&g_cbq_lock);
        if (g_cbq_tail) g_cbq_tail->next = it; else g_cbq_head = it;
        g_cbq_tail = it;
        pthread_cond_signal(&g_cbq_cv);
        pthread_mutex_unlock(&g_cbq_lock);
    }
    return op;
}

static FFh *fh_get(int32_t fh) { return (fh > 0 && fh < NFH && g_fh[fh].used) ? &g_fh[fh] : NULL; }
static int32_t fh_new(void) {
    pthread_mutex_lock(&g_flock);
    for (int i = 1; i < NFH; i++) if (!g_fh[i].used) { memset(&g_fh[i], 0, sizeof g_fh[i]); g_fh[i].used = 1; pthread_mutex_unlock(&g_flock); return i; }
    pthread_mutex_unlock(&g_flock);
    return 0;
}

/* resolve a fios path: archive (arc, entry) or host path */
static int resolve(const char *path, Psarc **arc, const char **inner, char *host, size_t cap) {
    *arc = NULL;
    for (int i = 0; i < g_nmounts; i++) {
        FMount *m = &g_mounts[i];
        if (!strncmp(path, m->point, m->len) && (path[m->len] == '/' || path[m->len] == 0 || m->point[m->len - 1] == '/')) {
            *arc = m->arc; *inner = path + m->len;
            return 1;
        }
    }
    io_translate(path, host, cap);
    return 0;
}

static uint32_t open_common(const char *path, uint32_t openflags, int32_t *out_fh) {
    Psarc *arc; const char *inner; char host[1024];
    int32_t fh = fh_new();
    if (!fh) return FIOS_ERROR_TOO_MANY;
    FFh *f = &g_fh[fh];
    snprintf(f->path, sizeof f->path, "%s", path);
    if (resolve(path, &arc, &inner, host, sizeof host)) {
        int e = psarc_find(arc, inner);
        if (e < 0) { f->used = 0; RT_LOGI("fios open %s -> not in archive", path); return FIOS_ERROR_NOENT; }
        f->arc = arc; f->entry = e; f->size = psarc_size(arc, e);
        f->splash = splash_patch_for(f);
    } else {
        int write = (openflags & 2) != 0;   /* SCE_FIOS_O_WRITE */
        const char *mode = write ? ((openflags & 0x10 /*TRUNC*/) ? "w+b" : "r+b") : "rb";
        FILE *hf = fopen(host, mode);
        if (!hf && write && (openflags & 0x08 /*CREAT*/)) hf = fopen(host, "w+b");
        if (!hf) { f->used = 0; RT_LOGI("fios open %s (%s) -> FAILED", path, host); return FIOS_ERROR_NOENT; }
        f->f = hf;
        struct stat st; f->size = stat(host, &st) == 0 ? (uint64_t)st.st_size : 0;
    }
    RT_LOGI("fios open %s -> fh %d (%s, %llu bytes)", path, fh, f->arc ? "archive" : "host", (unsigned long long)f->size);
    *out_fh = fh;
    return 0;
}

static int64_t fh_pread(FFh *f, uint32_t gbuf, uint64_t len, uint64_t off) {
    if (f->arc) {
        uint8_t *dst = g_mem + gbuf;
        int64_t got = psarc_read(f->arc, f->entry, off, dst, len);
        const SplashPatch *p = f->splash;
        if (p && got > 0) {
            uint64_t start = off > p->offset ? off : p->offset;
            uint64_t end = (uint64_t)p->offset + p->length;
            if (off + got < end) end = off + got;
            if (end > start) {
                if (p->replacement) memcpy(dst + (start - off), p->replacement + (start - p->offset), end - start);
                else memset(dst + (start - off), 0, end - start);
            }
        }
        return got;
    }
#ifdef _WIN32
    _fseeki64(f->f, (long long)off, SEEK_SET);
#else
    fseeko(f->f, (off_t)off, SEEK_SET);
#endif
    return (int64_t)fread(g_mem + gbuf, 1, (size_t)len, f->f);
}
static int64_t fh_pwrite(FFh *f, uint32_t gbuf, uint64_t len, uint64_t off) {
    if (f->arc) return -1;
#ifdef _WIN32
    _fseeki64(f->f, (long long)off, SEEK_SET);
#else
    fseeko(f->f, (off_t)off, SEEK_SET);
#endif
    int64_t n = (int64_t)fwrite(g_mem + gbuf, 1, (size_t)len, f->f);
    fflush(f->f);
    if (off + (uint64_t)n > f->size) f->size = off + (uint64_t)n;
    return n;
}

/* ---------------- init ---------------- */
static void f_Initialize(GuestCtx *c) {
    const char *skip = getenv("GR_SKIP_STARTUP_SPLASHES");
    g_skip_startup_splashes = skip && !strcmp(skip, "1");
    RT_LOGI("sceFiosInitialize(%08x)", ARG(0));
    RET(0);
}
static void f_Terminate(GuestCtx *c) { RET(0); }
static void f_IsInitialized(GuestCtx *c) { RET(1); }

/* ---------------- file handles ---------------- */
static void f_FHOpenSync(GuestCtx *c) {
    /* (attr, SceFiosFH *out, path, SceFiosOpenParams *params) ; params: u32 openFlags (low 16) ... */
    uint32_t flags = ARG(3) ? R32(c, ARG(3)) & 0xffff : 1;
    int32_t fh = 0;
    uint32_t r = open_common(G2HS(ARG(2)), flags, &fh);
    if (ARG(1)) W32(c, ARG(1), r ? 0 : (uint32_t)fh);
    RET(r);
}
static void f_FHOpen(GuestCtx *c) {
    uint32_t flags = ARG(3) ? R32(c, ARG(3)) & 0xffff : 1;
    int32_t fh = 0;
    uint32_t r = open_common(G2HS(ARG(2)), flags, &fh);
    if (ARG(1)) W32(c, ARG(1), r ? 0 : (uint32_t)fh);
    RET(op_done(c, ARG(0), r ? 0 : fh, r));
}
static void f_FHClose(GuestCtx *c) {
    FFh *f = fh_get((int32_t)ARG(1));
    if (f) { if (f->f) fclose(f->f); f->used = 0; }
    RET(op_done(c, ARG(0), 0, f ? 0 : FIOS_ERROR_BAD_FH));
}
static void f_FHCloseSync(GuestCtx *c) {
    FFh *f = fh_get((int32_t)ARG(1));
    if (f) { if (f->f) fclose(f->f); f->used = 0; }
    RET(f ? 0 : FIOS_ERROR_BAD_FH);
}
static void f_FHRead(GuestCtx *c) {
    /* (attr, fh, buf, [r3 pad], int64 len @stack0) */
    FFh *f = fh_get((int32_t)ARG(1));
    if (!f) { RET(op_done(c, ARG(0), 0, FIOS_ERROR_BAD_FH)); return; }
    int64_t n = fh_pread(f, ARG(2), ARG64(4), f->pos);
    if (n > 0) f->pos += (uint64_t)n;
    RET(op_done(c, ARG(0), n < 0 ? 0 : n, n < 0 ? FIOS_ERROR_ACCESS : 0));
}
static void f_FHReadSync(GuestCtx *c) {
    FFh *f = fh_get((int32_t)ARG(1));
    if (!f) { RET64((int64_t)(int32_t)FIOS_ERROR_BAD_FH); return; }
    int64_t n = fh_pread(f, ARG(2), ARG64(4), f->pos);
    if (n > 0) f->pos += (uint64_t)n;
    RET64(n);
}
static void f_FHPread(GuestCtx *c) {
    /* (attr, fh, buf, [pad], int64 len @s0, int64 off @s2) */
    FFh *f = fh_get((int32_t)ARG(1));
    if (!f) { RET(op_done(c, ARG(0), 0, FIOS_ERROR_BAD_FH)); return; }
    int64_t n = fh_pread(f, ARG(2), ARG64(4), ARG64(6));
    RET(op_done(c, ARG(0), n < 0 ? 0 : n, n < 0 ? FIOS_ERROR_ACCESS : 0));
}
static void f_FHPreadSync(GuestCtx *c) {
    FFh *f = fh_get((int32_t)ARG(1));
    if (!f) { RET64((int64_t)(int32_t)FIOS_ERROR_BAD_FH); return; }
    RET64(fh_pread(f, ARG(2), ARG64(4), ARG64(6)));
}
static void f_FHWrite(GuestCtx *c) {
    FFh *f = fh_get((int32_t)ARG(1));
    if (!f) { RET(op_done(c, ARG(0), 0, FIOS_ERROR_BAD_FH)); return; }
    int64_t n = fh_pwrite(f, ARG(2), ARG64(4), f->pos);
    if (n > 0) f->pos += (uint64_t)n;
    RET(op_done(c, ARG(0), n < 0 ? 0 : n, n < 0 ? FIOS_ERROR_ACCESS : 0));
}
static void f_FHPwrite(GuestCtx *c) {
    FFh *f = fh_get((int32_t)ARG(1));
    if (!f) { RET(op_done(c, ARG(0), 0, FIOS_ERROR_BAD_FH)); return; }
    int64_t n = fh_pwrite(f, ARG(2), ARG64(4), ARG64(6));
    RET(op_done(c, ARG(0), n < 0 ? 0 : n, n < 0 ? FIOS_ERROR_ACCESS : 0));
}
static void f_FHSeek(GuestCtx *c) {
    /* SceFiosOffset sceFiosFHSeek(SceFiosFH fh, SceFiosOffset off @r2:r3, SceFiosWhence whence @s0) */
    FFh *f = fh_get((int32_t)ARG(0));
    if (!f) { RET64((int64_t)(int32_t)FIOS_ERROR_BAD_FH); return; }
    int64_t off = (int64_t)ARG64(2);
    int wh = (int)ARG(4);
    int64_t np = wh == 0 ? off : wh == 1 ? (int64_t)f->pos + off : (int64_t)f->size + off;
    if (np < 0) np = 0;
    f->pos = (uint64_t)np;
    RET64(np);
}
static void f_FHTell(GuestCtx *c) { FFh *f = fh_get((int32_t)ARG(0)); RET64(f ? (int64_t)f->pos : 0); }
static void f_FHGetSize(GuestCtx *c) { FFh *f = fh_get((int32_t)ARG(0)); RET64(f ? (int64_t)f->size : 0); }

/* ---------------- whole-file helpers ---------------- */
static int64_t file_size(const char *path, uint32_t *err) {
    Psarc *arc; const char *inner; char host[1024];
    *err = 0;
    if (resolve(path, &arc, &inner, host, sizeof host)) {
        int e = psarc_find(arc, inner);
        if (e < 0) { *err = FIOS_ERROR_NOENT; return -1; }
        return (int64_t)psarc_size(arc, e);
    }
    struct stat st;
    if (stat(host, &st) != 0) { *err = FIOS_ERROR_NOENT; return -1; }
    return st.st_size;
}
static void f_FileGetSizeSync(GuestCtx *c) {
    uint32_t err; int64_t s = file_size(G2HS(ARG(1)), &err);
    RT_LOGI("fios getsize %s -> %lld", G2HS(ARG(1)), (long long)s);
    RET64(err ? (int64_t)(int32_t)err : s);
}
static void f_FileGetSize(GuestCtx *c) {
    uint32_t err; int64_t s = file_size(G2HS(ARG(1)), &err);
    RET(op_done(c, ARG(0), err ? 0 : s, err));
}
static int64_t file_read(const char *path, uint32_t buf, uint64_t len, uint64_t off, uint32_t *err) {
    int32_t fh = 0;
    *err = open_common(path, 1, &fh);
    if (*err) return -1;
    int64_t n = fh_pread(&g_fh[fh], buf, len, off);
    if (g_fh[fh].f) fclose(g_fh[fh].f);
    g_fh[fh].used = 0;
    return n;
}
static void f_FileReadSync(GuestCtx *c) {
    /* (attr, path, buf, [pad], int64 len @s0, int64 off @s2) */
    uint32_t err; int64_t n = file_read(G2HS(ARG(1)), ARG(2), ARG64(4), ARG64(6), &err);
    RET64(err ? (int64_t)(int32_t)err : n);
}
static void f_FileRead(GuestCtx *c) {
    uint32_t err; int64_t n = file_read(G2HS(ARG(1)), ARG(2), ARG64(4), ARG64(6), &err);
    RET(op_done(c, ARG(0), err ? 0 : n, err));
}
static int64_t file_write(GuestCtx *c, const char *path, uint32_t buf, uint64_t len, uint64_t off, uint32_t *err) {
    (void)c;
    Psarc *arc; const char *inner; char host[1024];
    *err = 0;
    if (resolve(path, &arc, &inner, host, sizeof host)) { *err = FIOS_ERROR_ACCESS; return -1; }
    FILE *f = fopen(host, "r+b");
    if (!f) f = fopen(host, "w+b");
    if (!f) { *err = FIOS_ERROR_ACCESS; return -1; }
#ifdef _WIN32
    _fseeki64(f, (long long)off, SEEK_SET);
#else
    fseeko(f, (off_t)off, SEEK_SET);
#endif
    int64_t n = (int64_t)fwrite(g_mem + buf, 1, (size_t)len, f);
    fclose(f);
    RT_LOGI("fios write %s %lld bytes @%lld", path, (long long)n, (long long)off);
    return n;
}
static void f_FileWriteSync(GuestCtx *c) {
    uint32_t err; int64_t n = file_write(c, G2HS(ARG(1)), ARG(2), ARG64(4), ARG64(6), &err);
    RET64(err ? (int64_t)(int32_t)err : n);
}
static void f_FileWrite(GuestCtx *c) {
    uint32_t err; int64_t n = file_write(c, G2HS(ARG(1)), ARG(2), ARG64(4), ARG64(6), &err);
    RET(op_done(c, ARG(0), err ? 0 : n, err));
}
static void f_FileTruncateSync(GuestCtx *c) {
    /* (attr, path, int64 len @r2:r3) */
    char host[1024]; Psarc *arc; const char *inner;
    if (resolve(G2HS(ARG(1)), &arc, &inner, host, sizeof host)) { RET(FIOS_ERROR_ACCESS); return; }
    FILE *f = fopen(host, "r+b"); if (!f) f = fopen(host, "w+b");
    if (!f) { RET(FIOS_ERROR_ACCESS); return; }
#ifdef _WIN32
    int r = _chsize_s(_fileno(f), (long long)ARG64(2));
#else
    int r = ftruncate(fileno(f), (off_t)ARG64(2));
#endif
    fclose(f);
    RET(r ? FIOS_ERROR_ACCESS : 0);
}
static void f_Exists(GuestCtx *c) {
    uint32_t err; file_size(G2HS(ARG(1)), &err);
    if (ARG(2)) W8(c, ARG(2), err ? 0 : 1);
    RET(0);
}

/* ---------------- directories ---------------- */
static void f_DHOpenSync(GuestCtx *c) {
    /* (attr, SceFiosDH *out, path, SceFiosBuffer buf (r3 + s0)) */
    const char *path = G2HS(ARG(2));
    Psarc *arc; const char *inner; char host[1024];
    pthread_mutex_lock(&g_flock);
    int i; for (i = 1; i < NDH && g_dh[i].used; i++) {}
    if (i == NDH) { pthread_mutex_unlock(&g_flock); RET(FIOS_ERROR_TOO_MANY); return; }
    FDh *d = &g_dh[i]; memset(d, 0, sizeof *d); d->used = 1;
    pthread_mutex_unlock(&g_flock);
    if (resolve(path, &arc, &inner, host, sizeof host)) {
        if (!psarc_is_dir(arc, inner)) { d->used = 0; RET(FIOS_ERROR_NOENT); return; }
        d->arc = arc; d->nkids = psarc_children(arc, inner, &d->kids); d->idx = 0;
    } else {
        d->d = opendir(host);
        if (!d->d) { d->used = 0; RT_LOGI("fios dhopen %s -> FAILED", path); RET(FIOS_ERROR_NOENT); return; }
        snprintf(d->host, sizeof d->host, "%s", host);
    }
    snprintf(d->dir, sizeof d->dir, "%s", path);
    if (ARG(1)) W32(c, ARG(1), (uint32_t)i);
    RT_LOGI("fios dhopen %s -> dh %d%s", path, i, d->arc ? " (archive)" : "");
    RET(0);
}
static void f_DHReadSync(GuestCtx *c) {
    /* (attr, dh, SceFiosDirEntry *out): {s64 fileSize; u32 statFlags; u16 nameLength; u16 fullPathLength;
     *  u16 offsetToName; u16 reserved[3]; char fullPath[1024]} */
    int32_t dh = (int32_t)ARG(1);
    if (dh <= 0 || dh >= NDH || !g_dh[dh].used) { RET(FIOS_ERROR_BAD_FH); return; }
    FDh *d = &g_dh[dh];
    char name[512]; uint64_t size = 0; int isdir = 0;
    if (d->arc) {
        if (d->idx >= d->nkids) { RET(FIOS_ERROR_EOF); return; }
        PsarcChild *k = &d->kids[d->idx++];
        snprintf(name, sizeof name, "%s", k->name); size = k->size; isdir = k->is_dir;
    } else {
        struct dirent *de;
        while ((de = readdir(d->d)) && (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))) {}
        if (!de) { RET(FIOS_ERROR_EOF); return; }
        snprintf(name, sizeof name, "%s", de->d_name);
        char full[1600]; snprintf(full, sizeof full, "%s/%s", d->host, name);
        struct stat st; if (stat(full, &st) == 0) { size = (uint64_t)st.st_size; isdir = S_ISDIR(st.st_mode); }
    }
    uint32_t p = ARG(2);
    char full[1024];
    size_t dl = strlen(d->dir);
    snprintf(full, sizeof full, "%s%s%s", d->dir, (dl && d->dir[dl - 1] == '/') ? "" : "/", name);
    memset(G2H(p), 0, 24);
    W64(c, p, isdir ? 0 : size);
    W32(c, p + 8, isdir ? 1 | 2 : 2 | 4);
    W16(c, p + 12, (uint16_t)strlen(name));
    W16(c, p + 14, (uint16_t)strlen(full));
    W16(c, p + 16, (uint16_t)(strlen(full) - strlen(name)));
    snprintf((char *)G2H(p + 24), 1024, "%s", full);
    RET(0);
}
static void f_DHCloseSync(GuestCtx *c) {
    int32_t dh = (int32_t)ARG(1);
    if (dh <= 0 || dh >= NDH || !g_dh[dh].used) { RET(FIOS_ERROR_BAD_FH); return; }
    if (g_dh[dh].d) closedir(g_dh[dh].d);
    free(g_dh[dh].kids); g_dh[dh].kids = NULL; g_dh[dh].nkids = 0;
    g_dh[dh].used = 0;
    RET(0);
}

/* ---------------- archives ---------------- */
static void f_ArchiveGetMountBufferSizeSync(GuestCtx *c) {
    RT_LOGI("sceFiosArchiveGetMountBufferSizeSync(%s)", G2HS(ARG(1)));
    RET(64 * 1024);
}
static void f_ArchiveMountSync(GuestCtx *c) {
    /* (attr, SceFiosFH *outFH, archivePath, mountPoint, SceFiosBuffer buf @s0,s1, openParams @s2) */
    const char *arcpath = G2HS(ARG(2)), *point = G2HS(ARG(3));
    char host[1024]; Psarc *inarc; const char *inner;
    if (resolve(arcpath, &inarc, &inner, host, sizeof host)) { RT_LOGE("fios: nested archive mount unsupported (%s)", arcpath); RET(FIOS_ERROR_BAD_PATH); return; }
    Psarc *a = psarc_open(host);
    RT_LOGI("sceFiosArchiveMountSync(%s -> %s) host %s : %s", arcpath, point, host, a ? "ok" : "FAILED");
    if (!a || g_nmounts >= 16) { RET(FIOS_ERROR_NOENT); return; }
    int32_t fh = fh_new();
    FMount *m = &g_mounts[g_nmounts++];
    snprintf(m->point, sizeof m->point, "%s", point);
    m->len = strlen(m->point);
    while (m->len > 1 && m->point[m->len - 1] == '/') m->point[--m->len] = 0;
    m->arc = a; m->fh = fh;
    g_fh[fh].is_mount = 1; snprintf(g_fh[fh].path, sizeof g_fh[fh].path, "%s", arcpath);
    if (ARG(1)) W32(c, ARG(1), (uint32_t)fh);
    RET(0);
}
static void f_ArchiveUnmountSync(GuestCtx *c) {
    int32_t fh = (int32_t)ARG(1);
    for (int i = 0; i < g_nmounts; i++) if (g_mounts[i].fh == fh) {
        psarc_close(g_mounts[i].arc);
        g_mounts[i] = g_mounts[--g_nmounts];
        g_fh[fh].used = 0;
        RET(0); return;
    }
    RET(FIOS_ERROR_BAD_FH);
}
static void f_IOFilterAdd(GuestCtx *c) {
    RT_LOGI("sceFiosIOFilterAdd(index %d, callback %08x, ctx %08x)", (int)ARG(0), ARG(1), ARG(2));
    g_psarc_filter = 1;
    RET(0);
}
static void f_IOFilterRemove(GuestCtx *c) { RET(0); }
static void f_IOFilterPsarcDearchiver(GuestCtx *c) { RT_LOGW("sceFiosIOFilterPsarcDearchiver called directly"); RET(0); }

/* ---------------- ops ---------------- */
static void f_OpWait(GuestCtx *c) { FOp *o = op_get((int32_t)ARG(0)); RET(o ? o->err : FIOS_ERROR_BAD_OP); }
static void f_OpGetError(GuestCtx *c) { FOp *o = op_get((int32_t)ARG(0)); RET(o ? o->err : FIOS_ERROR_BAD_OP); }
static void f_OpIsDone(GuestCtx *c) { RET(1); }
static void f_OpGetActualCount(GuestCtx *c) { FOp *o = op_get((int32_t)ARG(0)); RET64(o ? o->result : 0); }
static void f_OpDelete(GuestCtx *c) { FOp *o = op_get((int32_t)ARG(0)); if (o) o->used = 0; RET(0); }
static void f_OpCancel(GuestCtx *c) { RET(0); }

const RtExport rt_exports_core_fios[] = {
    E(sceFiosInitialize, f_Initialize), E(sceFiosTerminate, f_Terminate), E(sceFiosIsInitialized, f_IsInitialized),
    E(sceFiosFHOpen, f_FHOpen), E(sceFiosFHOpenSync, f_FHOpenSync), E(sceFiosFHClose, f_FHClose), E(sceFiosFHCloseSync, f_FHCloseSync),
    E(sceFiosFHRead, f_FHRead), E(sceFiosFHReadSync, f_FHReadSync), E(sceFiosFHPread, f_FHPread), E(sceFiosFHPreadSync, f_FHPreadSync),
    E(sceFiosFHWrite, f_FHWrite), E(sceFiosFHPwrite, f_FHPwrite), E(sceFiosFHSeek, f_FHSeek), E(sceFiosFHTell, f_FHTell),
    E(sceFiosFHGetSize, f_FHGetSize),
    E(sceFiosFileGetSize, f_FileGetSize), E(sceFiosFileGetSizeSync, f_FileGetSizeSync),
    E(sceFiosFileRead, f_FileRead), E(sceFiosFileReadSync, f_FileReadSync),
    E(sceFiosFileWrite, f_FileWrite), E(sceFiosFileWriteSync, f_FileWriteSync),
    E(sceFiosFileTruncateSync, f_FileTruncateSync), E(sceFiosExistsSync, f_Exists),
    E(sceFiosDHOpenSync, f_DHOpenSync), E(sceFiosDHReadSync, f_DHReadSync), E(sceFiosDHCloseSync, f_DHCloseSync),
    E(sceFiosArchiveGetMountBufferSizeSync, f_ArchiveGetMountBufferSizeSync),
    E(sceFiosArchiveMountSync, f_ArchiveMountSync), E(sceFiosArchiveUnmountSync, f_ArchiveUnmountSync),
    E(sceFiosIOFilterAdd, f_IOFilterAdd), E(sceFiosIOFilterRemove, f_IOFilterRemove),
    E(sceFiosIOFilterPsarcDearchiver, f_IOFilterPsarcDearchiver),
    E(sceFiosOpWait, f_OpWait), E(sceFiosOpGetError, f_OpGetError), E(sceFiosOpIsDone, f_OpIsDone),
    E(sceFiosOpGetActualCount, f_OpGetActualCount), E(sceFiosOpDelete, f_OpDelete), E(sceFiosOpCancel, f_OpCancel),
    { 0, 0, 0 }
};
