/* PS Vita .pkg importer for Gravity Rush (PCSA00011).
 *
 * Own implementation written from the file-format descriptions (PKG container: AES-128-CTR with the package key;
 * sce_pfs "gamedata" layer: files.db / unicv.db with per-sector AES-CBC; SCE SELF with NPDRM segments; RIF/zRIF
 * licenses). No code was copied from other projects; the console key constants live in keys_private.h (git-ignored).
 *
 * Flow (everything streamed, the .pkg is never held in memory):
 *   1. license -> klicensee
 *   2. PKG header, content id / title checks
 *   3. pass 1: extract files.db, unicv.db, eboot.bin, param.sfo; PFS-decrypt eboot.bin; SELF -> ELF; SHA-256 check
 *      (fails early, before the big extraction, if this is a different game version)
 *   4. pass 2: extract everything else; PFS-decrypt every encrypted file in place; drop files that are not part of the
 *      game image (sce_pfs, sce_sys/package, ...)
 *   5. commit: staging dir -> <files>/ux0/app/PCSA00011, eboot.bin.elf, marker file.
 */
#include "gr_import.h"
#include "gr_crypto.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <dirent.h>

#ifdef _WIN32
#include <direct.h>
#define GR_MKDIR(p) _mkdir(p)
static int gr_fseek(FILE *f, int64_t off, int whence) { return _fseeki64(f, off, whence); }
#else
#include <unistd.h>
#define GR_MKDIR(p) mkdir((p), 0770)
static int gr_fseek(FILE *f, int64_t off, int whence) { return fseeko(f, (off_t)off, whence); }
#endif

#define EXPECTED_ELF_SHA256_HEX "e73b0aaa69ac389c2c51811e2d447812b38bc36d3e406f388f6fcb636aada325"
#define EXPECTED_VERSION_TEXT "01.01"
#define CHUNK (1u << 20)
#define PFS_SECTOR 0x8000u
#define PAGE 0x400u

const char *gr_import_expected_sha256_hex(void) { return EXPECTED_ELF_SHA256_HEX; }

/* ------------------------------------------------------------------ small helpers */
typedef struct { char **v; size_t n, cap; } StrVec;
static void sv_add(StrVec *s, const char *x) {
    if (s->n == s->cap) { s->cap = s->cap ? s->cap * 2 : 64; s->v = (char **)realloc(s->v, s->cap * sizeof(char *)); }
    s->v[s->n++] = strdup(x);
}
static void sv_free(StrVec *s) { for (size_t i = 0; i < s->n; i++) free(s->v[i]); free(s->v); s->v = NULL; s->n = s->cap = 0; }

