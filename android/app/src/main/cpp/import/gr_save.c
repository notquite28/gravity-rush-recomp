#define _POSIX_C_SOURCE 200809L
#include "gr_save.h"
#include "gr_crypto.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* Retail savedata uses a SCENGPFS index and separate SCEICVDB trees. Format
 * references: Vita3K/psvpfsparser (FilesDbParser, NodeIcvCalculator, UnicvDbTypes). */
enum {
    PAGE = 0x400, SECTOR = 0x8000, MAC = 20,
    NAMES = 9, RECORDS = 16 + NAMES * 72, PAGE_HASHES = RECORDS + (NAMES + 1) * 16,
    TREE_ITEMS = 23, TREE_MACS = TREE_ITEMS * 2 - 1,
    GAME_SLOTS = 20, AUX = GAME_SLOTS, SDSLOT = AUX + 1, OUTPUTS = SDSLOT + 1,
    SDSL_SIZE = PAGE * (1 + 256), SAVE_HEADER = 16,
    MAX_INDEX_PAGES = 256, MAX_TABLES = 256,
    MAX_SECTORS = 256, MAX_FILE = MAX_SECTORS * SECTOR,
    MAX_FIRST_LEVEL = (MAX_SECTORS + TREE_ITEMS - 1) / TREE_ITEMS,
    MAX_ICV_SIZE = (2 + MAX_FIRST_LEVEL) * PAGE
};

typedef struct { uint8_t *p; size_t n; } Blob;
typedef struct {
    Blob blob;
    const uint8_t *first_mac;
    uint32_t salt, sectors;
    int orphan;
    bool reserved, ambiguous;
} Icv;
typedef struct { uint32_t salt, size; bool present; } Indexed;

static uint32_t le16(const uint8_t *p) {
    return p[0] | (uint32_t)p[1] << 8;
}

static uint32_t le32(const uint8_t *p) {
    return le16(p) | le16(p + 2) << 16;
}

static uint64_t le64(const uint8_t *p) {
    return le32(p) | (uint64_t)le32(p + 4) << 32;
}

static void put32(uint8_t *p, uint32_t v) {
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8 * i));
}

static bool equal(const uint8_t *a, const uint8_t *b, size_t n) {
    unsigned diff = 0;
    while (n--) diff |= *a++ ^ *b++;
    return diff == 0;
}

static bool all_zero(const uint8_t *p, size_t n) {
    for (; n; --n, ++p) if (*p) return false;
    return true;
}

static void wipe(void *p, size_t size) {
    volatile uint8_t *bytes = p;
    while (size--) *bytes++ = 0;
}

static bool transfer(int fd, uint8_t *bytes, size_t size, bool writing) {
    while (size) {
        ssize_t n = writing ? write(fd, bytes, size) : read(fd, bytes, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        bytes += n;
        size -= (size_t)n;
    }
    return true;
}

/* 1 means absent; -1 means present but not readable within the format bound. */
static int read_blob(int dir, const char *name, size_t limit, Blob *out) {
    int fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT ? 1 : -1;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 || (uint64_t)st.st_size > limit) {
        close(fd);
        return -1;
    }
    size_t size = (size_t)st.st_size;
    uint8_t *p = malloc(size);
    bool ok = p && transfer(fd, p, size, false);
    close(fd);
    if (!ok) {
        free(p);
        return -1;
    }
    *out = (Blob){p, size};
    return 0;
}

