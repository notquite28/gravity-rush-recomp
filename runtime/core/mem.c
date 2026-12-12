/* mem.c — 4GB guest address space reservation, page commit, region allocator, guest heap allocator. */
#include "rt.h"
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#else
#  include <sys/mman.h>
#  include <unistd.h>
#endif

uint8_t *g_mem;
#define PAGE 0x1000u
#define GUEST_SIZE 0x100000000ull
static uint8_t *g_committed;   /* 1 bit per page would do; 1 byte per page = 1MB, simpler */
static pthread_mutex_t g_mem_lock = PTHREAD_MUTEX_INITIALIZER;
#ifndef _WIN32
static uint64_t g_host_page_mask;
#endif

bool mem_init(void) {
#ifdef _WIN32
    g_mem = (uint8_t *)VirtualAlloc(NULL, GUEST_SIZE, MEM_RESERVE, PAGE_NOACCESS);
#else
    g_host_page_mask = (uint64_t)getpagesize() - 1;
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#ifdef MAP_NORESERVE
    flags |= MAP_NORESERVE;
#endif
    void *p = mmap(NULL, GUEST_SIZE, PROT_NONE, flags, -1, 0);
    g_mem = (p == MAP_FAILED) ? NULL : (uint8_t *)p;
#endif
    if (!g_mem) { RT_LOGE("mem: cannot reserve 4GB guest space"); return false; }
    g_committed = (uint8_t *)calloc(0x100000, 1);
    RT_LOGI("mem: guest base %p", (void *)g_mem);
    return true;
}

bool mem_commit(uint32_t addr, uint32_t size) {
    if (!size) return true;
    uint64_t end = (uint64_t)addr + size;
    if (end > GUEST_SIZE) return false;
    uint64_t a = addr & ~(uint64_t)(PAGE - 1);
    uint64_t e = (end + PAGE - 1) & ~(uint64_t)(PAGE - 1);
    pthread_mutex_lock(&g_mem_lock);
    bool ok = true;
    for (uint64_t p = a; p < e;) {
        if (g_committed[p >> 12]) { p += PAGE; continue; }
        uint64_t q = p;
        while (q < e && !g_committed[q >> 12]) q += PAGE;
#ifdef _WIN32
        bool committed = VirtualAlloc(g_mem + p, (SIZE_T)(q - p), MEM_COMMIT, PAGE_READWRITE) != NULL;
#else
        /* Host protection may cover neighbors; guest accounting still uses [p, q). */
        uint64_t start = p & ~g_host_page_mask;
        uint64_t stop = (q + g_host_page_mask) & ~g_host_page_mask;
        bool committed = mprotect(g_mem + start, (size_t)(stop - start), PROT_READ | PROT_WRITE) == 0;
#endif
        if (committed) memset(g_committed + (p >> 12), 1, (size_t)((q - p) >> 12));
        else ok = false;
        p = q;
    }
    pthread_mutex_unlock(&g_mem_lock);
    if (!ok) RT_LOGE("mem: commit failed %08x+%x", addr, size);
    return ok;
}

void mem_decommit(uint32_t addr, uint32_t size) {
    /* ponytail: keep pages committed (zeroed) — avoids use-after-free crashes masking real bugs */
    (void)addr; (void)size;
}

bool mem_is_committed(uint32_t addr) { return g_committed && g_committed[addr >> 12]; }

/* ---------------- region allocator (first fit over a sorted list) ---------------- */
typedef struct RBlock { uint32_t addr, size; struct RBlock *next; } RBlock;
static struct { uint32_t base, size; RBlock *head; } g_regions[2] = {
    { GMAP_USER_BASE, GMAP_USER_SIZE, NULL },
    { GMAP_CDRAM_BASE, GMAP_CDRAM_SIZE, NULL },
};

uint32_t mem_region_alloc(int region, uint32_t size, uint32_t align) {
    if (align < PAGE) align = PAGE;
    size = (size + PAGE - 1) & ~(PAGE - 1);
    pthread_mutex_lock(&g_mem_lock);
    uint32_t cur = g_regions[region].base;
    uint64_t end = (uint64_t)g_regions[region].base + g_regions[region].size;
    RBlock **pp = &g_regions[region].head;
    uint32_t found = 0;
    for (;;) {
        uint32_t cand = (cur + align - 1) & ~(align - 1);
        uint64_t limit = *pp ? (*pp)->addr : end;
        if ((uint64_t)cand + size <= limit) { found = cand; break; }
        if (!*pp) break;
        cur = (*pp)->addr + (*pp)->size;
        pp = &(*pp)->next;
    }
    if (found) {
        RBlock *b = (RBlock *)malloc(sizeof *b);
        b->addr = found; b->size = size; b->next = *pp; *pp = b;
    }
    pthread_mutex_unlock(&g_mem_lock);
    if (!found) { RT_LOGE("mem: region %d out of space (size %x)", region, size); return 0; }
    mem_commit(found, size);
    memset(g_mem + found, 0, size);
    return found;
}