static int ieq(const char *a, const char *b) {
    for (; *a && *b; a++, b++) if (toupper((unsigned char)*a) != toupper((unsigned char)*b)) return 0;
    return *a == *b;
}
static uint32_t be32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static uint64_t be64(const uint8_t *p) { return ((uint64_t)be32(p) << 32) | be32(p + 4); }
static uint32_t le32(const uint8_t *p) { return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint64_t le64(const uint8_t *p) { return le32(p) | ((uint64_t)le32(p + 4) << 32); }
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static void put_le32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

static int is_dir_path(const char *p) { struct stat st; return stat(p, &st) == 0 && S_ISDIR(st.st_mode); }
static int is_file_path(const char *p) { struct stat st; return stat(p, &st) == 0 && S_ISREG(st.st_mode); }

static int mkdir_p(const char *path) {
    char tmp[1536];
    size_t n = strlen(path);
    if (n >= sizeof tmp) return -1;
    memcpy(tmp, path, n + 1);
    for (size_t i = 1; i < n; i++) {
        if (tmp[i] == '/' || tmp[i] == '\\') {
            char c = tmp[i]; tmp[i] = 0;
            if (!is_dir_path(tmp) && GR_MKDIR(tmp) != 0 && errno != EEXIST) { tmp[i] = c; return -1; }
            tmp[i] = c;
        }
    }
    if (!is_dir_path(tmp) && GR_MKDIR(tmp) != 0 && errno != EEXIST) return -1;
    return 0;
}

static void remove_tree(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (d) {
            struct dirent *e;
            while ((e = readdir(d))) {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                char sub[1536];
                snprintf(sub, sizeof sub, "%s/%s", path, e->d_name);
                remove_tree(sub);
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        remove(path);
    }
}

static int path_exists(const char *p) { struct stat st; return stat(p, &st) == 0; }

/* ------------------------------------------------------------------ context */
typedef struct {
    const GrImportParams *p;
    char *msg; size_t msg_cap;
    uint8_t klic[16];
    char lic_cid[0x31];
    /* pkg */
    uint8_t pkg_hdr[0x100];
    uint32_t file_count;
    uint64_t data_offset, items_offset;
    uint8_t pkg_iv[16];
    GrAes pkg_aes;
    char content_id[0x31];
    char sfo_title[32], sfo_ver[16], sfo_appver[16];
    uint64_t extract_total, extract_done;
    /* paths */
    char stage_root[1024];   /* <dest>/import_tmp */
    char stage[1024];        /* <dest>/import_tmp/PCSA00011 */
    char elf_tmp[1100];
    StrVec files;            /* relative paths that were extracted */
    /* pfs */
    uint8_t *filesdb; size_t filesdb_len;
    uint32_t files_salt;
    struct PfsEnt { char *path; char name[69]; uint32_t size; uint16_t type; uint32_t idx, parent; int is_dir; } *ents; size_t nents;
    struct PfsTab { uint32_t salt, nsect, version; uint8_t dbseed[20], sig0[20]; int used; } *tabs; size_t ntabs;
    GrAes drv_aes;           /* AES(contract-decrypted klicensee) */
    uint64_t dec_total, dec_done;
    int cancelled;
} Ctx;

static int fail(Ctx *c, int code, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(c->msg, c->msg_cap, fmt, ap);
    va_end(ap);
    return code;
}

static int report(Ctx *c, int phase, uint64_t done, uint64_t total, const char *item) {
    if (c->p->progress && c->p->progress(c->p->ud, phase, done, total, item)) c->cancelled = 1;
    return c->cancelled;
}

/* ------------------------------------------------------------------ license */
static int b64val(int ch) {
    if (ch >= 'A' && ch <= 'Z') return ch - 'A';
    if (ch >= 'a' && ch <= 'z') return ch - 'a' + 26;
    if (ch >= '0' && ch <= '9') return ch - '0' + 52;
    if (ch == '+' || ch == '-') return 62;
    if (ch == '/' || ch == '_') return 63;
    return -1;
}

/* rif (0x200 bytes) -> klicensee + content id */
static int license_from_rif(Ctx *c, const uint8_t *rif, size_t n) {
    if (n < 0x100) return fail(c, GR_ERR_LICENSE, "The license is too short (%u bytes). Pick the work.bin / .rif file or paste the zRIF text.", (unsigned)n);
    memcpy(c->lic_cid, rif + 0x10, 0x30); c->lic_cid[0x30] = 0;
    memcpy(c->klic, rif + 0x50, 16);
    int allzero = 1;
    for (int i = 0; i < 16; i++) if (c->klic[i]) allzero = 0;
    if (allzero) return fail(c, GR_ERR_LICENSE, "The license contains no key (all zero). It cannot decrypt the game.");
    for (int i = 0; c->lic_cid[i]; i++) if ((unsigned char)c->lic_cid[i] < 0x20 || (unsigned char)c->lic_cid[i] > 0x7E) return fail(c, GR_ERR_LICENSE, "That does not look like a PS Vita license (bad content id).");
    return 0;
}

static int license_load(Ctx *c) {
    const GrImportParams *p = c->p;
    if (p->rif && p->rif_len) return license_from_rif(c, p->rif, p->rif_len);
    if (!p->zrif || !*p->zrif) return fail(c, GR_ERR_LICENSE, "No license given: paste the zRIF text or pick the work.bin / .rif file.");
    uint8_t raw[4096]; size_t rn = 0;
    uint32_t acc = 0; int bits = 0;
    for (const char *s = p->zrif; *s; s++) {
        if (*s == '=') break;
        int v = b64val((unsigned char)*s);
        if (v < 0) continue;   /* whitespace / line breaks */
        acc = (acc << 6) | (uint32_t)v; bits += 6;
        if (bits >= 8) { bits -= 8; if (rn < sizeof raw) raw[rn++] = (uint8_t)(acc >> bits); }
    }
    if (rn < 16) return fail(c, GR_ERR_LICENSE, "The zRIF text is too short.");
    uint8_t rif[2048];
    long n = gr_zlib_inflate(raw, rn, rif, sizeof rif, p->keys->zrif_dict, p->keys->zrif_dict_len);
    if (n < 0x100) return fail(c, GR_ERR_LICENSE, "The zRIF text could not be decoded. Copy it again completely (it is a long base64 string).");
    return license_from_rif(c, rif, (size_t)n);
}

/* ------------------------------------------------------------------ SFO */
static int sfo_get(const uint8_t *d, size_t n, const char *key, char *out, size_t cap) {
    if (n < 20 || memcmp(d, "\0PSF", 4)) return -1;
    uint32_t kt = le32(d + 8), dt = le32(d + 12), cnt = le32(d + 16);
    for (uint32_t i = 0; i < cnt && 20 + 16 * (i + 1) <= n; i++) {
        const uint8_t *e = d + 20 + 16 * i;
        uint32_t ko = le16(e), len = le32(e + 4), doff = le32(e + 12);
        uint64_t key_off = (uint64_t)kt + ko, value_off = (uint64_t)dt + doff;
        if (key_off >= n || value_off > n || len > n - value_off) continue;
        if (strncmp((const char *)d + key_off, key, n - key_off) == 0) {
            size_t k = len < cap - 1 ? len : cap - 1;
            memcpy(out, d + value_off, k); out[k] = 0;
            return 0;
        }
    }
    return -1;
}

/* ------------------------------------------------------------------ PKG container */
static void ctr_at(const Ctx *c, uint64_t off, uint8_t *buf, size_t n) {
    uint8_t ctr[16]; uint64_t blk = off / 16; unsigned skip = (unsigned)(off % 16);
    unsigned carry = 0;
    memcpy(ctr, c->pkg_iv, 16);
    for (int i = 15; i >= 0; i--) {
        unsigned v = ctr[i] + (unsigned)(blk & 0xFF) + carry;
        ctr[i] = (uint8_t)v; carry = v >> 8; blk >>= 8;
    }
    size_t i = 0;
    if (skip && n) {
        uint8_t ks[16];
        gr_aes_encrypt_block(&c->pkg_aes, ctr, ks);
        size_t k = 16 - skip < n ? 16 - skip : n;
        for (size_t j = 0; j < k; j++) buf[j] ^= ks[skip + j];
        for (int q = 15; q >= 0; q--) if (++ctr[q]) break;
        i = k;
    }
    if (i < n) gr_aes_ctr_xor(&c->pkg_aes, ctr, buf + i, buf + i, n - i);
}

static int in_range(uint64_t off, uint64_t len, uint64_t size) {
    return off <= size && len <= size - off;
}

static int src_read(Ctx *c, uint64_t off, void *buf, size_t n) {
    if (!in_range(off, n, c->p->src.size)) return -1;
    return c->p->src.read(c->p->src.ctx, off, buf, n);
}

static int pkg_open(Ctx *c) {
    if (c->p->src.size < 0x200 || src_read(c, 0, c->pkg_hdr, 0x100)) return fail(c, GR_ERR_PKG, "Could not read the selected file.");
    const uint8_t *h = c->pkg_hdr;
    if (be32(h) != 0x7F504B47 || be32(h + 0xC0) != 0x7F657874)
        return fail(c, GR_ERR_PKG, "This is not a PS Vita .pkg file.");
    uint64_t total = be64(h + 0x18);
    if (c->p->src.size < total) return fail(c, GR_ERR_PKG, "The .pkg file is incomplete (%llu of %llu bytes). Copy/download it again.", (unsigned long long)c->p->src.size, (unsigned long long)total);
    c->file_count = be32(h + 0x14);
    c->data_offset = be64(h + 0x20);
    memcpy(c->content_id, h + 0x30, 0x30); c->content_id[0x30] = 0;
    memcpy(c->pkg_iv, h + 0x70, 16);
    if (c->file_count == 0 || c->file_count > 200000 ||
        !in_range(c->data_offset, (uint64_t)c->file_count * 32, c->p->src.size))
        return fail(c, GR_ERR_PKG, "The .pkg header is damaged.");
    uint32_t key_type = be32(h + 0xE4) & 7;
    if (key_type < 2 || key_type > 4) return fail(c, GR_ERR_PKG, "Unsupported .pkg encryption (key type %u). Only PS Vita packages are supported.", key_type);
    GrAes ka; uint8_t main_key[16];
    gr_aes_init(&ka, c->p->keys->pkg[key_type - 2], 16);
    gr_aes_encrypt_block(&ka, c->pkg_iv, main_key);
    gr_aes_init(&c->pkg_aes, main_key, 16);

    /* metadata blocks: content type, items offset, embedded param.sfo */
    uint32_t info_off = be32(h + 8), info_cnt = be32(h + 0xC);
    uint32_t content_type = 0, sfo_off = 0, sfo_size = 0; uint64_t items_off = 0; int have_items = 0;
    for (uint32_t i = 0; i < info_cnt && i < 64; i++) {
        uint8_t blk[16];
        if (src_read(c, info_off, blk, 16)) return fail(c, GR_ERR_PKG, "The .pkg header is damaged (metadata).");
        uint32_t type = be32(blk), size = be32(blk + 4);
        if (type == 2) content_type = be32(blk + 8);
        else if (type == 13) { items_off = be32(blk + 8); have_items = 1; }
        else if (type == 14) { sfo_off = be32(blk + 8); sfo_size = be32(blk + 12); }
        info_off += 8 + size;
    }
    if (!have_items) return fail(c, GR_ERR_PKG, "The .pkg has no file table.");
    if (!in_range(items_off, (uint64_t)c->file_count * 32, c->p->src.size - c->data_offset))
        return fail(c, GR_ERR_PKG, "The .pkg file table is out of range.");
    c->items_offset = items_off;
    if (content_type != 0x15) return fail(c, GR_ERR_PKG, "This .pkg is not a PS Vita game (content type 0x%X). Pick the game package, not DLC/theme/update.", content_type);
    if (sfo_size && sfo_size < 65536) {
        uint8_t *sfo = (uint8_t *)malloc(sfo_size);
        if (sfo && !src_read(c, sfo_off, sfo, sfo_size)) {
            sfo_get(sfo, sfo_size, "TITLE_ID", c->sfo_title, sizeof c->sfo_title);
            sfo_get(sfo, sfo_size, "VERSION", c->sfo_ver, sizeof c->sfo_ver);
            sfo_get(sfo, sfo_size, "APP_VER", c->sfo_appver, sizeof c->sfo_appver);
        }
        free(sfo);
    }
    if (c->sfo_title[0] && strcmp(c->sfo_title, GR_TITLE_ID))
        return fail(c, GR_ERR_WRONG_GAME, "This package is %s, not Gravity Rush (%s). This build supports %s only.", c->sfo_title, GR_TITLE_ID, GR_TITLE_ID);
    if (!strstr(c->content_id, GR_TITLE_ID))
        return fail(c, GR_ERR_WRONG_GAME, "This package (%s) is not Gravity Rush (%s). This build supports %s only.", c->content_id, GR_TITLE_ID, GR_TITLE_ID);
    if (strcmp(c->content_id, c->lic_cid))
        return fail(c, GR_ERR_LICENSE, "The license does not belong to this package (license %s, package %s).", c->lic_cid, c->content_id);
    return 0;
}

static int safe_rel(const char *n) {
    if (!*n || n[0] == '/' || n[0] == '\\' || strchr(n, ':') || strchr(n, '\\')) return 0;
    for (const char *s = n; *s;) {
        const char *e = strchr(s, '/'); size_t l = e ? (size_t)(e - s) : strlen(s);
        if (l == 2 && s[0] == '.' && s[1] == '.') return 0;
        s += l; if (*s == '/') s++;
    }
    return 1;
}

static int want_pass1(const char *n) {
    return ieq(n, "sce_pfs/files.db") || ieq(n, "sce_pfs/unicv.db") || ieq(n, "eboot.bin") || ieq(n, "sce_sys/param.sfo");
}

/* pass 1: only the files needed to verify the game version; pass 2: everything not extracted yet */
static int pkg_extract(Ctx *c, int pass) {
    size_t tab_len = (size_t)c->file_count * 32;
    uint8_t *tab = (uint8_t *)malloc(tab_len);
    uint8_t *buf = (uint8_t *)malloc(CHUNK);
    if (!tab || !buf) { free(tab); free(buf); return fail(c, GR_ERR_IO, "Out of memory."); }
    int rc = 0;
    if (src_read(c, c->data_offset + c->items_offset, tab, tab_len)) { rc = fail(c, GR_ERR_PKG, "Could not read the file table."); goto done; }
    ctr_at(c, c->items_offset, tab, tab_len);
    if (pass == 2 || c->extract_total == 0) {
        c->extract_total = 0;
        for (uint32_t i = 0; i < c->file_count; i++) {
            uint32_t t = be32(tab + i * 32 + 24) & 0xFF;
            if (t != 4 && t != 18) c->extract_total += be64(tab + i * 32 + 16);
        }
    }
    for (uint32_t i = 0; i < c->file_count && !rc; i++) {
        const uint8_t *e = tab + i * 32;
        uint32_t noff = be32(e), nsz = be32(e + 4), type = be32(e + 24) & 0xFF;
        uint64_t doff = be64(e + 8), dsz = be64(e + 16);
        uint64_t data_size = c->p->src.size - c->data_offset;
        if (nsz == 0 || nsz > 1024 || !in_range(noff, nsz, data_size) ||
            (type != 4 && type != 18 && !in_range(doff, dsz, data_size))) {
            rc = fail(c, GR_ERR_PKG, "The .pkg file table is damaged (item %u).", i); break;
        }
        char name[1100];
        uint8_t nb[1025];
        if (src_read(c, c->data_offset + noff, nb, nsz)) { rc = fail(c, GR_ERR_PKG, "Read error in the .pkg."); break; }
        ctr_at(c, noff, nb, nsz);
        nb[nsz] = 0;
        const char *nm = (const char *)nb;
        while (nm[0] == '.' && nm[1] == '/') nm += 2;
        if (!safe_rel(nm)) { rc = fail(c, GR_ERR_PKG, "Refusing an unsafe path inside the .pkg."); break; }
        snprintf(name, sizeof name, "%s/%s", c->stage, nm);
        if (type == 4 || type == 18) {
            if (pass == 2 && mkdir_p(name)) { rc = fail(c, GR_ERR_IO, "Cannot create a folder (is the storage full?)."); }
            continue;
        }
        int p1 = want_pass1(nm);
        if ((pass == 1) != (p1 != 0)) continue;
        if (report(c, GR_PH_EXTRACT, c->extract_done, c->extract_total, nm)) { rc = fail(c, GR_ERR_CANCELLED, "Cancelled."); break; }
        char par[1100]; snprintf(par, sizeof par, "%s", name);
        char *sl = strrchr(par, '/'); if (sl) { *sl = 0; if (mkdir_p(par)) { rc = fail(c, GR_ERR_IO, "Cannot create a folder (is the storage full?)."); break; } }
        FILE *f = fopen(name, "wb");
        if (!f) { rc = fail(c, GR_ERR_IO, "Cannot create %s (is the storage full?).", nm); break; }
        uint64_t left = dsz, off = doff;
        while (left && !rc) {
            size_t n = left < CHUNK ? (size_t)left : CHUNK;
            if (src_read(c, c->data_offset + off, buf, n)) { rc = fail(c, GR_ERR_PKG, "Read error in the .pkg (is the file on removable storage that went away?)."); break; }
            ctr_at(c, off, buf, n);
            if (fwrite(buf, 1, n, f) != n) { rc = fail(c, GR_ERR_IO, "Write error (is the storage full?)."); break; }
            off += n; left -= n; c->extract_done += n;
            if (report(c, GR_PH_EXTRACT, c->extract_done, c->extract_total, nm)) { rc = fail(c, GR_ERR_CANCELLED, "Cancelled."); break; }
        }
        if (fclose(f) && !rc) rc = fail(c, GR_ERR_IO, "Write error (is the storage full?).");
        if (!rc) sv_add(&c->files, nm);
    }
done:
    free(tab); free(buf);
    return rc;
}

/* ------------------------------------------------------------------ PFS (sce_pfs gamedata image) */
static int read_whole(const char *path, uint8_t **out, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    gr_fseek(f, 0, SEEK_END);
    long n = ftell(f);
    gr_fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return -1; }
    uint8_t *b = (uint8_t *)malloc((size_t)n + 1);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); fclose(f); return -1; }
    fclose(f);
    *out = b; *len = (size_t)n;
    return 0;
}