static bool write_blob(int dir, const char *name, Blob blob) {
    int fd = openat(dir, name, O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return false;
    bool ok = transfer(fd, blob.p, blob.n, true);
    if (close(fd) || !ok) {
        unlinkat(dir, name, 0);
        return false;
    }
    return true;
}

static void hmac_sha256_128(const uint8_t key[16], const uint8_t *bytes, size_t n, uint8_t out[32]) {
    uint8_t pad[64], inner[32];
    GrSha256 sha;
    memset(pad, 0x36, sizeof pad);
    for (unsigned i = 0; i < 16; ++i) pad[i] ^= key[i];
    gr_sha256_init(&sha);
    gr_sha256_update(&sha, pad, sizeof pad);
    gr_sha256_update(&sha, bytes, n);
    gr_sha256_final(&sha, inner);
    for (unsigned i = 0; i < sizeof pad; ++i) pad[i] ^= 0x36 ^ 0x5c;
    gr_sha256_init(&sha);
    gr_sha256_update(&sha, pad, sizeof pad);
    gr_sha256_update(&sha, inner, sizeof inner);
    gr_sha256_final(&sha, out);
    wipe(pad, sizeof pad);
    wipe(inner, sizeof inner);
    wipe(&sha, sizeof sha);
}

static bool open_sealedkey(int sys, const uint8_t keys[32], uint8_t base[MAC]) {
    uint8_t sealed[80], mac[32], key[16];
    int fd = openat(sys, "sealedkey", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    struct stat st;
    bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && transfer(fd, sealed, sizeof sealed, false);
    close(fd);
    if (!ok || memcmp(sealed, "pfsSKKey", 8) || sealed[8] != 2 || !all_zero(sealed + 9, 7)) return false;
    hmac_sha256_128(keys, sealed, 48, mac);
    if (!equal(mac, sealed + 48, sizeof mac)) return false;
    GrAes aes;
    gr_aes_init(&aes, keys + 16, 16);
    gr_aes_cbc_decrypt(&aes, sealed + 16, sealed + 32, key, sizeof key);
    gr_sha1(key, sizeof key, base);
    wipe(key, sizeof key);
    wipe(&aes, sizeof aes);
    return true;
}

static void derive(const uint8_t base[MAC], uint32_t first, uint32_t second, uint8_t out[MAC]) {
    uint8_t input[2 * MAC], salt[8];
    put32(salt, first);
    put32(salt + 4, second);
    memcpy(input, base, MAC);
    gr_sha1(salt, sizeof salt, input + MAC);
    gr_sha1(input, sizeof input, out);
    wipe(input, sizeof input);
}

static void xts_decrypt(Blob file, const uint8_t base[MAC], uint32_t salt) {
    GrAes data, tweaks;
    uint8_t digest[MAC];
    derive(base, salt, 1, digest);
    gr_aes_init(&data, digest, 16);
    derive(base, salt, 2, digest);
    gr_aes_init(&tweaks, digest, 16);
    for (size_t offset = 0; offset < file.n; offset += SECTOR) {
        /* PFS uses the sector's byte offset, not its ordinal, as the XTS tweak. */
        uint8_t tweak[16] = {0};
        put32(tweak, (uint32_t)offset);
        gr_aes_encrypt_block(&tweaks, tweak, tweak);
        for (uint8_t *b = file.p + offset, *end = b + SECTOR; b < end; b += 16) {
            for (unsigned i = 0; i < 16; ++i) b[i] ^= tweak[i];
            gr_aes_decrypt_block(&data, b, b);
            unsigned carry = 0;
            for (unsigned i = 0; i < 16; ++i) {
                b[i] ^= tweak[i];
                unsigned next = tweak[i] >> 7;
                tweak[i] = (uint8_t)((tweak[i] << 1) | carry);
                carry = next;
            }
            if (carry) tweak[0] ^= 0x87;
        }
    }
    wipe(&data, sizeof data);
    wipe(&tweaks, sizeof tweaks);
    wipe(digest, sizeof digest);
}

static const uint8_t *index_page(const Blob *db, unsigned i) {
    return db->p + (i + 1) * PAGE;
}

static bool authenticate_index(const Blob *db, const uint8_t base[MAC]) {
    if (db->n < 2 * PAGE || db->n % PAGE) return false;
    const uint8_t *h = db->p;
    uint32_t version = le32(h + 8), root = le32(h + 24);
    unsigned pages = (unsigned)(db->n / PAGE - 1);
    if (memcmp(h, "SCENGPFS", 8) || version < 3 || version > 5 || le16(h + 12) != 2 ||
        le16(h + 14) || le32(h + 16) != PAGE || le32(h + 20) != NAMES + 1 ||
        le64(h + 40) != db->n - PAGE || root >= pages || !all_zero(h + 0x260, 0x1a0)) return false;

    uint8_t key[MAC], mac[MAC], hdr[0x160] = {0};
    derive(base, 10, 0, key);
    /* The MAC and first RSA signature are zeroed in the authenticated header. */
    memcpy(hdr, h, 0x4c);
    gr_hmac_sha1(key, MAC, hdr, sizeof hdr, mac);
    if (!equal(h + 0x4c, mac, MAC)) return false;

    uint8_t digests[MAX_INDEX_PAGES][MAC];
    uint16_t children[MAX_INDEX_PAGES], next[MAX_INDEX_PAGES];
    unsigned hash_count[MAX_INDEX_PAGES];
    const unsigned none = UINT16_MAX;
    for (unsigned i = 0; i < pages; ++i) children[i] = (uint16_t)none;
    for (unsigned i = 0; i < pages; ++i) {
        const uint8_t *p = index_page(db, i);
        uint32_t parent = le32(p), internal = le32(p + 4), names = le32(p + 8);
        if (internal > 1 || names > NAMES || le32(p + 12)) return false;
        if (i == root ? parent != UINT32_MAX : parent >= pages || parent == i) return false;
        if (i != root) {
            next[i] = children[parent];
            children[parent] = (uint16_t)i;
        }
        hash_count[i] = names + internal;
        if (version == 5) {
            gr_hmac_sha1(key, MAC, p + 4, PAGE - 4, digests[i]);
        } else {
            /* v3/v4 authenticate a chain over the stored hash slots, not the
             * record bytes. Corroborate target sizes and IDs with the payloads. */
            uint8_t pair[2 * MAC] = {0};
            for (unsigned j = 0; j < hash_count[i]; ++j) {
                memcpy(pair + MAC, p + PAGE_HASHES + j * MAC, MAC);
                gr_hmac_sha1(key, MAC, pair, sizeof pair, pair);
            }
            memcpy(digests[i], pair, MAC);
        }
    }
    wipe(key, sizeof key);
    if (!equal(h + 0x38, digests[root], MAC)) return false;

    /* Every non-root page must be reachable and backed by a distinct hash in
     * its parent. The single validated parent per page rules out reachable cycles. */
    uint16_t queue[MAX_INDEX_PAGES] = {(uint16_t)root};
    unsigned seen = 1;
    for (unsigned i = 0; i < seen; ++i) {
        unsigned parent = queue[i], used = 0;
        const uint8_t *hashes = index_page(db, parent) + PAGE_HASHES;
        if (children[parent] != none && le32(index_page(db, parent) + 4) != 1) return false;
        for (unsigned child = children[parent]; child != none; child = next[child]) {
            unsigned j = 0;
            while (j < hash_count[parent] && ((used & (1u << j)) ||
                   !equal(hashes + j * MAC, digests[child], MAC))) ++j;
            if (j == hash_count[parent]) return false;
            used |= 1u << j;
            queue[seen++] = (uint16_t)child;
        }
    }
    return seen == pages;
}

static bool icv_salt(const char *name, uint32_t *salt) {
    size_t n = strlen(name);
    if (n < 5 || n > 12 || strcmp(name + n - 4, ".icv")) return false;
    uint32_t value = 0;
    for (size_t i = 0; i < n - 4; ++i) {
        unsigned c = (unsigned char)name[i];
        if (c >= '0' && c <= '9') c -= '0';
        else if ((c | 32u) >= 'a' && (c | 32u) <= 'f') c = (c | 32u) - 'a' + 10;
        else return false;
        value = (value << 4) | c;
    }
    *salt = value;
    return true;
}

static unsigned groups(unsigned items) {
    return (items + TREE_ITEMS - 1) / TREE_ITEMS;
}

static unsigned group_items(unsigned items, unsigned start) {
    unsigned left = items - start;
    return left < TREE_ITEMS ? left : TREE_ITEMS;
}

/* ICV pages use a complete binary tree stored in breadth-first order. Leaf
 * numbers follow the right branches in that order, not the physical leaf order. */
static void leaf_order(unsigned items, unsigned order[TREE_MACS]) {
    order[0] = 0;
    for (unsigned i = 0; i < items - 1; ++i) {
        order[2 * i + 1] = order[i];
        order[2 * i + 2] = i + 1;
    }
}

static bool layout_icv(Icv *table) {
    Blob b = table->blob;
    const uint8_t *h = b.p;
    if (b.n < 2 * PAGE || b.n % PAGE || memcmp(h, "SCEICVDB", 8) || le32(h + 8) != 2 ||
        le32(h + 12) != SECTOR || le32(h + 16) != PAGE ||
        le32(h + 24) != UINT32_MAX || le32(h + 28) != UINT32_MAX || le64(h + 32) != b.n - PAGE ||
        !all_zero(h + 64, PAGE - 64)) return false;
    uint32_t sectors = le32(h + 40);
    if (!sectors || sectors > MAX_SECTORS) return false;
    unsigned items_by_level[MAX_FIRST_LEVEL], read_by_level[MAX_FIRST_LEVEL] = {0};
    unsigned levels = 0, total = 1, items = sectors;
    for (;;) {
        items_by_level[levels++] = items;
        total += groups(items);
        if (items <= TREE_ITEMS) break;
        items = groups(items);
    }
    if (b.n != total * PAGE) return false;
    const uint8_t *first = NULL, *root = NULL;
    for (unsigned i = 1; i < total; ++i) {
        const uint8_t *p = h + i * PAGE;
        unsigned level = le32(p);
        if (level >= levels || !all_zero(p + 4, 12) || le32(p + 16) != 16 + TREE_MACS * MAC ||
            le32(p + 20) != MAC || le32(p + 28)) return false;
        unsigned start = read_by_level[level] * TREE_ITEMS;
        if (start >= items_by_level[level]) return false;
        unsigned count = group_items(items_by_level[level], start);
        if (le32(p + 24) != 2 * count - 1) return false;
        ++read_by_level[level];
        if (!level && !start) {
            unsigned order[TREE_MACS];
            leaf_order(count, order);
            unsigned leaf = count - 1;
            while (order[leaf]) ++leaf;
            first = p + 32 + leaf * MAC;
        }
        if (level == levels - 1) {
            if (le32(h + 20) != i - 1) return false;
            root = p + 32;
        }
    }
    if (!first || !root || !equal(root, h + 44, MAC)) return false;
    table->first_mac = first;
    table->sectors = sectors;
    return true;
}

static bool verify_icv(const Icv *table, Blob file, const uint8_t key[MAC]) {
    uint8_t roots[MAX_FIRST_LEVEL][MAC];
    unsigned items = table->sectors;
    for (unsigned level = 0;; ++level) {
        unsigned group = 0;
        for (size_t off = PAGE; off < table->blob.n; off += PAGE) {
            const uint8_t *p = table->blob.p + off;
            if (le32(p) != level) continue;
            unsigned start = group * TREE_ITEMS, n = group_items(items, start);
            unsigned order[TREE_MACS];
            uint8_t tree[TREE_MACS * MAC];
            leaf_order(n, order);
            for (unsigned i = n - 1; i < 2 * n - 1; ++i) {
                unsigned index = start + order[i];
                if (!level) gr_hmac_sha1(key, MAC, file.p + index * SECTOR, SECTOR, tree + i * MAC);
                else memcpy(tree + i * MAC, roots[index], MAC);
            }
            for (unsigned i = n - 1; i; --i)
                gr_hmac_sha1(key, MAC, tree + (2 * i - 1) * MAC, 2 * MAC, tree + (i - 1) * MAC);
            if (!equal(p + 32, tree, (2 * n - 1) * MAC)) return false;
            memcpy(roots[group++], tree, MAC);
        }
        if (group == 1) return true;
        items = group;
    }
}

static Icv *find_icv(Icv *tables, unsigned n, uint32_t salt) {
    for (unsigned i = 0; i < n; ++i) if (tables[i].salt == salt) return &tables[i];
    return NULL;
}

static bool collect_icvs(DIR *dir, Icv tables[MAX_TABLES], unsigned *count) {
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) return errno == 0;
        uint32_t salt;
        if (!icv_salt(entry->d_name, &salt)) continue;
        Icv *t = find_icv(tables, *count, salt);
        if (t) {
            t->ambiguous = true;
            continue;
        }
        if (*count == MAX_TABLES) return false;
        t = &tables[(*count)++];
        t->salt = salt;
        t->orphan = -1;
        if (!read_blob(dirfd(dir), entry->d_name, MAX_ICV_SIZE, &t->blob) && !layout_icv(t)) {
            free(t->blob.p);
            t->blob = (Blob){0};
        }
    }
}