void mem_region_free(uint32_t addr) {
    pthread_mutex_lock(&g_mem_lock);
    for (int r = 0; r < 2; r++)
        for (RBlock **pp = &g_regions[r].head; *pp; pp = &(*pp)->next)
            if ((*pp)->addr == addr) { RBlock *b = *pp; *pp = b->next; free(b); goto done; }
done:
    pthread_mutex_unlock(&g_mem_lock);
}

/* ---------------- guest heap ----------------
 * Boundary-tag allocator with segregated free lists, all metadata in guest memory.
 * Chunk layout (guest): [u32 prev_size][u32 size|flags] payload...   (header 8 bytes, payload 8-aligned)
 *   flags: bit0 = this chunk in use, bit1 = previous chunk in use.
 * Free chunk payload: [u32 next][u32 prev] ; footer: next chunk's prev_size = size.
 */
#define NBINS 128
struct GHeap {
    pthread_mutex_t lock;
    uint32_t base, end;        /* chunk area */
    uint32_t bins[NBINS];      /* guest addr of first free chunk (0 = empty) */
    uint32_t used, peak;
    char name[32];
};
#define CH_SIZE(a)   (rt_r32_h(a + 4) & ~7u)
#define MINCHUNK 16u

static inline uint32_t rt_r32_h(uint32_t a) { uint32_t v; memcpy(&v, g_mem + a, 4); return v; }
static inline void rt_w32_h(uint32_t a, uint32_t v) { memcpy(g_mem + a, &v, 4); }

static int bin_of(uint32_t sz) {
    if (sz < 1024) return (int)(sz >> 4);                 /* 0..63, exact classes of 16 */
    int l = 31 - __builtin_clz(sz);                         /* >= 10 */
    int sub = (int)((sz >> (l - 2)) & 3);
    int b = 64 + (l - 10) * 4 + sub;
    return b < NBINS ? b : NBINS - 1;
}
static void bin_insert(GHeap *h, uint32_t ch) {
    int b = bin_of(CH_SIZE(ch));
    uint32_t head = h->bins[b];
    rt_w32_h(ch + 8, head); rt_w32_h(ch + 12, 0);
    if (head) rt_w32_h(head + 12, ch);
    h->bins[b] = ch;
}
static void bin_remove(GHeap *h, uint32_t ch) {
    uint32_t nx = rt_r32_h(ch + 8), pv = rt_r32_h(ch + 12);
    if (pv) rt_w32_h(pv + 8, nx); else h->bins[bin_of(CH_SIZE(ch))] = nx;
    if (nx) rt_w32_h(nx + 12, pv);
}
static void set_hdr(uint32_t ch, uint32_t size, uint32_t flags) { rt_w32_h(ch + 4, size | flags); }

GHeap *gheap_create(uint32_t base, uint32_t size, const char *name) {
    GHeap *h = (GHeap *)calloc(1, sizeof *h);
    pthread_mutex_init(&h->lock, NULL);
    snprintf(h->name, sizeof h->name, "%s", name ? name : "heap");
    uint32_t b = (base + 7) & ~7u;
    uint32_t e = (base + size) & ~7u;
    mem_commit(base, size);
    h->base = b; h->end = e - 8;              /* sentinel chunk header at end (size 0, in use) */
    uint32_t sz = h->end - b;
    rt_w32_h(b, 0);
    set_hdr(b, sz, 2);                        /* free, prev "in use" (no prev) */
    rt_w32_h(h->end, sz); set_hdr(h->end, 0, 1);
    bin_insert(h, b);
    return h;
}
void gheap_destroy(GHeap *h) { if (h) { pthread_mutex_destroy(&h->lock); free(h); } }
bool gheap_owns(GHeap *h, uint32_t p) { return h && p >= h->base && p < h->end; }

static uint32_t take_chunk(GHeap *h, uint32_t need) {
    for (int b = bin_of(need); b < NBINS; b++) {
        for (uint32_t ch = h->bins[b]; ch; ch = rt_r32_h(ch + 8)) {
            uint32_t sz = CH_SIZE(ch);
            if (sz < need) continue;
            bin_remove(h, ch);
            uint32_t flags = rt_r32_h(ch + 4) & 2;
            uint32_t next = ch + sz;
            if (sz - need >= MINCHUNK) {
                uint32_t rest = ch + need, rsz = sz - need;
                set_hdr(ch, need, flags | 1);
                set_hdr(rest, rsz, 2);
                rt_w32_h(next, rsz);
                bin_insert(h, rest);
            } else {
                set_hdr(ch, sz, flags | 1);
                rt_w32_h(next + 4, rt_r32_h(next + 4) | 2);
            }
            return ch;
        }
    }
    return 0;
}