static int is_dir_type(uint16_t t) { return t == 0x8000 || t == 0x8006 || t == 0x9004; }

static int pfs_parse_filesdb(Ctx *c) {
    char path[1200];
    snprintf(path, sizeof path, "%s/sce_pfs/files.db", c->stage);
    if (read_whole(path, &c->filesdb, &c->filesdb_len)) return fail(c, GR_ERR_PFS, "The package has no sce_pfs/files.db (unsupported package layout).");
    const uint8_t *d = c->filesdb;
    if (c->filesdb_len < PAGE * 2 || memcmp(d, "SCENGPFS", 8)) return fail(c, GR_ERR_PFS, "files.db is not valid.");
    uint32_t version = le32(d + 8); uint16_t image_spec = le16(d + 12), key_id = le16(d + 14);
    uint32_t page_size = le32(d + 16);
    c->files_salt = le32(d + 0x1C);
    if (version < 3 || version > 5 || page_size != PAGE || key_id != 0 || (image_spec != 1 && image_spec != 4))
        return fail(c, GR_ERR_PFS, "Unsupported PFS image (version %u, spec %u, key %u).", version, image_spec, key_id);
    size_t pages = c->filesdb_len / PAGE;
    size_t cap = 0;
    for (size_t pg = 1; pg < pages; pg++) {
        const uint8_t *b = d + pg * PAGE;
        uint32_t nfiles = le32(b + 8);
        if (nfiles > 9) continue;
        for (uint32_t j = 0; j < nfiles; j++) {
            const uint8_t *fh = b + 16 + j * 72;
            const uint8_t *inf = b + 16 + 9 * 72 + j * 16;
            if (c->nents == cap) {
                cap = cap ? cap * 2 : 256;
                struct PfsEnt *ents = realloc(c->ents, cap * sizeof *ents);
                if (!ents) return fail(c, GR_ERR_IO, "Out of memory reading files.db.");
                c->ents = ents;
            }
            struct PfsEnt *e = &c->ents[c->nents++];
            memset(e, 0, sizeof *e);
            e->parent = le32(fh);
            memcpy(e->name, fh + 4, 68); e->name[68] = 0;
            e->idx = le32(inf); e->type = le16(inf + 4); e->size = le32(inf + 8);
            e->is_dir = is_dir_type(e->type);
        }
    }
    /* resolve full paths through the directory chain */
    for (size_t i = 0; i < c->nents; i++) {
        struct PfsEnt *e = &c->ents[i];
        char comps[32][70]; int nc = 0;
        snprintf(comps[nc++], 70, "%s", e->name);
        uint32_t par = e->parent;
        while (par != 0 && nc < 31) {
            size_t k;
            for (k = 0; k < c->nents; k++) if (c->ents[k].is_dir && c->ents[k].idx == par) break;
            if (k == c->nents) return fail(c, GR_ERR_PFS, "files.db: missing parent directory %u.", par);
            snprintf(comps[nc++], 70, "%s", c->ents[k].name);
            par = c->ents[k].parent;
        }
        char full[1200]; full[0] = 0;
        size_t used = 0;
        for (int k = nc - 1; k >= 0; k--) {
            int wrote = snprintf(full + used, sizeof full - used, "%s%s", comps[k], k ? "/" : "");
            if (wrote < 0 || (size_t)wrote >= sizeof full - used)
                return fail(c, GR_ERR_PFS, "files.db: path is too long.");
            used += (size_t)wrote;
        }
        if (par || (*full && !safe_rel(full))) return fail(c, GR_ERR_PFS, "files.db: invalid path.");
        e->path = strdup(full);
        if (!e->path) return fail(c, GR_ERR_IO, "Out of memory reading files.db.");
    }
    return 0;
}