static int output_id(const char *name) {
    if (strlen(name) != 12 || strncasecmp(name, "data00", 6) || strcasecmp(name + 8, ".bin") ||
        name[6] < '0' || name[6] > '2' || name[7] < '0' || name[7] > '9') return -1;
    int id = (name[6] - '0') * 10 + name[7] - '0';
    return id <= AUX ? id : -1;
}

static bool index_outputs(const Blob *db, Icv *tables, unsigned ntables, Indexed outputs[OUTPUTS]) {
    uint32_t sys = 0;
    for (size_t off = PAGE; off < db->n; off += PAGE) {
        const uint8_t *p = db->p + off;
        unsigned n = le32(p + 8);
        for (unsigned i = 0; i < n; ++i) {
            const uint8_t *name = p + 16 + i * 72;
            const uint8_t *record = p + RECORDS + i * 16;
            if (!name[4] || !memchr(name + 4, 0, 68) || le16(record + 6) || le32(record + 12)) return false;
            if (!le16(record + 4) && !le32(record + 8)) continue; /* vacant record */
            if (!le32(name) && !strcasecmp((const char *)name + 4, "sce_sys")) {
                if (sys || !(le16(record + 4) & 0x8000)) return false;
                sys = le32(record);
                if (!sys || sys == UINT32_MAX) return false;
            }
            Icv *table = find_icv(tables, ntables, le32(record));
            if (table) table->reserved = true;
        }
    }
    for (size_t off = PAGE; off < db->n; off += PAGE) {
        const uint8_t *p = db->p + off;
        unsigned n = le32(p + 8);
        for (unsigned i = 0; i < n; ++i) {
            const uint8_t *name = p + 16 + i * 72;
            const uint8_t *record = p + RECORDS + i * 16;
            uint32_t parent = le32(name), id = le32(record), size = le32(record + 8);
            unsigned type = le16(record + 4);
            if (!type && !size) continue; /* vacant record */
            int target = -1;
            if (!parent) target = output_id((const char *)name + 4);
            else if (parent == sys && !strcasecmp((const char *)name + 4, "sdslot.dat")) target = SDSLOT;
            if (target < 0) continue;
            if (outputs[target].present || type & 0xe000 || !size || !id || id == UINT32_MAX) return false;
            for (unsigned j = 0; j < OUTPUTS; ++j)
                if (outputs[j].present && outputs[j].salt == id) return false;
            outputs[target] = (Indexed){id, size, true};
        }
    }
    return outputs[SDSLOT].present && outputs[SDSLOT].size == SDSL_SIZE;
}