static void free_chunk(GHeap *h, uint32_t ch) {
    uint32_t sz = CH_SIZE(ch);
    uint32_t hdr = rt_r32_h(ch + 4);
    if (!(hdr & 1)) { RT_LOGE("gheap %s: double free %08x", h->name, ch + 8); return; }
    uint32_t next = ch + sz;
    uint32_t nhdr = rt_r32_h(next + 4);
    if (!(nhdr & 1)) { bin_remove(h, next); sz += nhdr & ~7u; }
    if (!(hdr & 2)) { uint32_t psz = rt_r32_h(ch); ch -= psz; bin_remove(h, ch); sz += psz; hdr = rt_r32_h(ch + 4); }
    set_hdr(ch, sz, hdr & 2);
    uint32_t nn = ch + sz;
    rt_w32_h(nn, sz);
    rt_w32_h(nn + 4, rt_r32_h(nn + 4) & ~2u);
    bin_insert(h, ch);
}

uint32_t gheap_alloc(GHeap *h, uint32_t size, uint32_t align) {
    if (!h) return 0;
    if (align < 8) align = 8;
    uint32_t need = (size + 8 + 7) & ~7u;
    if (need < MINCHUNK) need = MINCHUNK;
    pthread_mutex_lock(&h->lock);
    uint32_t ch;
    if (align <= 8) {
        ch = take_chunk(h, need);
    } else {
        ch = take_chunk(h, need + align + MINCHUNK);
        if (ch) {
            uint32_t p = ch + 8;
            uint32_t ap = (p + align - 1) & ~(align - 1);
            if (ap != p) {
                if (ap - p < MINCHUNK) ap += align;   /* leading fragment must be a valid chunk */
                uint32_t nch = ap - 8, lead = nch - ch;
                uint32_t tot = CH_SIZE(ch);
                uint32_t flags = rt_r32_h(ch + 4) & 2;
                set_hdr(ch, lead, flags | 1);
                set_hdr(nch, tot - lead, 2 | 1);
                rt_w32_h(nch, lead);
                free_chunk(h, ch);                     /* releases the lead fragment */
                ch = nch;
            }
            /* trim tail */
            uint32_t tot = CH_SIZE(ch);
            if (tot - need >= MINCHUNK) {
                uint32_t flags = rt_r32_h(ch + 4) & 3;
                set_hdr(ch, need, flags);
                uint32_t rest = ch + need;
                set_hdr(rest, tot - need, 2 | 1);
                free_chunk(h, rest);
            }
        }
    }
    uint32_t r = 0;
    if (ch) {
        h->used += CH_SIZE(ch);
        if (h->used > h->peak) h->peak = h->used;
        r = ch + 8;
    }
    pthread_mutex_unlock(&h->lock);
    if (!r) { static unsigned oom_n; if (oom_n++ < 8 || (oom_n & 1023) == 0) RT_LOGW("gheap %s: out of memory (size %u align %u, used %u) [#%u]", h->name, size, align, h->used, oom_n); }
    return r;
}

void gheap_free(GHeap *h, uint32_t p) {
    if (!h || !p) return;
    if (!gheap_owns(h, p)) { RT_LOGE("gheap %s: free of foreign pointer %08x", h->name, p); return; }
    pthread_mutex_lock(&h->lock);
    h->used -= CH_SIZE(p - 8);
    free_chunk(h, p - 8);
    pthread_mutex_unlock(&h->lock);
}

uint32_t gheap_usable(GHeap *h, uint32_t p) { (void)h; return p ? CH_SIZE(p - 8) - 8 : 0; }

uint32_t gheap_realloc(GHeap *h, uint32_t p, uint32_t size) {
    if (!p) return gheap_alloc(h, size, 8);
    if (!size) { gheap_free(h, p); return 0; }
    uint32_t old = gheap_usable(h, p);
    if (old >= size) return p;
    uint32_t np = gheap_alloc(h, size, 8);
    if (!np) return 0;
    memcpy(g_mem + np, g_mem + p, old);
    gheap_free(h, p);
    return np;
}

void gheap_stats(GHeap *h, uint32_t *total, uint32_t *used, uint32_t *max_free) {
    pthread_mutex_lock(&h->lock);
    uint32_t mf = 0;
    for (int b = 0; b < NBINS; b++)
        for (uint32_t ch = h->bins[b]; ch; ch = rt_r32_h(ch + 8)) if (CH_SIZE(ch) > mf) mf = CH_SIZE(ch);
    if (total) *total = h->end - h->base;
    if (used) *used = h->used;
    if (max_free) *max_free = mf;
    pthread_mutex_unlock(&h->lock);
}

/* ---------------- runtime-internal guest heap ---------------- */
static GHeap *g_rtheap;
uint32_t rt_galloc(uint32_t size, uint32_t align) {
    if (!g_rtheap) g_rtheap = gheap_create(GMAP_RTHEAP_BASE, GMAP_RTHEAP_SIZE, "rt");
    uint32_t p = gheap_alloc(g_rtheap, size, align);
    if (p) memset(g_mem + p, 0, size);
    return p;
}
void rt_gfree(uint32_t addr) { if (g_rtheap) gheap_free(g_rtheap, addr); }
uint32_t rt_gstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    uint32_t p = rt_galloc((uint32_t)n, 1);
    if (p) memcpy(g_mem + p, s, n);
    return p;
}