static int pfs_parse_unicv(Ctx *c) {
    char path[1200];
    snprintf(path, sizeof path, "%s/sce_pfs/unicv.db", c->stage);
    FILE *f = fopen(path, "rb");
    if (!f) return fail(c, GR_ERR_PFS, "The package has no sce_pfs/unicv.db (unsupported package layout).");
    uint8_t hdr[PAGE];
    if (fread(hdr, 1, PAGE, f) != PAGE || memcmp(hdr, "SCEIRODB", 8)) { fclose(f); return fail(c, GR_ERR_PFS, "unicv.db is not valid."); }
    uint32_t block = le32(hdr + 12); uint64_t dsz = le64(hdr + 0x18);
    if (block != PAGE || dsz % PAGE) { fclose(f); return fail(c, GR_ERR_PFS, "unicv.db has an unexpected layout."); }
    uint64_t npages = dsz / PAGE; size_t cap = 0;
    uint8_t pg[PAGE], sig[PAGE];
    for (uint64_t i = 0; i < npages;) {
        gr_fseek(f, (int64_t)((1 + i) * PAGE), SEEK_SET);
        if (fread(pg, 1, PAGE, f) != PAGE) { fclose(f); return fail(c, GR_ERR_PFS, "unicv.db is truncated."); }
        int zero = 1; for (unsigned k = 0; k < PAGE; k++) if (pg[k]) { zero = 0; break; }
        if (zero) { i++; continue; }
        if (memcmp(pg, "SCEIFTBL", 8)) { fclose(f); return fail(c, GR_ERR_PFS, "unicv.db: unexpected table header."); }
        if (c->ntabs == cap) {
            cap = cap ? cap * 2 : 256;
            struct PfsTab *tabs = realloc(c->tabs, cap * sizeof *tabs);
            if (!tabs) { fclose(f); return fail(c, GR_ERR_IO, "Out of memory reading unicv.db."); }
            c->tabs = tabs;
        }
        struct PfsTab *t = &c->tabs[c->ntabs++];
        memset(t, 0, sizeof *t);
        uint32_t maxn = le32(pg + 0x10), nsect = le32(pg + 0x14), ssize = le32(pg + 0x18);
        if (maxn == 0 || (nsect && ssize != PFS_SECTOR)) { fclose(f); return fail(c, GR_ERR_PFS, "unicv.db: unexpected sector size."); }
        t->version = le32(pg + 8); t->nsect = nsect;
        memcpy(t->dbseed, pg + 0x34, 20);
        uint64_t hdr_page = 1 + i;          /* absolute page of the table header */
        t->salt = (uint32_t)hdr_page;   /* the salt is the absolute page number of the table header */
        uint64_t nblocks = ((uint64_t)nsect + maxn - 1) / maxn;
        if (nblocks) {
            gr_fseek(f, (int64_t)((hdr_page + 1) * PAGE), SEEK_SET);
            if (fread(sig, 1, PAGE, f) != PAGE) { fclose(f); return fail(c, GR_ERR_PFS, "unicv.db is truncated."); }
            memcpy(t->sig0, sig + 16, 20);
        }
        i += 1 + nblocks;
    }
    fclose(f);
    return 0;
}