static bool match_icv(const Icv *table, Blob file, const uint8_t base[MAC], bool orphan) {
    if (table->ambiguous || !table->first_mac || table->sectors != file.n / SECTOR) return false;
    uint8_t key[MAC], mac[MAC];
    derive(base, 10, table->salt, key);
    bool match = true;
    if (orphan) {
        gr_hmac_sha1(key, MAC, file.p, SECTOR, mac);
        match = equal(mac, table->first_mac, MAC);
    }
    match = match && verify_icv(table, file, key);
    wipe(key, sizeof key);
    return match;
}

static void output_name(unsigned id, char name[16]) {
    if (id == SDSLOT) memcpy(name, "sdslot.dat", sizeof "sdslot.dat");
    else {
        memcpy(name, "data0000.bin", sizeof "data0000.bin");
        name[6] = (char)('0' + id / 10);
        name[7] = (char)('0' + id % 10);
    }
}

static int open_dir(int dir, const char *name) {
    return openat(dir, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}

int gr_save_decode(const char *src, const char *dst, const uint8_t keys[32], uint32_t plaintext_slots,
                   char *error, size_t error_cap) {
    int source = -1, sys = -1, pfs = -1, dest = -1, dest_sys = -1;
    DIR *icvs = NULL;
    Blob db = {0}, file = {0};
    Icv tables[MAX_TABLES] = {0};
    Indexed indexed[OUTPUTS] = {0};
    unsigned count = 0, written = 0, active = 0;
    bool made_sys = false;
    uint8_t base[MAC];
    char name[16] = "", message[128];
    const char *failure = "Could not open staged Vita savedata.";
    const uint32_t game_slots = (1u << GAME_SLOTS) - 1;
    plaintext_slots &= game_slots;
    source = open_dir(AT_FDCWD, src);
    if (source < 0) goto done;
    sys = open_dir(source, "sce_sys");
    pfs = open_dir(source, "sce_pfs");
    if (sys < 0 || pfs < 0) goto done;
    int icv_fd = open_dir(pfs, "icv.db");
    if (icv_fd < 0) goto done;
    icvs = fdopendir(icv_fd);
    if (!icvs) {
        close(icv_fd);
        goto done;
    }
    failure = "Could not authenticate the retail Vita sealedkey.";
    if (!open_sealedkey(sys, keys, base)) goto done;
    failure = "Could not authenticate the Vita files.db index.";
    if (read_blob(pfs, "files.db", (1 + MAX_INDEX_PAGES) * PAGE, &db) || !authenticate_index(&db, base)) goto done;
    failure = "Could not read the Vita save integrity tables.";
    if (!collect_icvs(icvs, tables, &count)) goto done;
    failure = "The Vita files.db index has invalid save records.";
    if (!index_outputs(&db, tables, count, indexed)) goto done;
    free(db.p);
    db = (Blob){0};

    failure = "Could not prepare the decoded save directory.";
    dest = open_dir(AT_FDCWD, dst);
    if (dest < 0 || mkdirat(dest, "sce_sys", 0700)) goto done;
    made_sys = true;
    dest_sys = open_dir(dest, "sce_sys");
    if (dest_sys < 0) goto done;

    /* Decode the slot table first so a missing active slot is always fatal. */
    for (unsigned n = 0; n < OUTPUTS; ++n) {
        unsigned id = n ? n - 1 : SDSLOT;
        bool metadata = id == SDSLOT;
        const Indexed *entry = &indexed[id];
        unsigned mask = 1u << id;
        if (plaintext_slots & mask) continue;
        bool required = entry->present || (active & mask);
        output_name(id, name);
        int rd = read_blob(metadata ? sys : source, name, MAX_FILE, &file);
        /* A mixed backup may have a readable slot table. Use its active flags
         * for completeness, but never emit unauthenticated metadata. */
        bool plaintext_table = metadata && plaintext_slots && !rd && file.n == SDSL_SIZE &&
                               !memcmp(file.p, "SDSL", 4) && le32(file.p + 8) == 256;
        Icv *chosen = NULL;
        if (!plaintext_table) {
            if (rd || file.n % SECTOR || (entry->present &&
                ((uint64_t)entry->size + SECTOR - 1) / SECTOR != file.n / SECTOR)) goto invalid_file;
            if (entry->present) {
                chosen = find_icv(tables, count, entry->salt);
                if (!chosen || !match_icv(chosen, file, base, false)) goto invalid_file;
            } else {
                for (unsigned i = 0; i < count; ++i) {
                    Icv *t = &tables[i];
                    if (t->reserved || !match_icv(t, file, base, true)) continue;
                    if (chosen) goto invalid_file;
                    chosen = t;
                }
                if (!chosen) goto invalid_file;
            }
            xts_decrypt(file, base, chosen->salt);
        }
        if (metadata) {
            if (memcmp(file.p, "SDSL", 4) || le32(file.p + 8) != 256) goto invalid_file;
            file.n = SDSL_SIZE;
            for (unsigned i = 0; i < GAME_SLOTS; ++i) {
                if (file.p[0x200 + i] > 1) goto invalid_file;
                if (file.p[0x200 + i]) active |= 1u << i;
            }
            if (plaintext_table) {
                free(file.p);
                file = (Blob){0};
                continue;
            }
        } else {
            uint32_t size = le32(file.p + 8);
            if (memcmp(file.p, "ggdL", 4) || size <= SAVE_HEADER || size > file.n ||
                (entry->present && size > entry->size)) goto invalid_file;
            file.n = size;
        }
        failure = "Could not write the decoded save.";
        if (!entry->present && chosen->orphan != -1) {
            if (chosen->orphan >= 0) {
                char prior[16];
                output_name((unsigned)chosen->orphan, prior);
                if (unlinkat(dest, prior, 0)) goto done;
                written &= ~(1u << chosen->orphan);
                chosen->orphan = -2;
            }
        } else {
            if (!write_blob(metadata ? dest_sys : dest, name, file)) goto done;
            written |= mask;
            if (!entry->present) chosen->orphan = (int)id;
        }
        free(file.p);
        file = (Blob){0};
        continue;

invalid_file:
        if (required) {
            snprintf(message, sizeof message, "Could not verify Vita savedata file %s.", name);
            failure = message;
            goto done;
        }
        free(file.p);
        file = (Blob){0};
    }
    failure = "No complete, unambiguous Gravity Rush save was found.";
    unsigned available = written | plaintext_slots;
    if ((available & active) != active || !(available & game_slots)) goto done;
    failure = NULL;

done:
    if (failure && made_sys) {
        for (unsigned id = 0; id < OUTPUTS; ++id) {
            if (!(written & (1u << id))) continue;
            output_name(id, name);
            unlinkat(id == SDSLOT ? dest_sys : dest, name, 0);
        }
        unlinkat(dest, "sce_sys", AT_REMOVEDIR);
    }
    if (icvs) closedir(icvs);
    if (source >= 0) close(source);
    if (sys >= 0) close(sys);
    if (pfs >= 0) close(pfs);
    if (dest_sys >= 0) close(dest_sys);
    if (dest >= 0) close(dest);
    for (unsigned i = 0; i < count; ++i) free(tables[i].blob.p);
    free(db.p);
    free(file.p);
    wipe(base, sizeof base);
    if (error_cap) snprintf(error, error_cap, "%s", failure ? failure : "");
    return failure != NULL;
}
