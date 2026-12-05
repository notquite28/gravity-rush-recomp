/* Importer keys come from a user bundle in bootstrap builds or a local private header in standard builds. */
#ifndef GR_KEYS_H
#define GR_KEYS_H

#include "gr_import.h"

#ifdef GR_IMPORT_USER_KEYS
#include <string.h>

/* GRVKEY1\0, fixed key blocks, then 1–64 little-endian SELF rows.
 * See android/tools/gen_keys_private.py for the writer. */
enum { GR_KEY_FIXED = 8 + 48 + 20 + 20 + 16 + 16 + 1024 + 32,
       GR_KEY_ROW = 1 + 8 + 8 + 32 + 16, GR_KEY_MAX = GR_KEY_FIXED + 64 * GR_KEY_ROW };

typedef struct {
    const uint8_t *rows;
    size_t count;
} GrKeyRows;

static uint64_t key_version(const uint8_t *p) {
    uint64_t n = 0;
    for (unsigned i = 0; i < 8; i++) n |= (uint64_t)p[i] << (8 * i);
    return n;
}

static GrImportSelfKey key_bundle_self(const void *ctx, unsigned revision, uint64_t version) {
    const GrKeyRows *rows = (const GrKeyRows *)ctx;
    for (size_t i = 0; i < rows->count; ++i) {
        const uint8_t *row = rows->rows + i * GR_KEY_ROW;
        if (row[0] == revision && version >= key_version(row + 1) && version <= key_version(row + 9))
            return (GrImportSelfKey){row + 17, row + 49};
    }
    return (GrImportSelfKey){0};
}

static int gr_key_bundle_parse(const uint8_t *buf, size_t len, GrKeyRows *rows, GrImportKeys *keys) {
    if (len < GR_KEY_FIXED + GR_KEY_ROW || len > GR_KEY_MAX ||
        (len - GR_KEY_FIXED) % GR_KEY_ROW || memcmp(buf, "GRVKEY1", 8)) return 0;
    *rows = (GrKeyRows){buf + GR_KEY_FIXED, (len - GR_KEY_FIXED) / GR_KEY_ROW};
    for (size_t i = 0; i < rows->count; ++i) {
        const uint8_t *row = rows->rows + i * GR_KEY_ROW;
        if (key_version(row + 1) > key_version(row + 9)) return 0;
    }
    *keys = (GrImportKeys){
        .pkg = (const uint8_t (*)[16])(buf + 8), .pfs_hmac0 = buf + 56,
        .pfs_hmac1 = buf + 76, .pfs_iv = buf + 96, .pfs_contract = buf + 112,
        .zrif_dict = buf + 128, .zrif_dict_len = 1024,
        .self_npdrm = (const uint8_t (*)[16])(buf + 1152),
        .self_meta = key_bundle_self, .ctx = rows,
    };
    return 1;
}

#else
#if defined(__has_include)
#  if !__has_include("keys_private.h")
#    error "keys_private.h is missing: run `python android/tools/gen_keys_private.py` (see android/app/src/main/cpp/import/keys_example.h). It is intentionally not part of the repository."
#  endif
#endif
#include "keys_private.h"

#if GR_KEYS_ARE_REAL
static GrImportSelfKey private_self_meta(const void *ctx, unsigned revision, uint64_t version) {
    (void)ctx;
    for (size_t i = 0; i < GR_SELF_META_KEY_COUNT; ++i) {
        const GrSelfMetaKey *key = &GR_SELF_META_KEYS[i];
        if ((unsigned)key->keyrev == revision && version >= key->minver && version <= key->maxver)
            return (GrImportSelfKey){ key->key, key->iv };
    }
    return (GrImportSelfKey){ 0 };
}

static const GrImportKeys *gr_private_import_keys(void) {
    static const GrImportKeys keys = {
        .pkg = GR_PKG_KEYS,
        .pfs_hmac0 = GR_PFS_HMAC_KEY0,
        .pfs_hmac1 = GR_PFS_HMAC_KEY1,
        .pfs_iv = GR_PFS_IV0,
        .pfs_contract = GR_PFS_CONTRACT_KEY0,
        .zrif_dict = GR_ZRIF_DICT,
        .zrif_dict_len = sizeof GR_ZRIF_DICT,
        .self_npdrm = GR_SELF_NPDRM_KEYS,
        .self_meta = private_self_meta,
    };
    return &keys;
}
#else
static const GrImportKeys *gr_private_import_keys(void) { return NULL; }
#endif
#endif
#endif