static void pfs_secret(const Ctx *c, uint32_t icv_salt, uint8_t out[20]) {
    uint8_t salts[8], combo[20];
    size_t sl;
    if (c->files_salt == 0) { put_le32(salts, icv_salt); sl = 4; }
    else { put_le32(salts, c->files_salt); put_le32(salts + 4, icv_salt); sl = 8; }
    gr_hmac_sha1(c->p->keys->pfs_hmac1, 20, salts, sl, combo);
    uint8_t iv[16], ks[16];
    memcpy(iv, c->p->keys->pfs_iv, 16);
    gr_aes_cbc_encrypt(&c->drv_aes, iv, combo, out, 16);   /* iv now holds the last cipher block */
    gr_aes_encrypt_block(&c->drv_aes, iv, ks);
    for (int i = 0; i < 4; i++) out[16 + i] = combo[16 + i] ^ ks[i];
}

static struct PfsEnt *pfs_find(Ctx *c, const char *rel) {
    for (size_t i = 0; i < c->nents; i++) if (!c->ents[i].is_dir && ieq(c->ents[i].path, rel)) return &c->ents[i];
    return NULL;
}
static const char *real_name(Ctx *c, const char *rel) {
    for (size_t i = 0; i < c->files.n; i++) if (ieq(c->files.v[i], rel)) return c->files.v[i];
    return NULL;
}

/* find the unicv table that belongs to a file by hashing its first sector, then decrypt the file in place */
static int pfs_decrypt_file(Ctx *c, const char *rel) {
    char path[1300];
    snprintf(path, sizeof path, "%s/%s", c->stage, rel);
    struct stat st;
    if (stat(path, &st) != 0) return fail(c, GR_ERR_PFS, "Missing extracted file %s.", rel);
    uint64_t size = (uint64_t)st.st_size;
    if (size == 0) return 0;
    uint32_t nsect = (uint32_t)((size + PFS_SECTOR - 1) / PFS_SECTOR);
    FILE *f = fopen(path, "r+b");
    if (!f) return fail(c, GR_ERR_IO, "Cannot open %s.", rel);
    uint8_t *buf = (uint8_t *)malloc(CHUNK);
    if (!buf) { fclose(f); return fail(c, GR_ERR_IO, "Out of memory."); }
    int rc = 0;
    size_t first = size < PFS_SECTOR ? (size_t)size : PFS_SECTOR;
    if (fread(buf, 1, first, f) != first) { rc = fail(c, GR_ERR_IO, "Read error on %s.", rel); goto out; }
    struct PfsTab *tab = NULL;
    for (size_t i = 0; i < c->ntabs && !tab; i++) {
        struct PfsTab *t = &c->tabs[i];
        if (t->used || t->nsect != nsect) continue;
        uint8_t secret[20], key[20], zero[4] = {0, 0, 0, 0}, sig[20];
        pfs_secret(c, t->salt, secret);
        gr_hmac_sha1(secret, 20, zero, 4, key);
        gr_hmac_sha1(key, 20, buf, first, sig);
        if (!memcmp(sig, t->sig0, 20)) tab = t;
    }
    if (!tab && getenv("GR_IMPORT_DEBUG")) {
        fprintf(stderr, "dbg: file %s size %llu nsect %u files_salt %u ntabs %zu\n", rel, (unsigned long long)size, nsect, c->files_salt, c->ntabs);
        for (size_t i = 0; i < c->ntabs; i++) if (c->tabs[i].nsect > 20) fprintf(stderr, "  tab salt %u nsect %u ver %u\n", c->tabs[i].salt, c->tabs[i].nsect, c->tabs[i].version);
    }
    if (!tab) { rc = fail(c, GR_ERR_PFS, "No signature table matches %s: wrong license key or damaged package.", rel); goto out; }
    tab->used = 1;
    {
        uint8_t mask[16], h20[20];
        if (tab->version > 1) {
            gr_hmac_sha1(c->p->keys->pfs_hmac0, 20, tab->dbseed, 20, h20);
        } else {
            uint8_t salts[8]; size_t sl;
            if (c->files_salt == 0) { put_le32(salts, tab->salt); sl = 4; }
            else { put_le32(salts, c->files_salt); put_le32(salts + 4, tab->salt); sl = 8; }
            gr_hmac_sha1(c->p->keys->pfs_hmac0, 20, salts, sl, h20);
        }
        memcpy(mask, h20, 16);
        gr_fseek(f, 0, SEEK_SET);
        uint64_t pos = 0;
        while (pos < size && !rc) {
            size_t n = size - pos < CHUNK ? (size_t)(size - pos) : CHUNK;
            if (fread(buf, 1, n, f) != n) { rc = fail(c, GR_ERR_IO, "Read error on %s.", rel); break; }
            for (size_t so = 0; so < n; so += PFS_SECTOR) {
                size_t sl2 = n - so < PFS_SECTOR ? n - so : PFS_SECTOR;
                uint8_t iv[16] = {0};
                uint64_t tw = pos + so;
                for (int k = 0; k < 8; k++) iv[k] = (uint8_t)(tw >> (8 * k));
                for (int k = 0; k < 16; k++) iv[k] ^= mask[k];
                size_t blocks = sl2 & ~(size_t)15, tail = sl2 & 15;
                uint8_t last[16];
                if (blocks) memcpy(last, buf + so + blocks - 16, 16);   /* chaining value for the tail (ciphertext) */
                if (blocks) gr_aes_cbc_decrypt(&c->drv_aes, iv, buf + so, buf + so, blocks);
                if (tail) {
                    uint8_t ks[16];
                    gr_aes_encrypt_block(&c->drv_aes, blocks ? last : iv, ks);
                    for (size_t k = 0; k < tail; k++) buf[so + blocks + k] ^= ks[k];
                }
            }
            gr_fseek(f, (int64_t)pos, SEEK_SET);
            if (fwrite(buf, 1, n, f) != n) { rc = fail(c, GR_ERR_IO, "Write error (is the storage full?)."); break; }
            fflush(f);
            gr_fseek(f, (int64_t)(pos + n), SEEK_SET);
            pos += n; c->dec_done += n;
            if (report(c, GR_PH_DECRYPT, c->dec_done, c->dec_total, rel)) { rc = fail(c, GR_ERR_CANCELLED, "Cancelled."); break; }
        }
    }
out:
    free(buf);
    if (fclose(f) && !rc) rc = fail(c, GR_ERR_IO, "Write error.");
    return rc;
}

static int pfs_type_encrypted(uint16_t t) { return t == 0x0001 || t == 0x0006 || t == 0x0007 || t == 0x0000; }

/* ------------------------------------------------------------------ SELF -> ELF */
static int self_to_elf(Ctx *c, const uint8_t *s, size_t n, uint8_t **elf_out, size_t *elf_len) {
    if (n < 0x200 || le32(s) != 0x00454353 || le32(s + 4) != 3) return fail(c, GR_ERR_SELF, "eboot.bin is not a SELF file.");
    uint32_t keyrev = s[9]; uint16_t sce_type = le16(s + 10);
    uint32_t meta_off = le32(s + 12);
    uint64_t hdr_len = le64(s + 16);
    if (sce_type != 1 || hdr_len > n || !in_range(meta_off, 48 + 64, hdr_len)) return fail(c, GR_ERR_SELF, "Unsupported eboot.bin header.");
    uint64_t appinfo_off = le64(s + 0x38), elf_off = le64(s + 0x40), phdr_off = le64(s + 0x48), seg_off = le64(s + 0x58);
    if (!in_range(appinfo_off, 32, n) || !in_range(elf_off, 0x34, n)) return fail(c, GR_ERR_SELF, "eboot.bin: bad header offsets.");
    uint64_t sysver = le64(s + appinfo_off + 16);
    uint32_t self_type = le32(s + appinfo_off + 12);
    if (self_type != 8) return fail(c, GR_ERR_SELF, "eboot.bin is not an application SELF (type %u).", self_type);
    const uint8_t *eh = s + elf_off;
    uint32_t phnum = le16(eh + 44);
    if (phnum == 0 || phnum > 16 || !in_range(phdr_off, phnum * 32, n) ||
        !in_range(seg_off, phnum * 32, n)) return fail(c, GR_ERR_SELF, "eboot.bin: bad program headers.");

    int encrypted = 0;
    for (uint32_t i = 0; i < phnum; i++) if (le32(s + seg_off + i * 32 + 24) == 1) encrypted = 1;   /* plaintext == NO */

    /* section table (decrypts the per-segment keys) */
    const uint8_t *sec_keys[16]; const uint8_t *sec_ivs[16]; int sec_seen[16] = {0};
    uint8_t *dec1 = NULL;
    if (encrypted) {
        const GrImportKeys *keys = c->p->keys;
        GrImportSelfKey mk = keys->self_meta(keys->ctx, keyrev, sysver);
        if (!mk.key) return fail(c, GR_ERR_SELF, "eboot.bin uses an unknown key revision (%u).", keyrev);
        const uint8_t *dat = s + meta_off + 48;
        size_t dlen = (size_t)(hdr_len - meta_off - 48);
        GrAes a; uint8_t iv[16] = {0}, predec[16], dec_in[64], dec[64];
        gr_aes_init(&a, keys->self_npdrm[keyrev >= 2 ? 1 : 0], 16);
        gr_aes_cbc_decrypt(&a, iv, c->klic, predec, 16);
        gr_aes_init(&a, predec, 16);
        memset(iv, 0, 16);
        gr_aes_cbc_decrypt(&a, iv, dat, dec_in, 64);
        gr_aes_init(&a, mk.key, 32);
        memcpy(iv, mk.iv, 16);
        gr_aes_cbc_decrypt(&a, iv, dec_in, dec, 64);
        for (int i = 16; i < 32; i++) if (dec[i] || dec[i + 32]) return fail(c, GR_ERR_SELF, "eboot.bin metadata did not decrypt: the license key does not match this game.");
        gr_aes_init(&a, dec, 16);
        memcpy(iv, dec + 32, 16);
        size_t rest = (dlen - 64) & ~(size_t)15;
        if (rest < 32) return fail(c, GR_ERR_SELF, "eboot.bin: missing segment metadata.");
        dec1 = (uint8_t *)malloc(rest);
        if (!dec1) return fail(c, GR_ERR_SELF, "Out of memory.");
        gr_aes_cbc_decrypt(&a, iv, dat + 64, dec1, rest);
        uint32_t nsec = le32(dec1 + 12), nkeys = le32(dec1 + 16);
        if (32 + (size_t)nsec * 48 + (size_t)nkeys * 16 > rest) { free(dec1); return fail(c, GR_ERR_SELF, "eboot.bin: bad metadata."); }
        const uint8_t *vault = dec1 + 32 + (size_t)nsec * 48;
        for (uint32_t i = 0; i < nsec; i++) {
            const uint8_t *m = dec1 + 32 + i * 48;
            uint32_t seg_idx = le32(m + 20), enc = le32(m + 32), ki = le32(m + 36), ii = le32(m + 40);
            if (enc != 3 || seg_idx >= phnum || ki >= nkeys || ii >= nkeys) continue;
            sec_keys[seg_idx] = vault + ki * 16; sec_ivs[seg_idx] = vault + ii * 16; sec_seen[seg_idx] = 1;
        }
    }
    /* assemble the ELF: header + program headers, segments at their file offsets */
    size_t total = 0;
    for (uint32_t i = 0; i < phnum; i++) {
        const uint8_t *ph = s + phdr_off + i * 32;
        uint32_t po = le32(ph + 4), pf = le32(ph + 16);
        if (pf && (size_t)po + pf > total) total = (size_t)po + pf;
    }
    if (!in_range(le32(eh + 28), phnum * 32u, total) || total < 0x34 + phnum * 32u ||
        total > (256u << 20)) { free(dec1); return fail(c, GR_ERR_SELF, "eboot.bin: implausible ELF size."); }
    uint8_t *elf = (uint8_t *)calloc(1, total);
    if (!elf) { free(dec1); return fail(c, GR_ERR_SELF, "Out of memory."); }
    memcpy(elf, eh, 0x34);
    memcpy(elf + le32(eh + 28), s + phdr_off, phnum * 32);   /* e_phoff */
    int rc = 0;
    for (uint32_t i = 0; i < phnum && !rc; i++) {
        const uint8_t *ph = s + phdr_off + i * 32, *si = s + seg_off + i * 32;
        uint32_t po = le32(ph + 4), pf = le32(ph + 16);
        if (!pf) continue;
        uint64_t so = le64(si), ssz = le64(si + 8);
        uint32_t compressed = le32(si + 16), plain = le32(si + 24);
        if (!in_range(so, ssz, n)) { rc = fail(c, GR_ERR_SELF, "eboot.bin: segment %u is out of range.", i); break; }
        uint8_t *tmp = (uint8_t *)malloc(ssz ? (size_t)ssz : 1);
        if (!tmp) { rc = fail(c, GR_ERR_SELF, "Out of memory."); break; }
        memcpy(tmp, s + so, (size_t)ssz);
        if (plain == 1) {
            if (!sec_seen[i]) { free(tmp); rc = fail(c, GR_ERR_SELF, "eboot.bin: no key for segment %u.", i); break; }
            GrAes a; uint8_t ctr[16];
            gr_aes_init(&a, sec_keys[i], 16);
            memcpy(ctr, sec_ivs[i], 16);
            gr_aes_ctr_xor(&a, ctr, tmp, tmp, (size_t)ssz);
        }
        if (compressed == 2) {
            long out = gr_zlib_inflate(tmp, (size_t)ssz, elf + po, total - po, NULL, 0);
            if (out < 0) rc = fail(c, GR_ERR_SELF, "eboot.bin: segment %u failed to decompress (wrong license key?).", i);
        } else {
            if (ssz > total - po) rc = fail(c, GR_ERR_SELF, "eboot.bin: segment %u too large.", i);
            else memcpy(elf + po, tmp, (size_t)ssz);
        }
        free(tmp);
    }
    free(dec1);
    if (rc) { free(elf); return rc; }
    *elf_out = elf; *elf_len = total;
    return 0;
}

/* ------------------------------------------------------------------ orchestration */
static void hex(const uint8_t *b, size_t n, char *out) { for (size_t i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", b[i]); }

static void prune_extra(Ctx *c, const char *dir, const char *rel) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char sub[1536], r[1300];
        snprintf(sub, sizeof sub, "%s/%s", dir, e->d_name);
        snprintf(r, sizeof r, "%s%s%s", rel, rel[0] ? "/" : "", e->d_name);
        if (is_dir_path(sub)) {
            prune_extra(c, sub, r);
            rmdir(sub);   /* only succeeds when empty; directories of the image are recreated below */
        } else if (!pfs_find(c, r)) {
            remove(sub);
        }
    }
    closedir(d);
}

int gr_import_run(const GrImportParams *p, char *msg, size_t msg_cap) {
    Ctx *c = (Ctx *)calloc(1, sizeof(Ctx));
    int rc = 0;
    char marker_tmp[1100] = "";
    if (!c) { snprintf(msg, msg_cap, "Out of memory."); return GR_ERR_IO; }
    c->p = p; c->msg = msg; c->msg_cap = msg_cap;
    snprintf(msg, msg_cap, "OK");
    uint8_t *elf = NULL; size_t elf_len = 0;
    uint8_t *self = NULL; size_t self_len = 0;
    if (!p || !p->src.read || !p->dest_root || !*p->dest_root) { rc = fail(c, GR_ERR_PARAM, "Bad parameters."); goto cleanup; }
    if (!p->keys) { rc = fail(c, GR_ERR_NOKEYS, "No Vita decryption keys supplied."); goto cleanup; }
    snprintf(c->stage_root, sizeof c->stage_root, "%s/import_tmp", p->dest_root);
    snprintf(c->stage, sizeof c->stage, "%s/import_tmp/%s", p->dest_root, GR_TITLE_ID);
    snprintf(c->elf_tmp, sizeof c->elf_tmp, "%s/eboot.bin.elf.tmp", p->dest_root);
    snprintf(marker_tmp, sizeof marker_tmp, "%s/%s.tmp", p->dest_root, GR_IMPORT_MARKER);

    if (report(c, GR_PH_PREPARE, 0, 1, "license")) { rc = fail(c, GR_ERR_CANCELLED, "Cancelled."); goto cleanup; }
    if ((rc = license_load(c))) goto cleanup;
    if ((rc = pkg_open(c))) goto cleanup;
    remove_tree(c->stage_root);
    if (mkdir_p(c->stage)) { rc = fail(c, GR_ERR_IO, "Cannot create the import folder inside the app storage."); goto cleanup; }

    /* keys derived from the klicensee for PFS: AES(drv) with drv = AES-dec(contract key, klicensee) */
    {
        GrAes ca; uint8_t drv[16];
        gr_aes_init(&ca, p->keys->pfs_contract, 16);
        gr_aes_decrypt_block(&ca, c->klic, drv);
        gr_aes_init(&c->drv_aes, drv, 16);
    }

    /* pass 1: version check material */
    if ((rc = pkg_extract(c, 1))) goto cleanup;
    if (report(c, GR_PH_DECRYPT, 0, 0, "eboot.bin")) { rc = fail(c, GR_ERR_CANCELLED, "Cancelled."); goto cleanup; }
    if ((rc = pfs_parse_filesdb(c))) goto cleanup;
    if ((rc = pfs_parse_unicv(c))) goto cleanup;
    {
        if ((rc = pfs_decrypt_file(c, "eboot.bin"))) goto cleanup;
        char ep[1200];
        snprintf(ep, sizeof ep, "%s/eboot.bin", c->stage);
        if (read_whole(ep, &self, &self_len)) { rc = fail(c, GR_ERR_IO, "Cannot read eboot.bin."); goto cleanup; }
        if ((rc = self_to_elf(c, self, self_len, &elf, &elf_len))) goto cleanup;
        GrSha256 sh; uint8_t dg[32]; char hx[65];
        gr_sha256_init(&sh); gr_sha256_update(&sh, elf, elf_len); gr_sha256_final(&sh, dg); hex(dg, 32, hx);
        if (strcmp(hx, EXPECTED_ELF_SHA256_HEX)) {
            rc = fail(c, GR_ERR_WRONG_VERSION, "This build supports %s version %s only. The package you picked is a different version or region (version %s).",
                      GR_TITLE_ID, EXPECTED_VERSION_TEXT, c->sfo_ver[0] ? c->sfo_ver : (c->sfo_appver[0] ? c->sfo_appver : "unknown"));
            goto cleanup;
        }
        FILE *f = fopen(c->elf_tmp, "wb");
        if (!f || fwrite(elf, 1, elf_len, f) != elf_len || fclose(f)) { rc = fail(c, GR_ERR_IO, "Cannot write eboot.bin.elf (is the storage full?)."); goto cleanup; }
    }

    /* pass 2: everything else */
    if ((rc = pkg_extract(c, 2))) goto cleanup;
    if (c->cancelled) { rc = fail(c, GR_ERR_CANCELLED, "Cancelled."); goto cleanup; }

    /* decrypt every encrypted image file (eboot.bin and unencrypted system files are already final) */
    c->dec_total = 0; c->dec_done = 0;
    for (size_t i = 0; i < c->nents; i++) {
        struct PfsEnt *e = &c->ents[i];
        if (e->is_dir || !pfs_type_encrypted(e->type) || !e->size || ieq(e->path, "eboot.bin")) continue;
        c->dec_total += e->size;
    }
    for (size_t i = 0; i < c->nents && !rc; i++) {
        struct PfsEnt *e = &c->ents[i];
        if (e->is_dir || !pfs_type_encrypted(e->type) || !e->size || ieq(e->path, "eboot.bin")) continue;
        const char *rn = real_name(c, e->path);
        if (!rn) { rc = fail(c, GR_ERR_PFS, "The package is missing %s.", e->path); break; }
        rc = pfs_decrypt_file(c, rn);
    }
    if (rc) goto cleanup;

    /* drop everything that is not part of the game image (sce_pfs, sce_sys/package, ...) */
    prune_extra(c, c->stage, "");
    for (size_t i = 0; i < c->nents; i++)
        if (c->ents[i].is_dir) {
            char dp[1500]; snprintf(dp, sizeof dp, "%s/%s", c->stage, c->ents[i].path);
            mkdir_p(dp);
        }

    /* commit */
    if (report(c, GR_PH_FINISH, 0, 1, "finishing")) { rc = fail(c, GR_ERR_CANCELLED, "Cancelled."); goto cleanup; }
    {
        char final_app[1100], final_parent[1100], final_elf[1100], marker[1100];
        snprintf(final_parent, sizeof final_parent, "%s/ux0/app", p->dest_root);
        snprintf(final_app, sizeof final_app, "%s/ux0/app/%s", p->dest_root, GR_TITLE_ID);
        snprintf(final_elf, sizeof final_elf, "%s/eboot.bin.elf", p->dest_root);
        snprintf(marker, sizeof marker, "%s/%s", p->dest_root, GR_IMPORT_MARKER);
        remove(marker);
        remove_tree(final_app);
        if (mkdir_p(final_parent)) { rc = fail(c, GR_ERR_IO, "Cannot create ux0/app."); goto cleanup; }
        if (rename(c->stage, final_app)) { rc = fail(c, GR_ERR_IO, "Cannot move the imported data into place."); goto cleanup; }
        remove(final_elf);
        if (rename(c->elf_tmp, final_elf)) { rc = fail(c, GR_ERR_IO, "Cannot move eboot.bin.elf into place."); goto cleanup; }
        FILE *mf = fopen(marker_tmp, "w");
        if (mf) {
            fprintf(mf, "title=%s\nversion=%s\nelf_sha256=%s\n", GR_TITLE_ID, EXPECTED_VERSION_TEXT, EXPECTED_ELF_SHA256_HEX);
            fclose(mf);
            remove(marker);
            rename(marker_tmp, marker);
        }
    }
    report(c, GR_PH_FINISH, 1, 1, "done");

cleanup:
    remove_tree(c->stage_root);
    remove(c->elf_tmp);
    remove(marker_tmp);
    free(elf); free(self);
    free(c->filesdb);
    for (size_t i = 0; i < c->nents; i++) free(c->ents[i].path);
    free(c->ents); free(c->tabs);
    sv_free(&c->files);
    memset(c, 0, sizeof *c);   /* wipes key material */
    free(c);
    return rc;
}

int gr_import_is_complete(const char *root) {
    char a[1200], b[1200], m[1200];
    snprintf(a, sizeof a, "%s/%s", root, GR_IMPORT_MARKER);
    snprintf(b, sizeof b, "%s/eboot.bin.elf", root);
    snprintf(m, sizeof m, "%s/ux0/app/%s/Gravite.psarc", root, GR_TITLE_ID);
    return is_file_path(a) && is_file_path(b) && is_file_path(m);
}

int gr_import_delete_game(const char *root) {
    char p[1200];
    snprintf(p, sizeof p, "%s/%s", root, GR_IMPORT_MARKER); remove(p);
    snprintf(p, sizeof p, "%s/eboot.bin.elf", root); remove(p);
    snprintf(p, sizeof p, "%s/ux0/app/%s", root, GR_TITLE_ID); remove_tree(p);
    snprintf(p, sizeof p, "%s/import_tmp", root); remove_tree(p);
    return path_exists(p) ? -1 : 0;
}
