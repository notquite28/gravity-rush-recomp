/* gxm_vk_draw.cpp - scenes, render targets, textures, pipelines and draw recording. */
#include "gxm_vk_internal.h"
#include <unordered_set>
#include <unordered_map>
#include <deque>
#include <thread>
#include <condition_variable>

namespace {

/* ---------------------------------------------------------------------------------------------- */
/* per-slot deferred destruction + descriptor caches                                                */
std::vector<RetireItem> s_retire[NUM_SLOTS];
std::unordered_map<uint64_t, VkDescriptorSet> s_desc[NUM_SLOTS];
std::unordered_map<uint64_t, VkDescriptorSet> s_dq[NUM_SLOTS];   /* quick cache: raw texture words + pass id -> set (skips resolve/hash/sampler lookups for repeated draws) */

struct RpKey { uint64_t v; };
std::unordered_map<uint64_t, VkRenderPass> s_rps;
std::unordered_map<uint32_t, VkSampler> s_samplers_unused;
std::unordered_map<uint64_t, VkSampler> s_samplers;

struct PipeKey {
    uint64_t w[10];
    bool operator==(const PipeKey &o) const { return memcmp(w, o.w, sizeof w) == 0; }
};
struct PipeKeyHash { size_t operator()(const PipeKey &k) const { uint64_t h = 1469598103934665603ull; for (int i = 0; i < 10; i++) { h ^= k.w[i]; h *= 1099511628211ull; h ^= h >> 29; } return (size_t)h; } };
std::unordered_map<PipeKey, VkPipeline, PipeKeyHash> s_pipes;
size_t s_pipes_saved = 0;
/* async pipeline creation: on drivers where a pipeline compile is slow (Adreno: 50-300 ms; desktop NVIDIA ~1-40 ms) the render thread would stall for every new state combination.
 * Mode: GXM_ASYNC_PIPELINES=0 never, =1 always, unset = automatic (switches on when the running average (EMA 0.2) of synchronous compiles exceeds 70 ms after 10 samples).
 * While a pipeline is being built the draw is skipped (objects appear a few frames late on a cold pipeline cache only). */
struct PipeJob {
    PipeKey key; VkPipelineShaderStageCreateInfo stg[2]; std::vector<VkVertexInputBindingDescription> binds; std::vector<VkVertexInputAttributeDescription> attrs;
    VkPipelineVertexInputStateCreateInfo vi; VkPipelineInputAssemblyStateCreateInfo ia; VkPipelineViewportStateCreateInfo vs; VkPipelineRasterizationStateCreateInfo rs;
    VkPipelineMultisampleStateCreateInfo ms; VkPipelineDepthStencilStateCreateInfo ds; VkPipelineColorBlendAttachmentState ba; VkPipelineColorBlendStateCreateInfo cb;
    VkDynamicState dyn[6]; VkPipelineDynamicStateCreateInfo dy; VkGraphicsPipelineCreateInfo gi; VkPipeline result = VK_NULL_HANDLE;
};
int g_pipe_async_mode = -1;      /* -1 auto, 0 off, 1 on */
bool g_pipe_async = false; double g_pipe_ema_ms = 0; int g_pipe_samples = 0;
std::unordered_set<PipeKey, PipeKeyHash> s_pending;
std::mutex s_pj_mu; std::condition_variable s_pj_cv; std::deque<PipeJob *> s_pj_queue; std::vector<PipeJob *> s_pj_ready; std::thread *s_pj_thread = nullptr;

struct UbCache { uint32_t ptr = 0, size = 0; uint64_t hash = 0, off = ~0ull; };

struct PC { uint32_t base[16]; float fb[4]; float zv[4]; float yv[4]; };   /* yv: HUD y offset / y-scale correction for the fragpos shaders (narrow aspects), zero = stock */
static_assert(sizeof(PC) == 112, "push constants");

struct Scene {
    bool active = false;
    Ctx *ctx = nullptr;
    RImg *col = nullptr, *dep = nullptr; SurfaceDesc cd; DepthDesc ds;
    VkRenderPass rp = VK_NULL_HANDLE; VkFramebuffer fb = VK_NULL_HANDLE; VkFormat cfmt = VK_FORMAT_UNDEFINED, dfmt = VK_FORMAT_UNDEFINED;
    bool has_stencil = false;
    uint64_t anc_pend[8]; int anc_npend = 0;   /* widescreen HUD: unmeasured first-sight draws that had no earlier neighbour (resolved by the next measured draw) */
    int anc_last = 0, anc_age = 99;   /* widescreen HUD: class of the last anchored draw and HUD draws since (cluster inheritance for draws without a measurable extent) */
    bool tm_seen = false, cap_seen = false;   /* widescreen: a 3D composite (tone map) was drawn in this scene / a captured full-screen frame was blitted (pause menu) */
    uint32_t vw = 0, vh = 0; float scale = 2.0f; float sx = 2.0f;   /* scale = host px per Vita px in y (and in x for 2D/HUD); sx = x scale of the bound target (wider for widescreen-widened 3D targets) */
    SyncObj *vsync = nullptr, *fsync = nullptr;
    bool dstore = false; bool fbf = false; VkImageView att_view = VK_NULL_HANDLE;
    uint64_t scene_id = 0; uint64_t pass_id = 0; int pass_draws = 0;
    bool pass_pending = false;
    /* bound state tracking */
    VkPipeline pipe = VK_NULL_HANDLE; VkDescriptorSet tset = VK_NULL_HANDLE; bool dset0 = false;
    bool vp_valid = false; VkViewport vp{}; VkRect2D sc{}; bool sc_valid = false;
    uint32_t st_ref = ~0u, st_cm = ~0u, st_wm = ~0u; float bias_c = 1e30f, bias_s = 1e30f;
    UbCache ub[2][8];
    /* visibility */
    std::vector<WbJob> wb;
    struct Rc { int32_t x0, y0, x1, y1; }; std::vector<Rc> written;   /* scaled-pixel rects drawn in the current pass (for self-sampling hazard checks) */
    int vis_cur = -1, vis_resume = -1; std::vector<SubmitRec::VisRec> vis; uint32_t vis_buf = 0, vis_stride = 0; uint32_t vis_op = 0;
    int draws = 0;
    struct UbRec { uint32_t gp, bytes; uint64_t off; bool def; }; std::vector<UbRec> ub_recs;   /* ring copies made in this pass (debug: GXM_UB_LATE) */
    bool area_full = true; struct Rc2 { int32_t x0, y0, x1, y1; } area{ 0, 0, 0, 0 };   /* render area of the current pass (scaled pixels) when not the whole target */
    std::vector<Notification> pending_notifs;
    std::vector<RImg *> dsamp;   /* depth images sampled directly in this scene (layout DEPTH_STENCIL_READ_ONLY until the scene ends) */
};
thread_local Scene S;

uint64_t fnv(const void *p, size_t n, uint64_t h = 1469598103934665603ull) {
    const uint8_t *b = (const uint8_t *)p; size_t i = 0;   /* 8 bytes per step (keys are in-process only) */
    for (; i + 8 <= n; i += 8) { uint64_t v; memcpy(&v, b + i, 8); h = (h ^ v) * 0x9FB21C651E98DF25ull; h ^= h >> 29; }
    for (; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; } return h;
}
/* uniform-buffer content hash: 8 independent multiply chains (xor, multiply by an odd constant is a bijection per step, so a differing word always changes its lane), ~8 bytes/cycle instead of one latency-bound chain */
uint64_t hash_words(const uint8_t *p, size_t n) {
    const uint64_t M = 0x9FB21C651E98DF25ull;
    uint64_t h0 = 0x243F6A8885A308D3ull, h1 = 0x13198A2E03707344ull, h2 = 0xA4093822299F31D0ull, h3 = 0x082EFA98EC4E6C89ull,
             h4 = 0x452821E638D01377ull, h5 = 0xBE5466CF34E90C6Cull, h6 = 0xC0AC29B7C97C50DDull, h7 = 0x3F84D5B5B5470917ull;
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        uint64_t v[8]; memcpy(v, p + i, 64);
        h0 = (h0 ^ v[0]) * M; h1 = (h1 ^ v[1]) * M; h2 = (h2 ^ v[2]) * M; h3 = (h3 ^ v[3]) * M;
        h4 = (h4 ^ v[4]) * M; h5 = (h5 ^ v[5]) * M; h6 = (h6 ^ v[6]) * M; h7 = (h7 ^ v[7]) * M;
    }
    uint64_t h = h0 ^ (h1 * 3) ^ (h2 * 5) ^ (h3 * 7) ^ (h4 * 11) ^ (h5 * 13) ^ (h6 * 17) ^ (h7 * 19);
    for (; i + 8 <= n; i += 8) { uint64_t v; memcpy(&v, p + i, 8); h = (h ^ v) * M; h ^= h >> 29; }
    for (; i < n; i++) { h ^= p[i]; h *= 0x100000001b3ull; }
    h ^= (uint64_t)n; h ^= h >> 32; h *= 0xff51afd7ed558ccdull; h ^= h >> 29;
    return h;
}

bool env_flag(const char *n, bool def) { const char *e = getenv(n); return e ? atoi(e) != 0 : def; }
struct UbStat { std::atomic<uint64_t> n{0}, miss{0}, bytes{0}, mbytes{0}; }; UbStat g_ubs[2][8]; bool g_ubstat = getenv("GXM_UBSTAT") != nullptr;
bool g_color_load = true, g_skip_missing = true; int g_trace = 0;
bool g_vislog = getenv("GXM_VISLOG") != nullptr;   /* debug: log every occlusion query (state at begin, result at completion) */
bool g_visforce = false;   /* debug: every visibility test reports visible */
int g_vis_hold = getenv("GXM_VIS_HOLD") ? atoi(getenv("GXM_VIS_HOLD")) : 2;   /* visibility results: zero results are held back as visible for this many consecutive cycles after the last visible one (0 = off) */
bool g_no_ub_extent = getenv("GXM_NO_UB_EXTENT") != nullptr;   /* debug: ignore the shader JSON used_words (compare/copy the full declared container) */
bool g_depth_direct = true;   /* GXM_DEPTH_COPY: copy depth textures through the ring */
bool g_hazard_tracking = false;
int g_ub_late = 0;   /* GXM_UB_LATE=1: count uniform buffers whose guest memory changed between the draw and the end of the pass; =2: also re-upload them (GPU-time read, as on the Vita) */
bool g_render_area = false;   /* GXM_RENDER_AREA=1: passes started by a self-sampling split only cover the rectangle of the draw that caused it (cheaper load/store on tilers) */
#define TRACE(...) do { if (g_trace) rt_log(RT_LOG_INFO, "GXMT: " __VA_ARGS__); } while (0)

}  // namespace

/* ================================================================================================ */
/* hooks used by gxm_vk_core.cpp                                                                     */
void vkd_init() {
    g_visforce = getenv("GXM_VIS_FORCE") != nullptr;
    g_depth_direct = getenv("GXM_DEPTH_COPY") == nullptr;
    g_hazard_tracking = getenv("GXM_HAZARD_TRACKING") != nullptr;
    g_color_load = env_flag("GXM_COLOR_LOAD", true);
    g_render_area = env_flag("GXM_RENDER_AREA", false); g_ub_late = getenv("GXM_UB_LATE") ? atoi(getenv("GXM_UB_LATE")) : 0;
    { const char *e = getenv("GXM_ASYNC_PIPELINES"); g_pipe_async_mode = e ? atoi(e) : -1; g_pipe_async = g_pipe_async_mode == 1; }
    g_skip_missing = env_flag("GXM_SKIP_MISSING", true); g_trace = getenv("GXM_TRACE") ? atoi(getenv("GXM_TRACE")) : 0;
    GXM_LOGI("renderer boot options: GXM_VIS_FORCE=%d GXM_DEPTH_COPY=%d GXM_HAZARD_TRACKING=%d GXM_ASYNC_PIPELINES=%s GXM_RENDER_AREA=%d",
        (int)g_visforce, (int)!g_depth_direct, (int)g_hazard_tracking,
        g_pipe_async_mode < 0 ? "auto" : g_pipe_async ? "1" : "0", (int)g_render_area);
}
void vkd_retire_to_slot(int slot, VkImage img, VkImageView v0, VkImageView v1, const Alloc &mem, VkBuffer buf, VkFramebuffer fb) {
    RetireItem it{}; it.img = img; it.v0 = v0; it.v1 = v1; it.mem = mem; it.buf = buf; it.fb = fb; s_retire[slot].push_back(it);
}
void vkd_slot_reset(int slot) {
    for (auto &it : s_retire[slot]) {
        if (it.fb) vkDestroyFramebuffer(V.dev, it.fb, nullptr);
        if (it.v0) vkDestroyImageView(V.dev, it.v0, nullptr);
        if (it.v1) vkDestroyImageView(V.dev, it.v1, nullptr);
        if (it.img) vkDestroyImage(V.dev, it.img, nullptr);
        if (it.buf) vkDestroyBuffer(V.dev, it.buf, nullptr);
        if (it.mem.blk) gpu_free(it.mem);
    }
    s_retire[slot].clear();
    s_desc[slot].clear(); s_dq[slot].clear();
}
void vkd_prepare_rec(SubmitRec &rec) {
    rec.wb = std::move(S.wb); S.wb.clear();
    rec.vis = std::move(S.vis); S.vis.clear(); rec.vis_buf = S.vis_buf; rec.vis_stride = S.vis_stride; rec.vis_slot = rec.slot;
}
static uint32_t fmt_bpp(VkFormat f);
static uint16_t f2h_wb(float f) {
    uint32_t x; memcpy(&x, &f, 4); uint32_t s = (x >> 16) & 0x8000, e = (x >> 23) & 0xFF, m = x & 0x7FFFFF;
    if (e == 255) return (uint16_t)(s | 0x7C00 | (m ? 0x200 : 0)); int ne = (int)e - 127 + 15; if (ne >= 31) return (uint16_t)(s | 0x7C00);
    if (ne <= 0) return (uint16_t)s; return (uint16_t)(s | (ne << 10) | (m >> 13));
}
static void do_writeback(const WbJob &j) {
    const uint8_t *src = V.ring_ptr + j.ring_off; uint32_t bpp = fmt_bpp(j.fmt), pitch = j.vstride * bpp;
    uint32_t sw = (j.gfmt >> 20) & 3;   /* color swizzle4: 0 ABGR 1 ARGB 2 RGBA 3 BGRA (for the 4-component formats) */
    uint32_t ox = j.rw ? (uint32_t)(j.rx * j.scale) : 0, oy = j.rw ? (uint32_t)(j.ry * j.scale) : 0;   /* region copy: ring holds only [ox,ox+w) x [oy,oy+h) */
    uint32_t y0 = j.rw ? j.ry : 0, y1 = j.rw ? j.ry + j.rh : j.vh, x0 = j.rw ? j.rx : 0, x1 = j.rw ? j.rx + j.rw : j.vw;
    for (uint32_t y = y0; y < y1; y++) {
        uint32_t sy = std::min<uint32_t>((uint32_t)(y * j.scale) - oy, j.h - 1);
        uint8_t *dst = g_gmem + j.addr + (uint64_t)y * pitch;
        for (uint32_t x = x0; x < x1; x++) {
            uint32_t sx = std::min<uint32_t>((uint32_t)(x * j.scale) - ox, j.w - 1);
            const uint8_t *p = src + ((uint64_t)sy * j.w + sx) * bpp; uint8_t *d = dst + (uint64_t)x * bpp;
            switch (j.fmt) {
            case VK_FORMAT_R8G8B8A8_UNORM: {
                uint8_t R = p[0], G = p[1], B = p[2], A = p[3];
                if (sw == 0) { d[0] = R; d[1] = G; d[2] = B; d[3] = A; } else if (sw == 1) { d[0] = B; d[1] = G; d[2] = R; d[3] = A; } else if (sw == 2) { d[0] = A; d[1] = B; d[2] = G; d[3] = R; } else { d[0] = A; d[1] = R; d[2] = G; d[3] = B; }
                break; }
            case VK_FORMAT_R16G16B16A16_SFLOAT: {
                uint16_t h4[4]; memcpy(h4, p, 8); uint16_t o[4];
                if (sw == 0) { o[0] = h4[0]; o[1] = h4[1]; o[2] = h4[2]; o[3] = h4[3]; } else if (sw == 1) { o[0] = h4[2]; o[1] = h4[1]; o[2] = h4[0]; o[3] = h4[3]; } else if (sw == 2) { o[0] = h4[3]; o[1] = h4[2]; o[2] = h4[1]; o[3] = h4[0]; } else { o[0] = h4[3]; o[1] = h4[0]; o[2] = h4[1]; o[3] = h4[2]; }
                memcpy(d, o, 8); break; }
            default: memcpy(d, p, bpp); break;   /* R8, RG8, R16F, R32F, A2B10G10R10 (ABGR): same layout */
            }
        }
    }
}
void vkd_complete_rec(SubmitRec &rec) {
    for (auto &s : rec.subs) vkd_complete_rec(s);
    if (!rec.wb.empty()) {
        const uint64_t t0 = rt_time_us();
        for (auto &j : rec.wb) {
            do_writeback(j);
            if (j.rw && getenv("GXM_EXPO_DBG")) {   /* luma of the guest rect exactly as FUN_8115e4a4 computes it: rows 256..352, cols 512..544 */
                static int n; if ((n++ % 120) == 0) { for (uint32_t ry0 : { 256u, 272u, 320u }) { uint64_t sum = 0; uint32_t mx = 0;
                    for (uint32_t y = ry0; y < ry0 + 16; y++) for (uint32_t x = 512; x < 544; x++) { uint32_t v; memcpy(&v, g_gmem + j.addr + (uint64_t)y * j.vstride * 4 + x * 4, 4); uint32_t l = (v & 0x3ff) * 0x72 + ((v & 0x3fffffff) >> 20) * 299 + ((v & 0xfffff) >> 10) * 0x24b; sum += l; mx = std::max(mx, l); }
                    rt_log(RT_LOG_INFO, "GXM: expo luma rows %u..%u: avg %.4f max %.4f", ry0, ry0 + 16, sum / 512.0 / 1.023e6, mx / 1.023e6); } } }
        }
        g_prof.wb_us.fetch_add(rt_time_us() - t0, std::memory_order_relaxed);
    }
    if (rec.vis.empty() || rec.vis_slot < 0 || !rec.vis_buf) return;
    VkQueryPool qp = V.slots[rec.vis_slot].qpool;
    /* One driver call for the query range. Do not wait for holes in that range. */
    uint32_t qlo = ~0u, qhi = 0; for (auto &v : rec.vis) if (v.q != ~0u) { qlo = std::min(qlo, v.q); qhi = std::max(qhi, v.q); }
    static thread_local std::vector<uint32_t> qres;
    const bool diag = V.mali_diag;
    const size_t words = diag ? 2 : 1;
    const size_t stride = words * sizeof(uint32_t);
    bool qok = false;
    if (qlo != ~0u && qhi < QUERY_MAX) {
        const uint32_t count = qhi - qlo + 1;
        if (diag) {
            if (qres.size() < count * words) qres.resize(count * words);
        } else {
            qres.assign(count, 1);  /* unavailable results are left untouched by Vulkan 1.1 */
        }
        const uint64_t start = diag ? rt_time_us() : 0;
        const VkResult qr = vkGetQueryPoolResults(V.dev, qp, qlo, count, count * stride, qres.data(), stride,
            diag ? VK_QUERY_RESULT_WITH_AVAILABILITY_BIT : 0);
        qok = qr == VK_SUCCESS || qr == VK_NOT_READY;
        if (diag) {
            g_prof.mali.vis_read_us.fetch_add(rt_time_us() - start, std::memory_order_relaxed);
            if (!qok) {
                g_prof.mali.vis_read_failures.fetch_add(1, std::memory_order_relaxed);
            } else {
                uint64_t unavailable = 0;
                for (size_t i = 1; i < count * words; i += words) unavailable += qres[i] == 0;
                if (unavailable) g_prof.mali.vis_unavailable.fetch_add(unavailable, std::memory_order_relaxed);
            }
        }
    }
    static const int hold_n = getenv("GXM_VIS_HOLD") ? g_vis_hold : g_vis_hold * ((getenv("GR_FRAMERATE") ? atoi(getenv("GR_FRAMERATE")) : 0) >= 90 ? 4 : 1);   /* default hold is counted in cycles: scale with the frame rate (2 cycles = 33 ms at 60 fps; 120 fps needs 4 for the same time) */
    for (auto &v : rec.vis) {
        uint32_t r = 1;
        if (v.q != ~0u && qok) {
            const size_t i = (v.q - qlo) * words;
            if (!diag || qres[i + 1]) r = qres[i];
        }
        if (g_visforce) r = 1;
        if (hold_n > 0 && v.idx < 8192 && !v.cont) {   /* temporal hysteresis: a test that flips to 0 for a cycle or two (camera edge, result latency) keeps reporting visible; hiding is delayed, showing never is */
            static std::unordered_map<uint32_t, std::vector<uint8_t>> hold; static thread_local uint32_t hb = ~0u; static thread_local std::vector<uint8_t> *hp = nullptr; if (hb != rec.vis_buf || !hp) { hp = &hold[rec.vis_buf]; if (hp->empty()) hp->assign(8192, 0); hb = rec.vis_buf; } auto &h = *hp;
            if (r) h[v.idx] = (uint8_t)hold_n; else if (h[v.idx]) { h[v.idx]--; r = 1; }
        }
        g_prof.vis_total++; if (!r) g_prof.vis_zero++;
        if (g_vislog) rt_log(RT_LOG_INFO, "VISR slot %d q %u idx %u op %x result %u buf %08x", rec.vis_slot, v.q, v.idx, v.op, r, rec.vis_buf);
        uint32_t *dst = (uint32_t *)(g_gmem + rec.vis_buf + v.idx * 4);
        if (v.op == 0x00040000u && !v.cont) *dst = r; else *dst = *dst + r;
    }
}
void vk_set_notification(uint32_t addr, uint32_t value) { if (addr) memcpy(g_gmem + addr, &value, 4); }

/* ================================================================================================ */
/* formats / render passes / images                                                                  */
/* ================================================================================================ */
static VkFormat color_format_for(uint32_t f) {
    VkFormat r = VK_FORMAT_R8G8B8A8_UNORM;
    switch (f & 0xF1800000u) {
    case 0xF0000000u: r = VK_FORMAT_R16_SFLOAT; break;
    case 0x00800000u: r = VK_FORMAT_R16G16_SFLOAT; break;
    case 0x10800000u: r = VK_FORMAT_R32_SFLOAT; break;
    case 0x60800000u: r = VK_FORMAT_A2B10G10R10_UNORM_PACK32; break;
    case 0x80800000u: r = VK_FORMAT_R8_UNORM; break;
    case 0xB0800000u: r = VK_FORMAT_R8G8_UNORM; break;
    case 0x01000000u: r = VK_FORMAT_R16G16B16A16_SFLOAT; break;
    case 0x11000000u: r = VK_FORMAT_R32G32_SFLOAT; break;
    default: break;
    }
    if (!vkc_format_ok(r, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT))
        r = VK_FORMAT_R8G8B8A8_UNORM;
    return r;
}
static VkFormat depth_format_for(uint32_t f, bool *stencil) {
    switch (f) {
    case 0x02444000u: *stencil = false; return VK_FORMAT_D16_UNORM;
    case 0x00044000u: case 0x000CC000u: *stencil = false; return VK_FORMAT_D32_SFLOAT;
    default: *stencil = true;
        if (vkc_format_ok(VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) return VK_FORMAT_D32_SFLOAT_S8_UINT;
        return VK_FORMAT_D24_UNORM_S8_UINT;
    }
}

enum { LOP_DONT_CARE = 0, LOP_LOAD = 1, LOP_CLEAR = 2 };
static VkRenderPass get_rp(VkFormat c, VkFormat d, int cl, int dl, bool dstore, bool cinit, bool dinit, bool fbf, bool cdiscard = false) {
    uint64_t key = ((uint64_t)cdiscard << 40) | (uint64_t)c | ((uint64_t)d << 16) | ((uint64_t)cl << 32) | ((uint64_t)dl << 34) | ((uint64_t)dstore << 36) | ((uint64_t)cinit << 37) | ((uint64_t)dinit << 38) | ((uint64_t)fbf << 39);
    auto it = s_rps.find(key); if (it != s_rps.end()) return it->second;
    auto lop = [](int l) { return l == LOP_LOAD ? VK_ATTACHMENT_LOAD_OP_LOAD : l == LOP_CLEAR ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE; };
    VkAttachmentDescription at[2]{};
    at[0].format = c; at[0].samples = VK_SAMPLE_COUNT_1_BIT; at[0].loadOp = lop(cl); at[0].storeOp = cdiscard ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
    at[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; at[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at[0].initialLayout = cinit ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED; at[0].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    uint32_t na = 1;
    if (d != VK_FORMAT_UNDEFINED) {
        at[1].format = d; at[1].samples = VK_SAMPLE_COUNT_1_BIT; at[1].loadOp = lop(dl); at[1].stencilLoadOp = lop(dl);
        at[1].storeOp = dstore ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE; at[1].stencilStoreOp = at[1].storeOp;
        at[1].initialLayout = dinit ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED; at[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        na = 2;
    }
    VkAttachmentReference cr{ 0, fbf ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL }, dr{ 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    VkAttachmentReference ir{ 0, VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sp{}; sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sp.colorAttachmentCount = 1; sp.pColorAttachments = &cr; sp.pDepthStencilAttachment = d != VK_FORMAT_UNDEFINED ? &dr : nullptr;
    if (fbf) { sp.inputAttachmentCount = 1; sp.pInputAttachments = &ir; if (V.fbf_mode & FBF_RASTER_ORDER) sp.flags = VK_SUBPASS_DESCRIPTION_RASTERIZATION_ORDER_ATTACHMENT_COLOR_ACCESS_BIT_EXT; }
    const VkPipelineStageFlags graphics = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    const VkAccessFlags graphics_acc = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    /* Transfer commands only occur outside the graphics subpass. Keep their scope on the external side. */
    const VkPipelineStageFlags external = graphics | VK_PIPELINE_STAGE_TRANSFER_BIT;
    const VkAccessFlags external_acc = graphics_acc | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    VkSubpassDependency dep[3]{};
    dep[0].srcSubpass = VK_SUBPASS_EXTERNAL; dep[0].dstSubpass = 0; dep[0].srcStageMask = external; dep[0].srcAccessMask = external_acc; dep[0].dstStageMask = graphics; dep[0].dstAccessMask = graphics_acc;
    /* Make the incoming attachment layout transition visible to framebuffer fetch. */
    if (fbf && (V.a650_cross_pass_barrier || V.fbf_mode == (FBF_RASTER_ORDER | FBF_DRAW_BARRIER)))
        dep[0].dstAccessMask |= VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
    dep[1].srcSubpass = 0; dep[1].dstSubpass = VK_SUBPASS_EXTERNAL; dep[1].srcStageMask = graphics; dep[1].srcAccessMask = graphics_acc; dep[1].dstStageMask = external; dep[1].dstAccessMask = external_acc;
    VkRenderPassCreateInfo ci{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO }; ci.attachmentCount = na; ci.pAttachments = at; ci.subpassCount = 1; ci.pSubpasses = &sp; ci.dependencyCount = 2; ci.pDependencies = dep;
    if (fbf && (V.fbf_mode & FBF_DRAW_BARRIER)) {   /* self-dependency allowing a by-region barrier before each fetch draw */
        dep[2].srcSubpass = dep[2].dstSubpass = 0;
        dep[2].srcStageMask = dep[2].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        dep[2].srcAccessMask = dep[2].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
        dep[2].dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT; ci.dependencyCount = 3;
    } else if (V.a650_cross_pass_barrier) {
        /* Hidden passes share pipelines with visible passes, so give them the same dependency. */
        dep[2].srcSubpass = dep[2].dstSubpass = 0;
        dep[2].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dep[2].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        dep[2].dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT; ci.dependencyCount = 3;
    }
    VkRenderPass rp = VK_NULL_HANDLE; VKCHK(vkCreateRenderPass(V.dev, &ci, nullptr, &rp));
    s_rps[key] = rp; return rp;
}

static uint64_t g_rt_gen = 1;   /* bumped whenever V.colors gains/loses a surface (retire_rimg, new surface): invalidates the find_rt cache */
static void retire_rimg(RImg *r) {
    g_rt_gen++;
    for (auto &c : r->crops) vkc_retire_image(c.img, c.view, VK_NULL_HANDLE, c.mem, VK_NULL_HANDLE, VK_NULL_HANDLE);
    vkc_retire_image(r->img, r->view, r->view_srgb, r->mem, VK_NULL_HANDLE, VK_NULL_HANDLE); delete r;
}
static uint32_t fmt_bpp(VkFormat f) {
    switch (f) { case VK_FORMAT_R8_UNORM: return 1; case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R16_SFLOAT: return 2; case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32G32_SFLOAT: return 8; default: return 4; }
}
/* find the render target containing guest address addr (the game may sample a sub-rectangle of a surface).
 * Deterministic (independent of hash-map iteration order, which differs between libstdc++ and libc++): an exact base address wins, otherwise the surface
 * with the greatest base address below addr whose extent covers it. Surfaces not rendered for ~10 s are ignored: the game reuses their memory for real textures. */
static RImg *find_rt_slow(uint32_t addr, uint32_t *x0, uint32_t *y0);
static RImg *find_rt(uint32_t addr, uint32_t *x0, uint32_t *y0) {   /* small direct-mapped cache in front of the (map-walking) search; entries also expire every 32 presented frames (stale-surface rule) */
    struct E { uint32_t addr; uint64_t gen; RImg *r; uint32_t x0, y0; };
    static E cache[64];
    const uint64_t gen = (g_rt_gen << 20) ^ (V.frame >> 5);
    E &e = cache[(addr >> 4) * 2654435761u >> 26];
    if (e.addr == addr && e.gen == gen) { *x0 = e.x0; *y0 = e.y0; return e.r; }
    RImg *r = find_rt_slow(addr, x0, y0);
    e.addr = addr; e.gen = gen; e.r = r; e.x0 = *x0; e.y0 = *y0; return r;
}
static RImg *find_rt_slow(uint32_t addr, uint32_t *x0, uint32_t *y0) {
    *x0 = *y0 = 0;
    auto it = V.colors.find(addr); if (it != V.colors.end()) return it->second;
    RImg *best = nullptr; uint32_t best_base = 0;
    for (auto &kv : V.colors) {
        RImg *r = kv.second; if (!r->vstride) continue;
        uint32_t bpp = fmt_bpp(r->fmt), pitch = r->vstride * bpp; uint64_t size = (uint64_t)pitch * r->vh;
        if (!(addr > kv.first && addr < kv.first + size)) continue;
        if (r->valid && V.frame > r->rendered_frame + 600) continue;
        if (!best || kv.first > best_base) { best = r; best_base = kv.first; }
    }
    if (!best) return nullptr;
    uint32_t bpp = fmt_bpp(best->fmt), pitch = best->vstride * bpp, off = addr - best_base;
    *y0 = off / pitch; *x0 = (off % pitch) / bpp; return best;
}
/* copy [x0,y0,w,h] (Vita pixels) of r into a standalone image; the copy is refreshed once per scene (recorded in the upload command buffer) */
static VkImageView get_crop(RImg *r, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h) {
    const float sc = r->sy, scx = r->sx;
    uint32_t sx = (uint32_t)(x0 * scx), sy = (uint32_t)(y0 * sc), sw = std::min<uint32_t>((uint32_t)ceilf(w * scx), r->w - std::min(sx, r->w)), sh = std::min<uint32_t>((uint32_t)ceilf(h * sc), r->h - std::min(sy, r->h));
    if (!sw || !sh) return VK_NULL_HANDLE;
    Crop *cp = nullptr;
    for (auto &c : r->crops) if (c.x0 == x0 && c.y0 == y0 && c.w == w && c.h == h) cp = &c;
    Slot &sl = V.slots[g_cur_slot];
    if (!cp) {
        Crop c; c.x0 = x0; c.y0 = y0; c.w = w; c.h = h;
        VkImageCreateInfo ci{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO }; ci.imageType = VK_IMAGE_TYPE_2D; ci.format = r->fmt; ci.extent = { sw, sh, 1 }; ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL; ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(V.dev, &ci, nullptr, &c.img) != VK_SUCCESS) return VK_NULL_HANDLE;
        VkMemoryRequirements rq; vkGetImageMemoryRequirements(V.dev, c.img, &rq); c.mem = gpu_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false);
        if (!c.mem.mem) { vkDestroyImage(V.dev, c.img, nullptr); return VK_NULL_HANDLE; }
        vkBindImageMemory(V.dev, c.img, c.mem.mem, c.mem.off);
        c.view = vkc_make_view(c.img, r->fmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, VkComponentMapping{});
        r->crops.push_back(c); cp = &r->crops.back();
        GXM_LOGD("crop of 0x%08x: %u,%u %ux%u (scaled %ux%u)", r->key, x0, y0, w, h, sw, sh);
    }
    if (cp->scene != S.pass_id) {
        cp->scene = S.pass_id; g_prof.crop_n++; g_prof.crop_kb += (uint64_t)sw * sh * fmt_bpp(r->fmt) / 1024;
        const VkAccessFlags all_w = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
        VkImageMemoryBarrier b[2];
        vkc_fill_image_barrier(b[0], r->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, all_w, VK_ACCESS_TRANSFER_READ_BIT);
        vkc_fill_image_barrier(b[1], cp->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, all_w, VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdPipelineBarrier(vkc_ucb(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, b);
        VkImageCopy rg{}; rg.srcSubresource = rg.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; rg.srcOffset = { (int32_t)sx, (int32_t)sy, 0 }; rg.extent = { sw, sh, 1 };
        vkCmdCopyImage(vkc_ucb(), r->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, cp->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
        vkc_fill_image_barrier(b[0], r->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        vkc_fill_image_barrier(b[1], cp->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        vkCmdPipelineBarrier(vkc_ucb(), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 2, b);
    }
    return cp->view;
}
/* widescreen: only the 3D scene targets (main HDR/final/capture/depth 720x408, half-res 360x204) are widened; everything else (bloom atlas, shadow/occlusion maps,
 * ComicDemo mask) keeps its stock shape. The guest keeps seeing the Vita sizes/strides. */
static bool wide_target(uint32_t vw, uint32_t vh) { return g_wide_aspect > 0.0f && ((vw == 720 && vh == 408) || (vw == 360 && vh == 204)); }
static void scaled_dims(uint32_t vw, uint32_t vh, uint32_t *w, uint32_t *h, float *sx) {
    *h = (uint32_t)ceilf(vh * V.scale);
    if (wide_target(vw, vh)) { *w = (uint32_t)(((uint64_t)vw * vkc_wide_full_w() + 360) / 720); *sx = (float)*w / (float)vw; }
    else { *w = (uint32_t)ceilf(vw * V.scale); *sx = V.scale; }
}
static RImg *get_color_img(const SurfaceDesc &cd) {
    uint32_t w, h; float isx; scaled_dims(cd.width, cd.height, &w, &h, &isx);
    VkFormat fmt = color_format_for(cd.format);
    uint32_t want_gamma = (cd.gamma && fmt == VK_FORMAT_R8G8B8A8_UNORM && vkc_format_ok(VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT)) ? 1u : 0u;
    auto it = V.colors.find(cd.data);
    if (it != V.colors.end()) {
        RImg *r = it->second;
        if (r->w == w && r->h == h && r->fmt == fmt && r->ggamma == want_gamma) return r;
        retire_rimg(r); V.colors.erase(it);
    }
    RImg *r = vkc_create_rimg(cd.data, w, h, fmt, false, false, fmt == VK_FORMAT_R8G8B8A8_UNORM && vkc_format_ok(VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT));
    if (!r) return nullptr;
    r->ggamma = want_gamma; r->sx = isx; r->sy = V.scale;
    r->vw = cd.width; r->vh = cd.height; r->vstride = cd.stride ? cd.stride : cd.width; r->gfmt = cd.format; r->gtype = cd.type; V.colors[cd.data] = r; g_rt_gen++;
    GXM_LOGD("color target 0x%08x %ux%u (scaled %ux%u) fmt %d", cd.data, cd.width, cd.height, w, h, (int)fmt);
    return r;
}
static RImg *get_depth_img(const DepthDesc &ds, uint32_t vw, uint32_t vh, bool *stencil) {
    uint32_t w, h; float isx; scaled_dims(vw, vh, &w, &h, &isx);
    VkFormat fmt = depth_format_for(ds.format, stencil);
    uint32_t addr = ds.depth_data ? ds.depth_data : ds.stencil_data;
    uint32_t key = addr ^ (w * 2654435761u) ^ (h * 40503u) ^ (uint32_t)fmt;
    auto it = V.depths.find(key);
    if (it != V.depths.end()) return it->second;
    RImg *r = vkc_create_rimg(key, w, h, fmt, true, *stencil);
    if (!r) return nullptr;
    r->sx = isx; r->sy = V.scale; r->vw = vw; r->vh = vh; V.depths[key] = r;
    if (ds.depth_data) V.depth_by_addr[ds.depth_data] = { r, 0 };
    if (ds.stencil_data && *stencil && ds.stencil_data != ds.depth_data) V.depth_by_addr[ds.stencil_data] = { r, 1 };
    return r;
}

/* widescreen: the game's projection aspect is one float (CameraView.aspect, pointed to by the guest global at 0x8168cce8, written once at boot with 16/9 by FUN_81157210
 * and only read afterwards: widescreen_plan.md 1.2, verified against the ELF). Overwrite it with the aspect of the widened targets so horizontal FOV grows (Hor+; vertical FOV is
 * kept) - the projection matrix, the CPU frustum planes (derived from the inverted ViewProj) and the occlusion test all follow automatically. */
static void wide_sync_camera() {
    if (g_wide_aspect <= 0.0f || !g_gmem) return;
    uint32_t va; memcpy(&va, H(0x8168cce8u), 4);
    if (!va || (va & 3) || va < 0x80000000u) return;
    float want = (float)vkc_wide_full_w() / (float)ceilf(408.0f * V.scale), cur; memcpy(&cur, H(va), 4);
    if (cur == want) return;
    if (!(cur > 1.0f && cur < 3.6f)) return;   /* not a camera aspect: do not touch */
    memcpy(H(va), &want, 4);
    static bool once = false; if (!once) { once = true; GXM_LOGI("widescreen: camera aspect at 0x%08x %.4f -> %.4f", va, cur, want); }
}

/* ================================================================================================ */
/* scenes                                                                                            */
/* ================================================================================================ */
static void wait_sync(SyncObj *s) {
    if (!s) return; struct T { uint64_t t0 = rt_time_us(); ~T() { g_prof.sync_us += rt_time_us() - t0; } } tt;
    std::unique_lock<std::mutex> lk(s->mu);
    if (!s->linked) return;
    if (!s->cv.wait_for(lk, std::chrono::milliseconds(250), [&] { return s->released; })) {
        static int n = 0; if (n++ < 5) GXM_LOGW("sync object wait timed out (display queue stalled?)");
    }
}

static void a650_pipeline_switch_barrier(VkCommandBuffer cb, bool cross_pass) {
    if (cross_pass) {
        /* Framebuffer-global: the next pass may sample a different region of the old target. */
        VkMemoryBarrier mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
        mb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0, 1, &mb, 0, nullptr, 0, nullptr);
    } else {
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             VK_DEPENDENCY_BY_REGION_BIT, 0, nullptr, 0, nullptr, 0, nullptr);
    }
    static bool logged[2] = {};
    if (!logged[cross_pass]) {
        logged[cross_pass] = true;
        GXM_LOGI("A650 diagnostic: first %s pipeline-switch barrier recorded", cross_pass ? "cross-pass" : "in-pass");
    }
}

static void record_pass_begin(VkCommandBuffer cb) {
    VkClearValue clears[2]{};
    clears[0].color = { { 0, 0, 0, 1 } };
    clears[1].depthStencil = { S.ds.bg_depth, (uint32_t)S.ds.bg_stencil };
    VkRenderPassBeginInfo bi{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    bi.renderPass = S.rp; bi.framebuffer = S.fb;
    bi.renderArea = S.area_full ? VkRect2D{ { 0, 0 }, { S.col->w, S.col->h } }
        : VkRect2D{ { S.area.x0, S.area.y0 }, { (uint32_t)(S.area.x1 - S.area.x0), (uint32_t)(S.area.y1 - S.area.y0) } };
    bi.clearValueCount = S.dep ? 2 : 1; bi.pClearValues = clears;
    vkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
    S.pass_pending = false;
}

static void begin_pass(bool continued, const Scene::Rc *area = nullptr) {
    RImg *col = S.col, *dep = S.dep;
    int cl; bool cinit = col->valid;
    /* depth-only scenes (shadow maps) render into a hidden colour target nobody reads: no load/store traffic */
    const bool hidden = (S.cd.data >> 28) == 0xFu;
    if (hidden) { cl = LOP_DONT_CARE; cinit = false; }
    else if (continued) { cl = LOP_LOAD; cinit = true; } else cl = col->valid ? (g_color_load ? LOP_LOAD : (col->sx != col->sy ? LOP_CLEAR : LOP_DONT_CARE)) : LOP_CLEAR;   /* widened targets: clear (the wings are never written when only the 16:9 HUD is drawn) */
    int dl = LOP_DONT_CARE; bool dinit = false;
    if (dep) {
        if (continued || ((S.ds.flags & 2) && dep->valid)) { dl = LOP_LOAD; dinit = true; }
        else dl = LOP_CLEAR;
    }
    S.pass_id = ++V.epoch; S.pass_draws = 0; S.written.clear();
    S.fbf = col->fbf_hint;
    S.rp = get_rp(S.cfmt, dep ? S.dfmt : VK_FORMAT_UNDEFINED, cl, dl, S.dstore, cinit, dinit, S.fbf, hidden);
    S.att_view = col->ggamma ? col->view_srgb : col->view;
    VkImageView views[2] = { S.att_view, dep ? dep->view : VK_NULL_HANDLE };
    VkFramebufferCreateInfo fi{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO }; fi.renderPass = S.rp; fi.attachmentCount = dep ? 2 : 1; fi.pAttachments = views; fi.width = col->w; fi.height = col->h; fi.layers = 1;
    VKCHK(vkCreateFramebuffer(V.dev, &fi, nullptr, &S.fb));
    vkd_retire_to_slot(g_cur_slot, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, Alloc{}, VK_NULL_HANDLE, S.fb);
    Slot &sl = V.slots[g_cur_slot];
    vkCmdResetQueryPool(sl.cb, sl.qpool, 0, QUERY_MAX);
    S.area_full = true;
    if (area && g_render_area) {
        int32_t x0 = std::max<int32_t>(0, area->x0), y0 = std::max<int32_t>(0, area->y0), x1 = std::min<int32_t>((int32_t)col->w, area->x1), y1 = std::min<int32_t>((int32_t)col->h, area->y1);
        if (x1 > x0 && y1 > y0 && (x1 - x0 < (int32_t)col->w || y1 - y0 < (int32_t)col->h)) { S.area_full = false; g_prof.area_passes++; S.area = { x0, y0, x1, y1 }; }
    }
    /* Only the first recorded draw can tell us whether the pipeline changed across passes. */
    S.pass_pending = V.a650_cross_pass_barrier && !hidden && S.ctx->a650_last_draw_pipeline;
    if (!S.pass_pending) record_pass_begin(sl.cb);
    S.pipe = VK_NULL_HANDLE; S.tset = VK_NULL_HANDLE; S.dset0 = false; S.vp_valid = false; S.sc_valid = false; S.st_ref = S.st_cm = S.st_wm = ~0u; S.bias_c = S.bias_s = 1e30f;
    for (auto &u : S.ub) for (auto &e : u) e = UbCache();
    S.vis_cur = -1;
}

bool vk_begin_scene_impl(Ctx &c, const RenderTargetObj *rt, const SurfaceDesc &cd, const DepthDesc &ds, SyncObj *vsync, SyncObj *fsync);
bool vk_begin_scene(Ctx &c, const RenderTargetObj *rt, const SurfaceDesc &cd, const DepthDesc &ds, SyncObj *vsync, SyncObj *fsync) {
    wait_sync(vsync); if (fsync != vsync) wait_sync(fsync);
    std::lock_guard<std::recursive_mutex> lk(g_be_mu);
    uint64_t t0 = rt_time_us(); bool r = vk_begin_scene_impl(c, rt, cd, ds, vsync, fsync); g_prof.begin_us += rt_time_us() - t0; return r;
}
/* The game renders from several threads (DrawThread, Gfx::VisibilityTestThread) with different contexts. The backend keeps one global scene state and one recording
 * slot, so scenes are serialised: BeginScene takes this lock, EndScene releases it (the GPU executes scenes serially on the Vita anyway). */
/* widescreen: comic / dialogue / pause screens are one 16:9 UI block. g_comic_t = log time (s) of the last scene rendered into the ComicDemo mask target (C5, 960x544 at 0x71400000), g_cap_t = last captured-frame blit
 * (pause / Kaiwa dim copy). While either is recent the whole display scene is a UI screen: no edge anchoring, no wing markers, no camera-projected-UI path (those classify per draw by measured extent and flipped between frames) */
static double g_comic_t = -1e9, g_cap_t = -1e9;
static const double WIDE_UI_HOLD = 0.35;
static double wide_now() { return rt_time_us() / 1000000.0; }
static bool wide_ui_screen() { double t = wide_now(); return t - g_comic_t < WIDE_UI_HOLD || t - g_cap_t < WIDE_UI_HOLD; }
bool vk_begin_scene_impl(Ctx &c, const RenderTargetObj *rt, const SurfaceDesc &cd, const DepthDesc &ds, SyncObj *vsync, SyncObj *fsync) {
    if (!V.dev) return false;
    if (cd.width == 960 && cd.height == 544 && cd.data == 0x71400000u) g_comic_t = wide_now();
    if (cd.data == 0x70000000u || cd.data == 0x70140000u || cd.data == 0x70280000u) { extern void gxm_debug_dump_targets(uint64_t); gxm_debug_dump_targets(V.frame); }   /* debug: dump when the final (display) scene starts */
    S = Scene();
    S.ctx = &c; S.cd = cd; S.ds = ds; S.vsync = vsync; S.fsync = fsync; S.vw = cd.width; S.vh = cd.height; S.scale = V.scale; S.scene_id = ++V.epoch;
    S.col = get_color_img(cd);
    if (!S.col) { GXM_LOGE("cannot create color target"); return false; }
    S.sx = S.col->sx;
    // An un-downscaled Vita 4x target stores its 2x2 sample grid across the
    // full attachment. Our single-sample image renders that grid spatially.
    if (rt && rt->samples == GXM_MULTISAMPLE_4X && cd.scale_mode == GXM_COLOR_SCALE_NONE &&
        cd.width == 2 * rt->w && cd.height == 2 * rt->h) {
        S.vw = rt->w; S.vh = rt->h;
        S.sx *= 2.0f; S.scale *= 2.0f;
    }
    wide_sync_camera();
    S.cfmt = S.col->ggamma ? VK_FORMAT_R8G8B8A8_SRGB : S.col->fmt;
    if (ds.valid) {
        bool st = false; S.dep = get_depth_img(ds, cd.width, cd.height, &st); S.has_stencil = st;
        if (S.dep) S.dfmt = S.dep->fmt;
    }
    S.dstore = (ds.flags & 4) != 0;
    if (g_cur_slot < 0) vkc_acquire_slot();
    /* GXM: BeginScene resets viewport and region clip to the full surface */
    c.viewport_set = false; c.rc_mode = GXM_REGION_NONE;
    begin_pass(false);
    S.active = true; c.in_scene = true; g_prof.scenes++;
    TRACE("BeginScene %llu target 0x%08x %ux%u fmt=0x%x img=%ux%u depth=%d zdata=0x%08x sdata=0x%08x dfmt=0x%x flags=%x", (unsigned long long)S.scene_id, cd.data, cd.width, cd.height, cd.format, S.col->w, S.col->h, ds.valid, ds.depth_data, ds.stencil_data, ds.format, ds.flags);
    return true;
}

static bool g_expo_wb = !getenv("GXM_EXPOSURE_WB") || atoi(getenv("GXM_EXPOSURE_WB")) != 0;
static int wb_mode() { static int m = [] { const char *e = getenv("GXM_WRITEBACK"); return !e ? 0 : !strcmp(e, "all") ? 2 : atoi(e);   /* default OFF: no evidence the game reads render targets on the CPU, and it changes timing */ }(); return m; }
static bool wb_supported(RImg *r) {
    if (r->gtype != 0) return false;   /* only LINEAR surfaces */
    switch (r->fmt) { case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R32_SFLOAT: return true; default: return false; }
}
static void end_pass_and_submit(std::vector<Notification> &&notifs, bool final_scene) {
    Slot &sl = V.slots[g_cur_slot];
    if (S.pass_pending) record_pass_begin(sl.cb);   /* no draw: still perform attachment clears and transitions */
    S.vis_resume = final_scene ? -1 : S.vis_cur;   /* a test cut by a mid-scene split continues in the next piece */
    if (S.vis_cur >= 0) { if (S.vis.back().q != ~0u) vkCmdEndQuery(sl.cb, sl.qpool, (uint32_t)(S.vis.back().q)); S.vis_cur = -1; }
    vkCmdEndRenderPass(sl.cb);
    if (final_scene && !S.dsamp.empty()) {   /* depth images sampled directly in this scene go back to the attachment layout the render passes expect */
        std::vector<VkImageMemoryBarrier> bb;
        for (RImg *r : S.dsamp) {
            VkImageMemoryBarrier b; vkc_fill_image_barrier(b, r->img, VK_IMAGE_ASPECT_DEPTH_BIT | (r->stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0), VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
            bb.push_back(b);
        }
        vkCmdPipelineBarrier(sl.cb, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, (uint32_t)bb.size(), bb.data());
        S.dsamp.clear();
    }
    if (final_scene && wb_mode() && S.col->sx == S.col->sy && (S.cd.data >> 28) != 0xFu && wb_supported(S.col) && (wb_mode() == 2 || (!S.col->is_display && (uint64_t)S.col->vw * S.col->vh <= 400000))) {
        RImg *r = S.col; uint32_t bpp = fmt_bpp(r->fmt); uint64_t off;
        if (vkc_ring_alloc((uint64_t)r->w * r->h * bpp, 16, &off)) {
            VkImageMemoryBarrier b; vkc_fill_image_barrier(b, r->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            vkCmdPipelineBarrier(sl.cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
            VkBufferImageCopy rg{}; rg.bufferOffset = off; rg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; rg.imageExtent = { r->w, r->h, 1 };
            vkCmdCopyImageToBuffer(sl.cb, r->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, V.ring, 1, &rg);
            vkc_fill_image_barrier(b, r->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
            vkCmdPipelineBarrier(sl.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
            S.wb.push_back({ off, r->w, r->h, r->vw, r->vh, r->vstride, r->gfmt, r->key, r->fmt, r->sy });
        }
    }
    /* auto-exposure: the game reads the previous frame's luminance block (32x16 at (512,320) of the 768x384 U2U10U10U10 bloom/exposure atlas) on the CPU (FUN_8115e4a4);
     * without this copy the guest sees zeros, the exposure stays at its start value (x5) and bright areas wash out to white. Only that rect (plus margin: 96x96 px around it, the exact rows are not certain) is copied. GXM_EXPOSURE_WB=0 disables. */
    if (final_scene && S.col->fmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32) { static int once; if (once++ < 6) GXM_LOGI("expo-wb candidate: %ux%u (vita %ux%u) gtype %u sx %.2f sy %.2f wb_mode %d", S.col->w, S.col->h, S.col->vw, S.col->vh, S.col->gtype, S.col->sx, S.col->sy, wb_mode()); }
    { static int dbg = 0; if (final_scene && getenv("GXM_EXPO_DBG") && dbg < 40 && (uint64_t)S.col->vw * S.col->vh <= 400000 && !S.col->is_display) { dbg++; GXM_LOGI("expo-dbg: target vw %u vh %u w %u h %u fmt %d gtype %u sx %.2f sy %.2f key %08x", S.col->vw, S.col->vh, S.col->w, S.col->h, (int)S.col->fmt, S.col->gtype, S.col->sx, S.col->sy, S.col->key); } }
    if (final_scene && !wb_mode() && g_expo_wb && S.col->fmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32 && S.col->gtype == 0 && S.col->vw == 768 && S.col->vh == 384 && S.col->sx == S.col->sy) {
        RImg *r = S.col; static uint32_t rx = 480, ry = 256, rw = 96, rh = 96; static bool rinit; if (!rinit) { rinit = true; if (const char *e = getenv("GXM_EXPO_RECT")) sscanf(e, "%u,%u,%u,%u", &rx, &ry, &rw, &rh); } float sc = r->sx;
        uint32_t ox = (uint32_t)(rx * sc), oy = (uint32_t)(ry * sc), ex = std::min<uint32_t>((uint32_t)((rx + rw) * sc + 0.999f), r->w), ey = std::min<uint32_t>((uint32_t)((ry + rh) * sc + 0.999f), r->h);
        uint64_t off;
        if (ex > ox && ey > oy && vkc_ring_alloc((uint64_t)(ex - ox) * (ey - oy) * 4, 16, &off)) {
            VkImageMemoryBarrier b; vkc_fill_image_barrier(b, r->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            vkCmdPipelineBarrier(sl.cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
            VkBufferImageCopy rg{}; rg.bufferOffset = off; rg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; rg.imageOffset = { (int32_t)ox, (int32_t)oy, 0 }; rg.imageExtent = { ex - ox, ey - oy, 1 };
            vkCmdCopyImageToBuffer(sl.cb, r->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, V.ring, 1, &rg);
            vkc_fill_image_barrier(b, r->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
            vkCmdPipelineBarrier(sl.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
            WbJob wj{ off, ex - ox, ey - oy, r->vw, r->vh, r->vstride, r->gfmt, r->key, r->fmt, sc }; wj.rx = rx; wj.ry = ry; wj.rw = rw; wj.rh = rh; S.wb.push_back(wj);
        }
    }
    S.col->rendered_frame = V.frame;
    if (g_ub_late) {
        for (auto &u : S.ub_recs) { g_prof.ub_checked++; uint8_t *dst = V.ring_ptr + (u.off % RING_BYTES); if (memcmp(dst, H(u.gp), u.bytes) != 0) { (u.def ? g_prof.ub_late_def : g_prof.ub_late)++; if (g_ub_late >= 2) memcpy(dst, H(u.gp), u.bytes); } }
    }
    S.ub_recs.clear();
    std::vector<SyncObj *> syncs;
    uint64_t ser = vkc_submit_slot(std::move(notifs), std::move(syncs), !final_scene);
    if (final_scene) {
        S.col->valid = true; if (S.dep) S.dep->valid = S.dstore;
        if (S.fsync) S.fsync->gpu_serial = ser;
        if (S.vsync) S.vsync->gpu_serial = ser;
    }
}

static bool is_display_target();
void vk_end_scene(Ctx &c, const Notif &vn, const Notif &fn) {
    std::lock_guard<std::recursive_mutex> lk(g_be_mu);
    if (S.active && g_wide_aspect > 0.0f && S.sx != S.scale && is_display_target()) g_wide_ui_full = (S.tm_seen && !S.cap_seen && !wide_ui_screen()) ? 1 : 0;   /* touch mapping: 3D screen vs centred-16:9 UI screen */
    if (!S.active) return; uint64_t t0 = rt_time_us(); struct E { uint64_t t0; ~E() { g_prof.end_us += rt_time_us() - t0; } } eg{ t0 };
    std::vector<Notification> n;
    if (vn.address) n.push_back({ vn.address, vn.value });
    if (fn.address) n.push_back({ fn.address, fn.value });
    end_pass_and_submit(std::move(n), true);
    S.active = false; c.in_scene = false;
   
}

void vk_midscene_flush(Ctx &c, const Notif &vn) {
    std::lock_guard<std::recursive_mutex> lk(g_be_mu);
    (void)c;
    if (!S.active) return;
    std::vector<Notification> n; if (vn.address) n.push_back({ vn.address, vn.value });
    end_pass_and_submit(std::move(n), false);
    S.col->valid = true; if (S.dep) S.dep->valid = true;
    vkc_acquire_slot();
    begin_pass(true);
}

static void split_scene(const Scene::Rc *area = nullptr) {
    g_prof.split++;
    if (V.mali_diag && S.dep) {
        g_prof.mali.split_depth.fetch_add(1, std::memory_order_relaxed);
        if (!S.dstore) g_prof.mali.split_depth_discard.fetch_add(1, std::memory_order_relaxed);
    }
    GXM_LOGD("scene split");
    end_pass_and_submit({}, false);
    S.col->valid = true; if (S.dep) S.dep->valid = true;
    vkc_acquire_slot();
    begin_pass(true, area);
}

/* ================================================================================================ */
/* samplers + textures                                                                               */
/* ================================================================================================ */
static VkSamplerAddressMode addr_mode(uint32_t m) {
    switch (m) {
    case 0: case 4: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 1: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 3: return V.have_mirror_clamp ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 5: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}
static VkSampler get_sampler(const TexInfo &t, uint32_t levels, bool linear_ok) {
    int bias = (int)lroundf(t.lod_bias * 8.0f) + 64; if (bias < 0) bias = 0; if (bias > 255) bias = 255;
    uint64_t key = (uint64_t)(t.minf & 1) | ((uint64_t)(t.magf & 1) << 1) | ((uint64_t)(t.mipf & 1) << 2) | ((uint64_t)t.u << 3) | ((uint64_t)t.v << 6) | ((uint64_t)bias << 9)
                   | ((uint64_t)((uint32_t)t.lod_min & 15) << 17) | ((uint64_t)(levels & 15) << 21) | ((uint64_t)linear_ok << 25);
    auto it = s_samplers.find(key); if (it != s_samplers.end()) return it->second;
    VkSamplerCreateInfo si{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    si.minFilter = ((t.minf & 1) && linear_ok) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST; si.magFilter = ((t.magf & 1) && linear_ok) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = (t.mipf && linear_ok) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = addr_mode(t.u); si.addressModeV = addr_mode(t.v); si.addressModeW = addr_mode(t.v);
    si.mipLodBias = std::min((float)(bias - 64) / 8.0f, V.props.limits.maxSamplerLodBias);
    si.minLod = t.mipf ? std::min(t.lod_min, (float)(levels > 0 ? levels - 1 : 0)) : 0.0f; si.maxLod = (t.mipf && levels > 1) ? (float)(levels - 1) : 0.0f;
    if (!t.mipf) si.minLod = si.maxLod = 0.0f;
    si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    VkSampler s = VK_NULL_HANDLE; VKCHK(vkCreateSampler(V.dev, &si, nullptr, &s));
    s_samplers[key] = s; return s;
}

static uint64_t tex_key(const TexInfo &t) {
    uint32_t w0 = t.cw[0] & ((t.type == GXM_TT_LINEAR_STRIDED) ? 0xFFFFFFFFu : (0x1Eu << 16 | 3u << 27 | 1u << 31));
    uint32_t k[4] = { w0, t.cw[1], t.cw[2], t.cw[3] & 0x7FFFFFFFu };
    return fnv(k, sizeof k);
}

static void evict_textures(uint32_t need_bytes) {
    if (V.tex_bytes + need_bytes <= V.tex_budget) return;
    std::vector<std::pair<uint64_t, uint64_t>> order;   /* (last_use, key) */
    for (auto &kv : V.textures) order.push_back({ kv.second->last_use, kv.first });
    std::sort(order.begin(), order.end());
    for (auto &o : order) {
        if (V.tex_bytes + need_bytes <= V.tex_budget * 9 / 10) break;
        TexEntry *e = V.textures[o.second];
        if (e->last_use == S.scene_id) continue;
        vkc_retire_image(e->img, e->view, e->view_cube, e->mem, VK_NULL_HANDLE, VK_NULL_HANDLE);
        V.tex_bytes -= e->bytes; delete e; V.textures.erase(o.second);
    }
}

void vk_invalidate_range(uint32_t addr, uint32_t size) {
    if (!V.dev) return;
    std::lock_guard<std::recursive_mutex> lk(g_be_mu);
    uint64_t end = (uint64_t)addr + size;
    for (auto it = V.textures.begin(); it != V.textures.end();) {
        TexEntry *e = it->second;
        if (e->data < end && (uint64_t)e->data + e->size > addr) {
            vkc_retire_image(e->img, e->view, e->view_cube, e->mem, VK_NULL_HANDLE, VK_NULL_HANDLE);
            V.tex_bytes -= e->bytes; delete e; it = V.textures.erase(it);
        } else ++it;
    }
    for (auto it = V.colors.begin(); it != V.colors.end();) {
        RImg *r = it->second;
        if (r != S.col && it->first >= addr && it->first < end) { retire_rimg(r); it = V.colors.erase(it); } else ++it;
    }
}

static std::unordered_set<uint64_t> s_dyn_tex;   /* texture keys whose guest content changed at least once */
static TexEntry *tex_get(const TexInfo &t) {
    uint64_t key = tex_key(t);
    TexEntry *e = nullptr;
    auto it = V.textures.find(key);
    if (it != V.textures.end()) e = it->second;
    if (e && e->epoch != S.scene_id) {
        /* the guest content hash is re-checked once per scene, with back-off: a texture that was unchanged for several checks in a row is trusted for a few presented frames
         * (textures whose content was ever seen to change - dynamic ones - are always checked) */
        if (e->stable >= 3 && V.frame < e->recheck_at) e->epoch = S.scene_id;
        else {
        uint64_t th0 = rt_time_us(); uint64_t h = tex_hash_guest(t); uint64_t thd = rt_time_us() - th0; g_prof.hash_us += thd;
        if (g_ubstat) { static std::atomic<uint64_t> n{0}, us{0}, chg{0}, bytes{0}; n++; us += thd; bytes += e->size; if (h != e->hash) chg++; if ((n % 20000) == 0) GXM_LOGI("texhash: n=%llu us=%llu avg=%.1fus changed=%llu avgBytes=%llu textures=%zu", (unsigned long long)n.load(), (unsigned long long)us.load(), (double)us.load() / n.load(), (unsigned long long)chg.load(), (unsigned long long)(bytes.load() / n.load()), V.textures.size()); }
        if (h == e->hash) { e->epoch = S.scene_id; if (e->stable < 1000) e->stable++; e->recheck_at = V.frame + (s_dyn_tex.count(key) ? 0 : e->stable >= 12 ? 12 : e->stable >= 6 ? 6 : e->stable >= 3 ? 3 : 0); }
        else { s_dyn_tex.insert(key); vkc_retire_image(e->img, e->view, e->view_cube, e->mem, VK_NULL_HANDLE, VK_NULL_HANDLE); V.tex_bytes -= e->bytes; delete e; V.textures.erase(it); e = nullptr; }
        }
    }
    if (e) { e->last_use = S.scene_id; return e->bad ? nullptr : e; }

    uint64_t tt0 = rt_time_us(); struct TT { uint64_t t0; ~TT() { g_prof.tex_us += rt_time_us() - t0; g_prof.texs++; } } ttg{ tt0 };
    TexImage ti;
    e = new TexEntry(); e->data = t.data; e->size = tex_bytes_estimate(t); e->hash = tex_hash_guest(t); e->epoch = S.scene_id; e->last_use = S.scene_id;
    if (!tex_decode(t, ti, vkc_format_ok(VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT))
        || !vkc_format_ok(ti.fmt, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT)) {
        e->bad = true; V.textures[key] = e; return nullptr;
    }
    {   /* debug: GXM_DUMP_TEX=<dir> writes level 0 of every decoded RGBA8 texture as PPM (rgb) + PGM (alpha) */
        static const char *dd = getenv("GXM_DUMP_TEX"); static int cnt = 0;
        static const char *df = getenv("GXM_DUMP_TEX_FMT");   /* optional: only this base format (hex), e.g. 23 = PVRTII 4bpp */
        if (dd && cnt < 1500 && (!df || t.base == (uint32_t)strtoul(df, nullptr, 16)) && (ti.fmt == VK_FORMAT_R8G8B8A8_UNORM || ti.fmt == VK_FORMAT_R8G8B8A8_SRGB)) {
            cnt++; char path[600]; snprintf(path, sizeof path, "%s/tex_b%02x_%08x_%ux%u.ppm", dd, t.base, t.data, ti.lw[0], ti.lh[0]);
            if (FILE *f = fopen(path, "wb")) { fprintf(f, "P6\n%u %u\n255\n", ti.lw[0], ti.lh[0]); for (size_t i = 0; i < (size_t)ti.lw[0] * ti.lh[0]; i++) fwrite(&ti.bytes[ti.offs[0] + i * 4], 1, 3, f); fclose(f); }
            snprintf(path, sizeof path, "%s/tex_b%02x_%08x_%ux%u_a.pgm", dd, t.base, t.data, ti.lw[0], ti.lh[0]);
            if (FILE *f = fopen(path, "wb")) { fprintf(f, "P5\n%u %u\n255\n", ti.lw[0], ti.lh[0]); for (size_t i = 0; i < (size_t)ti.lw[0] * ti.lh[0]; i++) fputc(ti.bytes[ti.offs[0] + i * 4 + 3], f); fclose(f); }
        }
    }
    e->linear_ok = ti.linear_ok && vkc_format_ok(ti.fmt, VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT);
    e->cube = t.cube; e->bytes = (uint32_t)ti.bytes.size();
    evict_textures(e->bytes);
    VkImageCreateInfo ci{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO }; ci.flags = t.cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0; ci.imageType = VK_IMAGE_TYPE_2D; ci.format = ti.fmt;
    ci.extent = { ti.w, ti.h, 1 }; ci.mipLevels = ti.levels; ci.arrayLayers = ti.layers; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(V.dev, &ci, nullptr, &e->img) != VK_SUCCESS) { e->bad = true; V.textures[key] = e; return nullptr; }
    VkMemoryRequirements rq; vkGetImageMemoryRequirements(V.dev, e->img, &rq);
    e->mem = gpu_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false);
    if (!e->mem.mem) { vkDestroyImage(V.dev, e->img, nullptr); e->img = VK_NULL_HANDLE; e->bad = true; V.textures[key] = e; return nullptr; }
    vkBindImageMemory(V.dev, e->img, e->mem.mem, e->mem.off);
    /* staging */
    Slot &sl = V.slots[g_cur_slot];
    VkBuffer stg = VK_NULL_HANDLE; Alloc stg_mem; uint64_t stg_off = 0; VkBuffer src_buf;
    uint8_t *dst = nullptr;
    if (ti.bytes.size() < (uint64_t)RING_BYTES / 4) dst = vkc_ring_alloc(ti.bytes.size(), 16, &stg_off);
    if (dst) src_buf = V.ring;
    else {
        VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO }; bi.size = ti.bytes.size(); bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        VKCHK(vkCreateBuffer(V.dev, &bi, nullptr, &stg)); VkMemoryRequirements br; vkGetBufferMemoryRequirements(V.dev, stg, &br);
        stg_mem = gpu_alloc(br, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0, true);
        vkBindBufferMemory(V.dev, stg, stg_mem.mem, stg_mem.off); dst = stg_mem.mapped; src_buf = stg; stg_off = 0;
        vkd_retire_to_slot(g_cur_slot, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, stg_mem, stg, VK_NULL_HANDLE);
    }
    memcpy(dst, ti.bytes.data(), ti.bytes.size());
    VkImageMemoryBarrier b; vkc_fill_image_barrier(b, e->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, ti.layers, ti.levels);
    vkCmdPipelineBarrier(vkc_ucb(), VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    std::vector<VkBufferImageCopy> regions;
    for (uint32_t f = 0; f < ti.layers; f++)
        for (uint32_t n = 0; n < ti.levels; n++) {
            VkBufferImageCopy r{}; r.bufferOffset = stg_off + ti.offs[f * ti.levels + n]; r.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, n, f, 1 }; r.imageExtent = { ti.lw[n], ti.lh[n], 1 };
            regions.push_back(r);
        }
    vkCmdCopyBufferToImage(vkc_ucb(), src_buf, e->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, (uint32_t)regions.size(), regions.data());
    vkc_fill_image_barrier(b, e->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, ti.layers, ti.levels);
    vkCmdPipelineBarrier(vkc_ucb(), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    e->view = vkc_make_view(e->img, ti.fmt, t.cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, ti.levels, ti.layers, ti.map);
    V.tex_bytes += e->bytes;
    V.textures[key] = e;
    return e;
}

/* depth/stencil buffers sampled as textures: copy the aspect into a color image (once per scene, recorded in the upload command buffer) */
static VkImageView get_depth_tap(RImg *r, int which, uint32_t swz, VkImageLayout *lay) {
    DepthTap &tp = r->taps[which];
    VkFormat fmt = which ? VK_FORMAT_R8_UNORM : (r->fmt == VK_FORMAT_D16_UNORM ? VK_FORMAT_R16_UNORM : VK_FORMAT_R32_SFLOAT);
    uint32_t bpp = which ? 1 : (fmt == VK_FORMAT_R16_UNORM ? 2 : 4);
    if (r == S.dep || !r->valid) return VK_NULL_HANDLE;
    Slot &sl = V.slots[g_cur_slot];
    /* direct sampling of the depth aspect (no copy): the image goes to DEPTH_STENCIL_READ_ONLY_OPTIMAL for the rest of the scene (barrier in the upload command buffer, back to
     * ATTACHMENT_OPTIMAL after the last pass of the scene). Stencil (needs a uint sampler) and formats without sampled-image support keep the copy path. */
    if (!which && g_depth_direct && r->view2 && vkc_format_ok(r->fmt, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
        if (tp.scene != S.scene_id) {
            tp.scene = S.scene_id; S.dsamp.push_back(r); g_prof.tap_direct++;
            const VkImageAspectFlags all = VK_IMAGE_ASPECT_DEPTH_BIT | (r->stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
            VkImageMemoryBarrier b; vkc_fill_image_barrier(b, r->img, all, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            vkCmdPipelineBarrier(vkc_ucb(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        }
        *lay = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL; return r->view2;
    }
    if (!tp.img) {
        VkImageCreateInfo ci{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO }; ci.imageType = VK_IMAGE_TYPE_2D; ci.format = fmt; ci.extent = { r->w, r->h, 1 }; ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL; ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(V.dev, &ci, nullptr, &tp.img) != VK_SUCCESS) { tp.img = VK_NULL_HANDLE; return VK_NULL_HANDLE; }
        VkMemoryRequirements rq; vkGetImageMemoryRequirements(V.dev, tp.img, &rq); tp.mem = gpu_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false);
        if (!tp.mem.mem) { vkDestroyImage(V.dev, tp.img, nullptr); tp.img = VK_NULL_HANDLE; return VK_NULL_HANDLE; }
        vkBindImageMemory(V.dev, tp.img, tp.mem.mem, tp.mem.off); tp.fmt = fmt;
        tp.view = vkc_make_view(tp.img, fmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, bpp == 1 ? tex_map1(swz) : VkComponentMapping{});
    }
    if (tp.scene != S.scene_id) {
        uint64_t off; uint8_t *p = vkc_ring_alloc((uint64_t)r->w * r->h * bpp, 16, &off);
        if (!p) return VK_NULL_HANDLE;
        tp.scene = S.scene_id; g_prof.tap_n++; g_prof.tap_kb += (uint64_t)r->w * r->h * bpp / 1024;
        if (V.mali_diag) g_prof.mali.tap_copies[which].fetch_add(1, std::memory_order_relaxed);
        const VkImageAspectFlags all = VK_IMAGE_ASPECT_DEPTH_BIT | (r->stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0), one = which ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
        const VkAccessFlags aw = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        VkImageMemoryBarrier b[2];
        vkc_fill_image_barrier(b[0], r->img, all, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, aw, VK_ACCESS_TRANSFER_READ_BIT);
        vkc_fill_image_barrier(b[1], tp.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdPipelineBarrier(vkc_ucb(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, b);
        VkBufferImageCopy rg{}; rg.bufferOffset = off; rg.imageSubresource = { one, 0, 0, 1 }; rg.imageExtent = { r->w, r->h, 1 };
        vkCmdCopyImageToBuffer(vkc_ucb(), r->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, V.ring, 1, &rg);
        VkMemoryBarrier mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER }; mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(vkc_ucb(), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        VkBufferImageCopy rg2{}; rg2.bufferOffset = off; rg2.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; rg2.imageExtent = { r->w, r->h, 1 };
        vkCmdCopyBufferToImage(vkc_ucb(), V.ring, tp.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg2);
        vkc_fill_image_barrier(b[0], r->img, all, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        vkc_fill_image_barrier(b[1], tp.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        vkCmdPipelineBarrier(vkc_ucb(), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 2, b);
    }
    return tp.view;
}

struct Bound { VkImageView view; VkSampler samp; uint64_t layout = 0; };   /* layout 0 = SHADER_READ_ONLY_OPTIMAL */

static Bound resolve_tex(const uint32_t cw[4], bool want_cube, bool *used_dummy) {
    Bound b{ V.dummy_view[want_cube ? 1 : 0], V.dummy_samp };
    TexInfo t; tex_parse(cw, t);
    if (g_trace >= 3) TRACE("    tex unit data=0x%08x base=0x%x swz=%u type=0x%x %ux%u mips=%u gamma=%u filt=%u/%u u=%u v=%u", t.data, t.base, t.swz, t.type, t.width, t.height, t.mips, t.gamma, t.minf, t.magf, t.u, t.v);
    if (used_dummy) *used_dummy = true;
    if (!t.data) return b;
    if (t.cube != want_cube) return b;
    uint32_t cx0, cy0; RImg *r = t.cube ? nullptr : find_rt(t.data, &cx0, &cy0);
    if (r) {
        if (g_trace) { static std::unordered_map<uint64_t, int> seen; uint64_t k = ((uint64_t)t.data << 32) ^ (t.base << 8) ^ t.swz ^ ((uint64_t)r->gfmt << 40); if (!seen[k]++) TRACE("RT-as-texture 0x%08x: surface 0x%08x fmt 0x%08x (vk %d) %ux%u sampled as base 0x%x swz %u type 0x%x gamma %u %ux%u crop %u,%u", t.data, r->key, r->gfmt, (int)r->fmt, r->vw, r->vh, t.base, t.swz, t.type, t.gamma, t.width, t.height, cx0, cy0); }
        if (r->valid) {
            r->last_use = S.scene_id;
            if (r != S.col && cx0 == 0 && cy0 == 0 && t.width == r->vw && t.height == r->vh) { if (used_dummy) *used_dummy = false; b.view = (t.gamma && r->view_srgb) ? r->view_srgb : r->view; b.samp = get_sampler(t, 1, true); return b; }
            VkImageView cv = get_crop(r, cx0, cy0, t.width, t.height);
            if (cv) { if (used_dummy) *used_dummy = false; b.view = cv; b.samp = get_sampler(t, 1, true); return b; }
        }
    }
    if (!t.cube) {
        auto di = V.depth_by_addr.find(t.data);
        if (di != V.depth_by_addr.end()) {
            VkImageLayout dlay = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; VkImageView dv = get_depth_tap(di->second.first, di->second.second, t.swz, &dlay);
            if (g_trace) { static std::unordered_map<uint32_t, int> seen; if (!seen[t.data]++) TRACE("depth/stencil-as-texture 0x%08x (%s) base 0x%x swz %u %ux%u -> %s", t.data, di->second.second ? "stencil" : "depth", t.base, t.swz, t.width, t.height, dv ? "copied" : "UNAVAILABLE (not stored/valid)"); }
            if (dv) { if (used_dummy) *used_dummy = false; b.view = dv; b.samp = get_sampler(t, 1, false); b.layout = dlay == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ? 0 : (uint64_t)dlay; return b; }
        }
    }
    TexEntry *e = tex_get(t);
    if (!e) return b;
    if (used_dummy) *used_dummy = false;
    b.view = e->view; b.samp = get_sampler(t, e->cube ? 1 : std::max(1u, t.mips), e->linear_ok);
    if (t.type != GXM_TT_SWIZZLED && t.type != GXM_TT_CUBE && t.type != GXM_TT_SWIZZLED_ARB && t.type != GXM_TT_CUBE_ARB) b.samp = get_sampler(t, 1, e->linear_ok);
    return b;
}

static VkDescriptorSet get_texture_set_slow(Ctx &c, Program *vprog, Program *fprog, bool fetch);
static VkDescriptorSet get_texture_set_q(Ctx &c, Program *vprog, Program *fprog, bool fetch);
static VkDescriptorSet get_texture_set(Ctx &c, Program *vprog, Program *fprog, bool fetch) {
    /* memo of the previous call: nothing relevant changed (no sceGxmSet*Texture since, same programs, same pass) -> same set, no key hashing / map lookup */
    auto &m = c.tmemo; uint64_t att = 0; memcpy(&att, &S.att_view, sizeof S.att_view);
    if (m.set && m.gen == c.tex_gen && m.vp == vprog && m.fp == fprog && m.fetch == (int)fetch && m.pass == S.pass_id && m.att == att) { VkDescriptorSet o; memcpy(&o, &m.set, sizeof o); return o; }
    VkDescriptorSet r = get_texture_set_q(c, vprog, fprog, fetch);
    if (r) { m.vp = vprog; m.fp = fprog; m.fetch = fetch; m.pass = S.pass_id; m.att = att; m.gen = c.tex_gen; m.set = 0; memcpy(&m.set, &r, sizeof r); } else m.set = 0;
    return r;
}
static VkDescriptorSet get_texture_set_q(Ctx &c, Program *vprog, Program *fprog, bool fetch) {
    uint64_t qk = 0xcbf29ce484222325ull;
    {   /* quick key: raw texture control words of the used units + masks + pass identity */
        uint32_t m[4] = { vprog ? vprog->tex_used : 0, fprog ? fprog->tex_used : 0, vprog ? vprog->cube_mask : 0, fprog ? fprog->cube_mask : 0 };
        qk = fnv(m, sizeof m, qk); qk = fnv(&S.pass_id, 8, qk);
        for (int i = 0; i < 16; i++) {
            if (fprog && ((fprog->tex_used >> i) & 1) && c.ftex_set[i]) qk = fnv(c.ftex[i], 16, qk ^ (uint64_t)(i + 1));
            if (vprog && ((vprog->tex_used >> i) & 1) && c.vtex_set[i]) qk = fnv(c.vtex[i], 16, qk ^ (uint64_t)(i + 101));
        }
        if (fetch) qk = fnv(&S.att_view, sizeof(VkImageView), qk ^ 0xFB);
        auto qi = s_dq[g_cur_slot].find(qk); if (qi != s_dq[g_cur_slot].end()) return qi->second;
    }
    VkDescriptorSet res = get_texture_set_slow(c, vprog, fprog, fetch);
    if (res) s_dq[g_cur_slot][qk] = res;
    return res;
}
static VkDescriptorSet get_texture_set_slow(Ctx &c, Program *vprog, Program *fprog, bool fetch) {
    Bound bs[32];
    for (int i = 0; i < 16; i++) {
        bool fc = fprog && ((fprog->cube_mask >> i) & 1), vc = vprog && ((vprog->cube_mask >> i) & 1);
        bool f_used = fprog && ((fprog->tex_used >> i) & 1), v_used = vprog && ((vprog->tex_used >> i) & 1);
        bs[i] = { V.dummy_view[fc ? 1 : 0], V.dummy_samp }; bs[16 + i] = { V.dummy_view[vc ? 1 : 0], V.dummy_samp };
        if (f_used && c.ftex_set[i]) bs[i] = resolve_tex(c.ftex[i], fc, nullptr);
        if (v_used && c.vtex_set[i]) bs[16 + i] = resolve_tex(c.vtex[i], vc, nullptr);
    }
    uint64_t h = fnv(bs, sizeof bs);
    if (fetch) h = fnv(&S.att_view, sizeof(VkImageView), h ^ 0xFB);
    auto &cache = s_desc[g_cur_slot];
    auto it = cache.find(h); if (it != cache.end()) return it->second;
    Slot &sl = V.slots[g_cur_slot];
    VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO }; ai.descriptorPool = sl.dpool; ai.descriptorSetCount = 1; ai.pSetLayouts = &V.dsl1;
    VkDescriptorSet ds = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(V.dev, &ai, &ds) != VK_SUCCESS) return VK_NULL_HANDLE;   /* pool exhausted: caller splits */
    VkDescriptorImageInfo ii[33]; VkWriteDescriptorSet w[33];
    for (int i = 0; i < 32; i++) {
        ii[i] = { bs[i].samp, bs[i].view, bs[i].layout ? (VkImageLayout)bs[i].layout : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        w[i] = VkWriteDescriptorSet{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET }; w[i].dstSet = ds; w[i].dstBinding = (uint32_t)i; w[i].descriptorCount = 1; w[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[i].pImageInfo = &ii[i];
    }
    uint32_t nw = 32;
    if (fetch) {
        ii[32] = { VK_NULL_HANDLE, S.att_view, VK_IMAGE_LAYOUT_GENERAL };
        w[32] = VkWriteDescriptorSet{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET }; w[32].dstSet = ds; w[32].dstBinding = 32; w[32].descriptorCount = 1; w[32].descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT; w[32].pImageInfo = &ii[32];
        nw = 33;
    }
    vkUpdateDescriptorSets(V.dev, nw, w, 0, nullptr);
    cache[h] = ds; return ds;
}

/* ================================================================================================ */
/* pipelines                                                                                         */
/* ================================================================================================ */
static VkFormat vertex_format(uint32_t af, uint32_t comps, uint32_t ptype) {
    bool intin = (ptype == GXM_PT_U32 || ptype == GXM_PT_S32 || ptype == GXM_PT_U16 || ptype == GXM_PT_S16 || ptype == GXM_PT_U8 || ptype == GXM_PT_S8);
    if (comps < 1) comps = 1; if (comps > 4) comps = 4;
    auto pick = [&](VkFormat a, VkFormat b, VkFormat c3, VkFormat d) { return comps == 1 ? a : comps == 2 ? b : comps == 3 ? c3 : d; };
    VkFormat f = VK_FORMAT_UNDEFINED;
    switch (af) {
    case GXM_AF_U8:  f = intin ? pick(VK_FORMAT_R8_UINT, VK_FORMAT_R8G8_UINT, VK_FORMAT_R8G8B8_UINT, VK_FORMAT_R8G8B8A8_UINT) : pick(VK_FORMAT_R8_USCALED, VK_FORMAT_R8G8_USCALED, VK_FORMAT_R8G8B8_USCALED, VK_FORMAT_R8G8B8A8_USCALED); break;
    case GXM_AF_S8:  f = intin ? pick(VK_FORMAT_R8_SINT, VK_FORMAT_R8G8_SINT, VK_FORMAT_R8G8B8_SINT, VK_FORMAT_R8G8B8A8_SINT) : pick(VK_FORMAT_R8_SSCALED, VK_FORMAT_R8G8_SSCALED, VK_FORMAT_R8G8B8_SSCALED, VK_FORMAT_R8G8B8A8_SSCALED); break;
    case GXM_AF_U8N: f = pick(VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8B8_UNORM, VK_FORMAT_R8G8B8A8_UNORM); break;
    case GXM_AF_S8N: f = pick(VK_FORMAT_R8_SNORM, VK_FORMAT_R8G8_SNORM, VK_FORMAT_R8G8B8_SNORM, VK_FORMAT_R8G8B8A8_SNORM); break;
    case GXM_AF_U16: f = intin ? pick(VK_FORMAT_R16_UINT, VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16B16_UINT, VK_FORMAT_R16G16B16A16_UINT) : pick(VK_FORMAT_R16_USCALED, VK_FORMAT_R16G16_USCALED, VK_FORMAT_R16G16B16_USCALED, VK_FORMAT_R16G16B16A16_USCALED); break;
    case GXM_AF_S16: f = intin ? pick(VK_FORMAT_R16_SINT, VK_FORMAT_R16G16_SINT, VK_FORMAT_R16G16B16_SINT, VK_FORMAT_R16G16B16A16_SINT) : pick(VK_FORMAT_R16_SSCALED, VK_FORMAT_R16G16_SSCALED, VK_FORMAT_R16G16B16_SSCALED, VK_FORMAT_R16G16B16A16_SSCALED); break;
    case GXM_AF_U16N: f = pick(VK_FORMAT_R16_UNORM, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16B16_UNORM, VK_FORMAT_R16G16B16A16_UNORM); break;
    case GXM_AF_S16N: f = pick(VK_FORMAT_R16_SNORM, VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16B16_SNORM, VK_FORMAT_R16G16B16A16_SNORM); break;
    case GXM_AF_F16: f = pick(VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16B16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT); break;
    case GXM_AF_F32: f = pick(VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT); break;
    default: f = intin ? pick(VK_FORMAT_R32_UINT, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32A32_UINT) : pick(VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT); break;
    }
    /* vertex-buffer support is optional for 3-component 8/16-bit formats: widen */
    VkFormatProperties p; vkGetPhysicalDeviceFormatProperties(V.phys, f, &p);
    if (!(p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) && comps == 3) f = vertex_format(af, 4, ptype);
    return f;
}

/* UNTYPED attributes carry the raw register contents (PA registers): reinterpret them according to the program's parameter type */
static VkFormat untyped_format(uint32_t ptype, uint32_t comps) {
    if (comps < 1) comps = 1; if (comps > 4) comps = 4;
    auto pick = [&](VkFormat a, VkFormat b, VkFormat c3, VkFormat d) { return comps == 1 ? a : comps == 2 ? b : comps == 3 ? c3 : d; };
    switch (ptype) {
    case GXM_PT_F16: return pick(VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT);
    case GXM_PT_U16: return pick(VK_FORMAT_R16_UINT, VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16B16A16_UINT, VK_FORMAT_R16G16B16A16_UINT);
    case GXM_PT_S16: return pick(VK_FORMAT_R16_SINT, VK_FORMAT_R16G16_SINT, VK_FORMAT_R16G16B16A16_SINT, VK_FORMAT_R16G16B16A16_SINT);
    case GXM_PT_U8:  return pick(VK_FORMAT_R8_UINT, VK_FORMAT_R8G8_UINT, VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R8G8B8A8_UINT);
    case GXM_PT_S8:  return pick(VK_FORMAT_R8_SINT, VK_FORMAT_R8G8_SINT, VK_FORMAT_R8G8B8A8_SINT, VK_FORMAT_R8G8B8A8_SINT);
    case GXM_PT_U32: return pick(VK_FORMAT_R32_UINT, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32A32_UINT);
    case GXM_PT_S32: return pick(VK_FORMAT_R32_SINT, VK_FORMAT_R32G32_SINT, VK_FORMAT_R32G32B32_SINT, VK_FORMAT_R32G32B32A32_SINT);
    default: return pick(VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT);
    }
}

/* exported for the shader patcher: builds the Vulkan vertex input description of a vertex program */
void vk_build_vertex_input(VertexProgram &vp, const uint8_t *attrs_guest_ptr, uint32_t attr_count, const uint8_t *streams_guest_ptr, uint32_t stream_count) {
    vp.binds.clear(); vp.attrs.clear(); vp.stream_count = stream_count;
    for (uint32_t i = 0; i < stream_count && i < GXM_MAX_STREAMS; i++) {
        uint16_t stride, src; memcpy(&stride, streams_guest_ptr + i * 4, 2); memcpy(&src, streams_guest_ptr + i * 4 + 2, 2);
        vp.stream_stride[i] = stride;
        VkVertexInputBindingDescription b{}; b.binding = i; b.stride = stride; b.inputRate = (src & 2) ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX;
        vp.binds.push_back(b);
    }
    for (uint32_t i = 0; i < attr_count; i++) {
        const uint8_t *a = attrs_guest_ptr + i * 8;
        uint16_t stream, off, reg; memcpy(&stream, a, 2); memcpy(&off, a + 2, 2); uint8_t fmt = a[4], comps = a[5]; memcpy(&reg, a + 6, 2);
        const AttrInfo *ai = nullptr;
        for (auto &x : vp.prog->attrs) if (x.resource_index == reg) { ai = &x; break; }
        if (!ai) continue;     /* attribute not used by the program */
        if (stream >= stream_count) continue;
        VkVertexInputAttributeDescription d{}; d.location = ai->location; d.binding = stream; d.offset = off; d.format = vertex_format(fmt, comps, ai->ptype);
        if (fmt == GXM_AF_UNTYPED) d.format = untyped_format(ai->ptype, ai->comps ? ai->comps : comps);
        vp.attrs.push_back(d);
    }
    /* drop bindings without attributes (keeps pipelines small); keep indices */
    std::vector<VkVertexInputBindingDescription> nb;
    for (auto &b : vp.binds) { bool used = false; for (auto &a : vp.attrs) if (a.binding == b.binding) used = true; if (used) nb.push_back(b); }
    vp.binds = nb;
}

static VkBlendFactor bf(uint32_t f) {
    static const VkBlendFactor t[12] = { VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, VK_BLEND_FACTOR_SRC_ALPHA,
        VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
        VK_BLEND_FACTOR_SRC_ALPHA_SATURATE, VK_BLEND_FACTOR_ONE };
    return t[f % 12];
}
static VkBlendOp bo(uint32_t f) {
    static const VkBlendOp t[6] = { VK_BLEND_OP_ADD, VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT, VK_BLEND_OP_MIN, VK_BLEND_OP_MAX };
    return t[f % 6];
}
static VkStencilOp sop(uint32_t o) {
    static const VkStencilOp t[8] = { VK_STENCIL_OP_KEEP, VK_STENCIL_OP_ZERO, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_INCREMENT_AND_CLAMP, VK_STENCIL_OP_DECREMENT_AND_CLAMP, VK_STENCIL_OP_INVERT, VK_STENCIL_OP_INCREMENT_AND_WRAP, VK_STENCIL_OP_DECREMENT_AND_WRAP };
    return t[o & 7];
}
static VkCompareOp cop(uint32_t f) {
    static const VkCompareOp t[8] = { VK_COMPARE_OP_NEVER, VK_COMPARE_OP_LESS, VK_COMPARE_OP_EQUAL, VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_GREATER, VK_COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_ALWAYS };
    return t[f & 7];
}

static VkPipeline get_pipeline(Ctx &c, uint32_t prim, bool fp_on, bool fetch, bool dsb, bool stop_lrz) {
    VertexProgram *vp = c.vp; FragmentProgram *fp = c.fp; Program *vprog = vp->prog;
    const VkShaderModule fmodule = fp_on ? (dsb ? fp->prog->dsb_module : fp->prog->module) : VK_NULL_HANDLE;
    const bool has_depth = S.dep != nullptr;
    VkPrimitiveTopology topo = prim == GXM_PRIM_LINES ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : prim == GXM_PRIM_POINTS ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST :
        prim == GXM_PRIM_TRIANGLE_STRIP ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : prim == GXM_PRIM_TRIANGLE_FAN ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPolygonMode pm = VK_POLYGON_MODE_FILL;
    if (c.poly_front == 0x8000u || c.poly_front == 0x28000u) pm = VK_POLYGON_MODE_LINE; else if (c.poly_front == 0x18000u || c.poly_front == 0x30000u || c.poly_front == 0x10000u || c.poly_front == 0x20000u) pm = VK_POLYGON_MODE_POINT;
    if (!V.have_fill_nonsolid) pm = VK_POLYGON_MODE_FILL;
    VkCullModeFlags cull = c.cull == GXM_CULL_CW ? VK_CULL_MODE_BACK_BIT : c.cull == GXM_CULL_CCW ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_NONE;
    bool dwrite = has_depth && (c.depth_write & GXM_DEPTH_WRITE_DISABLED) == 0;
    uint32_t dfunc = (c.depth_func >> 22) & 7;
    const BlendInfo &bl = fp->blend;
    bool blend_on = fp_on && !fetch && bl.valid && (bl.color_func != 0 || bl.alpha_func != 0);
    uint32_t cmask = fp_on ? (bl.valid ? bl.color_mask : 0xF) : 0;
    uint32_t vk_mask = ((cmask >> 1) & 1) | (((cmask >> 2) & 1) << 1) | (((cmask >> 3) & 1) << 2) | ((cmask & 1) << 3);
    const StencilState &st = c.stencil;
    /* EQUAL with a zero compare mask still always passes, but prevents Turnip's LRZ writes. */
    const VkCompareOp stencil_compare = stop_lrz ? VK_COMPARE_OP_EQUAL : cop((st.func >> 25) & 7);
    const VkStencilOp stencil_fail = stop_lrz ? VK_STENCIL_OP_KEEP : sop(st.fail);
    PipeKey k; memset(&k, 0, sizeof k);
    k.w[0] = (uint64_t)(uintptr_t)vprog->module; k.w[1] = (uint64_t)(uintptr_t)fmodule; k.w[2] = vp->id;
    k.w[3] = (uint64_t)S.cfmt | ((uint64_t)(has_depth ? S.dfmt : 0) << 16) | ((uint64_t)S.has_stencil << 32);
    k.w[4] = (uint64_t)topo | ((uint64_t)pm << 8) | ((uint64_t)cull << 12) | ((uint64_t)dfunc << 16) | ((uint64_t)dwrite << 20) | ((uint64_t)has_depth << 21);
    k.w[5] = (uint64_t)stencil_compare | ((uint64_t)stencil_fail << 3) | ((uint64_t)(st.zfail & 7) << 6) | ((uint64_t)(st.zpass & 7) << 9);
    k.w[6] = (uint64_t)blend_on | ((uint64_t)bl.color_func << 1) | ((uint64_t)bl.alpha_func << 4) | ((uint64_t)bl.color_src << 7) | ((uint64_t)bl.color_dst << 11) | ((uint64_t)bl.alpha_src << 15) | ((uint64_t)bl.alpha_dst << 19) | ((uint64_t)vk_mask << 23) | ((uint64_t)fetch << 31) | ((uint64_t)S.fbf << 32) | ((uint64_t)dsb << 33);
    if (g_pipe_async || !s_pending.empty()) {   /* collect pipelines finished by the worker thread */
        std::vector<PipeJob *> done; { std::lock_guard<std::mutex> lk(s_pj_mu); done.swap(s_pj_ready); }
        for (PipeJob *j : done) { s_pipes[j->key] = j->result; s_pending.erase(j->key); g_prof.pipes++; V.pipe_count++; delete j; }
        if (s_pending.count(k)) {
            if (V.mali_diag) g_prof.mali.async_skipped.fetch_add(1, std::memory_order_relaxed);
            return VK_NULL_HANDLE;
        }
    }
    static PipeKey s_lastk; static VkPipeline s_lastp = VK_NULL_HANDLE;   /* consecutive draws often share the whole pipeline state: one 80-byte compare instead of hash + map lookup */
    if (s_lastp && memcmp(&s_lastk, &k, sizeof k) == 0) return s_lastp;
    auto it = s_pipes.find(k); if (it != s_pipes.end()) { if (it->second) { s_lastk = k; s_lastp = it->second; } return it->second; }
    uint64_t pt0 = rt_time_us();

    VkPipelineShaderStageCreateInfo stg[2]{}; uint32_t ns = 0;
    stg[ns].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; stg[ns].stage = VK_SHADER_STAGE_VERTEX_BIT; stg[ns].module = vprog->module; stg[ns].pName = "main"; ns++;
    if (fp_on) { stg[ns].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; stg[ns].stage = VK_SHADER_STAGE_FRAGMENT_BIT; stg[ns].module = fmodule; stg[ns].pName = "main"; ns++; }
    VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO }; vi.vertexBindingDescriptionCount = (uint32_t)vp->binds.size(); vi.pVertexBindingDescriptions = vp->binds.data();
    vi.vertexAttributeDescriptionCount = (uint32_t)vp->attrs.size(); vi.pVertexAttributeDescriptions = vp->attrs.data();
    VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO }; ia.topology = topo;
    VkPipelineViewportStateCreateInfo vs{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO }; vs.viewportCount = 1; vs.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO }; rs.polygonMode = pm; rs.cullMode = cull; rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.depthBiasEnable = VK_TRUE; rs.lineWidth = 1.0f;
    { static int dc = getenv("GXM_DEPTH_CLAMP") ? atoi(getenv("GXM_DEPTH_CLAMP")) : 0; if (dc && V.feats.depthClamp) rs.depthClampEnable = VK_TRUE; }   /* experiment: Vita does not clip against the far plane */
    VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO }; ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{ VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    ds.depthTestEnable = has_depth ? VK_TRUE : VK_FALSE; ds.depthWriteEnable = dwrite ? VK_TRUE : VK_FALSE; ds.depthCompareOp = cop(dfunc);
    if (has_depth && S.has_stencil) {
        ds.stencilTestEnable = VK_TRUE;
        VkStencilOpState so{}; so.failOp = stencil_fail; so.depthFailOp = sop(st.zfail); so.passOp = sop(st.zpass); so.compareOp = stencil_compare;
        ds.front = ds.back = so;
    }
    VkPipelineColorBlendAttachmentState ba{}; ba.colorWriteMask = vk_mask;
    if (dsb) {
        ba.blendEnable = VK_TRUE;
        ba.srcColorBlendFactor = ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        ba.dstColorBlendFactor = VK_BLEND_FACTOR_SRC1_COLOR;
        ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_SRC1_ALPHA;
        ba.colorBlendOp = ba.alphaBlendOp = VK_BLEND_OP_ADD;
    } else if (blend_on) {
        ba.blendEnable = VK_TRUE;
        bool cf = bl.color_func != 0, af = bl.alpha_func != 0;
        ba.srcColorBlendFactor = cf ? bf(bl.color_src) : VK_BLEND_FACTOR_ONE; ba.dstColorBlendFactor = cf ? bf(bl.color_dst) : VK_BLEND_FACTOR_ZERO; ba.colorBlendOp = cf ? bo(bl.color_func) : VK_BLEND_OP_ADD;
        ba.srcAlphaBlendFactor = af ? bf(bl.alpha_src) : VK_BLEND_FACTOR_ONE; ba.dstAlphaBlendFactor = af ? bf(bl.alpha_dst) : VK_BLEND_FACTOR_ZERO; ba.alphaBlendOp = af ? bo(bl.alpha_func) : VK_BLEND_OP_ADD;
    }
    VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO }; cb.attachmentCount = 1; cb.pAttachments = &ba;
    if (fetch && !dsb && (V.fbf_mode & FBF_RASTER_ORDER)) cb.flags = VK_PIPELINE_COLOR_BLEND_STATE_CREATE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_BIT_EXT;
    VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE };
    VkPipelineDynamicStateCreateInfo dy{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO }; dy.dynamicStateCount = 6; dy.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gi{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO }; gi.stageCount = ns; gi.pStages = stg; gi.pVertexInputState = &vi; gi.pInputAssemblyState = &ia; gi.pViewportState = &vs;
    gi.pRasterizationState = &rs; gi.pMultisampleState = &ms; gi.pDepthStencilState = &ds; gi.pColorBlendState = &cb; gi.pDynamicState = &dy; gi.layout = V.pl; gi.renderPass = S.rp; gi.subpass = 0;
    if (g_pipe_async && !dsb) {
        PipeJob *job = new PipeJob(); job->key = k; memcpy(job->stg, stg, sizeof stg); job->binds = vp->binds; job->attrs = vp->attrs;
        job->vi = vi; job->vi.pVertexBindingDescriptions = job->binds.data(); job->vi.pVertexAttributeDescriptions = job->attrs.data();
        job->ia = ia; job->vs = vs; job->rs = rs; job->ms = ms; job->ds = ds; job->ba = ba; job->cb = cb; job->cb.pAttachments = &job->ba;
        memcpy(job->dyn, dyn, sizeof dyn); job->dy = dy; job->dy.pDynamicStates = job->dyn;
        job->gi = gi; job->gi.pStages = job->stg; job->gi.pVertexInputState = &job->vi; job->gi.pInputAssemblyState = &job->ia; job->gi.pViewportState = &job->vs; job->gi.pRasterizationState = &job->rs;
        job->gi.pMultisampleState = &job->ms; job->gi.pDepthStencilState = &job->ds; job->gi.pColorBlendState = &job->cb; job->gi.pDynamicState = &job->dy;
        s_pending.insert(k);
        { std::lock_guard<std::mutex> lk(s_pj_mu); s_pj_queue.push_back(job); if (!s_pj_thread) s_pj_thread = new std::thread([] {
            for (;;) {
                PipeJob *j; { std::unique_lock<std::mutex> lk(s_pj_mu); s_pj_cv.wait(lk, [] { return !s_pj_queue.empty(); }); j = s_pj_queue.front(); s_pj_queue.pop_front(); }
                uint64_t t0 = rt_time_us();
                VkResult r = vkCreateGraphicsPipelines(V.dev, V.pcache, 1, &j->gi, nullptr, &j->result);
                if (r != VK_SUCCESS) { GXM_LOGE("vkCreateGraphicsPipelines (async) failed %d", (int)r); j->result = VK_NULL_HANDLE; }
                g_prof.pipe_us += rt_time_us() - t0;
                std::lock_guard<std::mutex> lk(s_pj_mu); s_pj_ready.push_back(j);
            } }); }
        s_pj_cv.notify_one();
        if (V.mali_diag) g_prof.mali.async_skipped.fetch_add(1, std::memory_order_relaxed);
        return VK_NULL_HANDLE;
    }
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = vkCreateGraphicsPipelines(V.dev, V.pcache, 1, &gi, nullptr, &p);
    if (r != VK_SUCCESS) {
        GXM_LOGE("vkCreateGraphicsPipelines%s failed %d", dsb ? " (dual-source)" : "", (int)r);
        if (p) vkDestroyPipeline(V.dev, p, nullptr);
        p = VK_NULL_HANDLE;
    }
    s_pipes[k] = p; uint64_t dt = rt_time_us() - pt0; g_prof.pipe_us += dt; g_prof.pipes++; V.pipe_count++;
    if (!dsb && g_pipe_async_mode < 0) {   /* automatic: switch to background compilation when compiles are slow on this device */
        double ms_ = dt / 1000.0; g_pipe_ema_ms = g_pipe_samples++ ? g_pipe_ema_ms * 0.8 + ms_ * 0.2 : ms_;
        if (g_pipe_samples >= 10 && g_pipe_ema_ms > 70.0) { g_pipe_async = true; GXM_LOGI("pipeline compiles are slow (avg %.0f ms): switching to asynchronous pipeline creation", g_pipe_ema_ms); }
    }
    if (s_pipes.size() % 64 == 0) GXM_LOGI("%u pipelines", (unsigned)s_pipes.size());
    return p;
}

/* ================================================================================================ */
/* draw                                                                                              */
/* ================================================================================================ */
extern "C" bool mem_is_committed(uint32_t addr) __attribute__((weak));
static uint32_t readable_bytes(uint32_t gp, uint32_t want) {   /* clamp to committed guest pages when the core can tell */
    if (!mem_is_committed) return want;
    uint32_t n = 0;
    while (n < want) { uint32_t a = gp + n, nx = (a & ~0xFFFu) + 0x1000u; if (!mem_is_committed(a)) break; n += nx - a; }
    return std::min(n, want);
}
static bool ub_slot_for(uint32_t i, int *slot) {
    if (i == GXM_DEFAULT_UB) { *slot = 7; return true; }
    if (i < 7) { *slot = (int)i; return true; }
    return false;
}

static int vk_draw_impl(Ctx &c, uint32_t prim, uint32_t idxfmt, uint32_t index_data, uint32_t count);
/* Work that only reads guest memory (index range scan, uniform buffer sizes + content hashes) is done BEFORE taking the backend lock: it is ~70 % of the CPU time of a draw
 * and used to serialise DrawThread against Gfx::VisibilityTestThread. */
/* Per (stage, slot) CPU-side shadow of the last uniform buffer copied into the ring: an unchanged buffer is recognised by a memcmp against the shadow (early-out on the first
 * difference, no hashing, one read of guest memory) instead of hashing the whole container every draw. Invariant: while S.ub[st][slot] is valid, the shadow holds its bytes. */
struct UbShadow { uint8_t *p = nullptr; uint32_t cap = 0; };
static thread_local UbShadow g_sh[2][8];
struct PreUb { uint32_t gp = 0, bytes = 0; bool hit = false; };
struct PreDraw { uint32_t mn = 0, mx = 0; PreUb ub[2][8]; };
static thread_local PreDraw PRE;
static void predraw(Ctx &c, uint32_t idxfmt, uint32_t index_data, uint32_t count) {
    uint64_t tp_start = g_ubstat ? rt_time_us() : 0;
    for (auto &r : PRE.ub) for (auto &u : r) u.gp = 0;
    if (!c.vp || !c.fp || !count || !index_data) return;
    {   /* index range */
        const uint8_t *ip = H(index_data); uint32_t mn = ~0u, mx = 0;
        if (idxfmt == GXM_INDEX_U32) { for (uint32_t i = 0; i < count; i++) { uint32_t v; memcpy(&v, ip + i * 4, 4); mn = std::min(mn, v); mx = std::max(mx, v); } }
        else { uint32_t m0 = ~0u, m1 = 0; for (uint32_t i = 0; i < count; i++) { uint16_t v; memcpy(&v, ip + i * 2, 2); m0 = std::min<uint32_t>(m0, v); m1 = std::max<uint32_t>(m1, v); } mn = m0; mx = m1; }
        PRE.mn = mn; PRE.mx = mx;
    }
    uint64_t tsc = g_ubstat ? rt_time_us() : 0; static std::atomic<uint64_t> scan_us{0}, scan_n{0}, scan_cnt{0};
    if (g_ubstat) { scan_us += tsc - tp_start; scan_n++; scan_cnt += count; if ((scan_n % 200000) == 0) GXM_LOGI("prestat: idx scan avg %.2fus, avg count %.0f", (double)scan_us / scan_n, (double)scan_cnt / scan_n); }
    Program *progs[2] = { c.vp->prog, c.fp_enable ? c.fp->prog : nullptr };
    for (int st = 0; st < 2; st++) {
        Program *pr = progs[st]; if (!pr) continue;
        for (uint32_t i = 0; i < GXM_MAX_UB; i++) {
            int slot; if (!ub_slot_for(i, &slot)) continue;
            uint32_t gp = c.ub[st][i]; if (!gp) continue;
            if (pr->ub_json && i != GXM_DEFAULT_UB && !(pr->ub_listed & (1u << i)) && !g_no_ub_extent) continue;   /* bound by the game but never read by this shader (not in its JSON): no copy, no compare */
            uint32_t words = i == GXM_DEFAULT_UB ? pr->default_words : (pr->ub_words[i] ? pr->ub_words[i] : pr->ub_mem_words[i] ? pr->ub_mem_words[i] : 4096);   /* memory-read buffers (skinning palettes) have no container: shaders use up to 4096 words */
            if (!words) continue;
            if (pr->ub_used[i] && pr->ub_used[i] < words && !g_no_ub_extent) words = pr->ub_used[i];   /* only the constant-indexed extent the shader actually reads (SPIR-V analysis) */
            uint32_t bytes = std::min(words * 4u, 65536u);
            if (!pr->ub_words[i] && i != GXM_DEFAULT_UB) bytes = readable_bytes(gp, bytes);
            PreUb &u = PRE.ub[st][slot]; u.gp = gp; u.bytes = bytes; if (g_ubstat) g_prof.ub_bytes += bytes;
            const UbCache &uc = S.ub[st][slot]; const UbShadow &sh = g_sh[st][slot];
            u.hit = uc.off != ~0ull && uc.ptr == gp && uc.size >= bytes && sh.cap >= bytes && memcmp(sh.p, H(gp), bytes) == 0;
        }
    }
}
/* Draw-path profile counters are sampled (every 4th draw, scaled by 4): ~11 clock reads per draw were ~7 % of a phone draw. */
static thread_local bool t_ps = false; static thread_local uint32_t t_pc = 0;
static inline uint64_t pnow() { return t_ps ? rt_time_us() : 0; }
static inline uint64_t pd(uint64_t a, uint64_t b) { return t_ps ? (b - a) * 4 : 0; }
int vk_draw(Ctx &c, uint32_t prim, uint32_t idxfmt, uint32_t index_data, uint32_t count) {
    t_ps = ((++t_pc) & 3) == 0 || g_ubstat;
    uint64_t tp0 = pnow(); predraw(c, idxfmt, index_data, count); { uint64_t d = pd(tp0, pnow()); g_prof.s_ubvb += d; g_prof.draw_us += d; g_prof.pre_us += d; }
    std::lock_guard<std::recursive_mutex> lk(g_be_mu);
    uint64_t t0 = pnow(); int r = vk_draw_impl(c, prim, idxfmt, index_data, count); g_prof.draw_us += pd(t0, pnow());
    if (S.active && c.vis_enable && c.vis_buffer && S.vis_cur != (int)c.vis_index) {
        /* the test draw was skipped (pipeline still compiling, missing shader, ring exhaustion, ...): report 'visible' instead of leaving the buffer entry untouched (stale/zero = culled = pop-in) */
        S.vis.insert(S.vis.begin(), SubmitRec::VisRec{ ~0u, c.vis_index, c.vis_op, false }); S.vis_buf = c.vis_buffer; S.vis_stride = c.vis_stride; g_prof.vis_q++; g_prof.vis_over++;
    }
    if (g_ubstat && (g_prof.draws.load() % 100000) == 0) for (int st = 0; st < 2; st++) for (int sl = 0; sl < 8; sl++) if (g_ubs[st][sl].n) GXM_LOGI("ubstat %s slot%d: n=%llu miss=%llu avgB=%llu missavgB=%llu", st ? "F" : "V", sl, (unsigned long long)g_ubs[st][sl].n.load(), (unsigned long long)g_ubs[st][sl].miss.load(), (unsigned long long)(g_ubs[st][sl].bytes / g_ubs[st][sl].n), (unsigned long long)(g_ubs[st][sl].mbytes / std::max<uint64_t>(1, g_ubs[st][sl].miss)));
    return r;
}
/* ---- widescreen: per-draw x mapping on a widened target ----
 * 3D draws and the full-screen composite (tone map, fades, pause-capture blit) map the guest's 720 columns over the whole widened image; the 2D HUD / menus / movies / comic panels
 * (a small set of vertex programs, see widescreen_plan.md 1.3) are drawn into the centred 16:9 region with square pixels, so nothing is stretched. */
struct XMap { float off, sc; bool hud; bool wing = false; float wf = 1.0f; float ysc = 0.0f, yoff = 0.0f; };   /* ysc == 0: stock y scale (S.scale), no y offset; narrow aspects: uniform HUD scale + vertical centring */   /* wing: world marker that leaves the centred 16:9 box (see draw_xmap); wf = box width / target width */
static const uint64_t VS_TONEMAP = 0xe5aa3cdf922652a1ull, VS_PASS2D = 0xe6320a8bffb45df9ull, VS_SOLID2D = 0x4c70da01ff8c06e5ull, VS_COMIC_MASK = 0xccee2e954eaa0443ull,
                      VS_UI = 0x3c6cd0628bed6aabull, VS_UI_SKIN = 0xb7be69ad6e4de3c0ull, VS_PRIM = 0x79b3e2da7bfaadb3ull;
static const bool g_wide_noanchor = getenv("GR_HUD_CENTER") != nullptr;   /* debug/option: keep every HUD piece centred */
static const bool g_wide_wingtest = getenv("GR_HUD_WINGTEST") != nullptr;   /* debug: route every measurable HUD piece through the wing path (must look identical to the centred box path) */
static const bool g_wide_nowing = getenv("GR_HUD_NOWING") != nullptr;   /* debug: do not render HUD pieces that leave the 16:9 box (world markers) into the wings */
static const uint64_t FS_SOLID = 0x3f03aeec18dc9d27ull;
/* GXM_WIDE_TRACE=<seconds>: log widescreen draw classification after that many seconds (log clock) */
static bool wide_trace_on() { static const char *e = getenv("GXM_WIDE_TRACE"); return e && rt_time_us() / 1000000.0 >= atof(e); }
/* HUD scale: the guest 720x408 HUD box is S.scale host pixels per pixel (wider-than-16:9 targets: centred in the wings); narrower than 16:9 the box is scaled uniformly to the target width and centred vertically */
static float hud_scale() { return vkc_aspect_narrow() ? (float)S.col->w / (float)S.vw : S.scale; }
static float hud_off() { return floorf(((float)S.col->w - ceilf(S.vw * hud_scale())) * 0.5f); }
static float hud_yoff() { return vkc_aspect_narrow() ? floorf(((float)S.col->h - ceilf(S.vh * hud_scale())) * 0.5f) : 0.0f; }
static bool is_display_target() { return S.col->is_display || S.cd.data == 0x70000000u || S.cd.data == 0x70140000u || S.cd.data == 0x70280000u; }
static const uint64_t VS_COMPOSITE = 0x38573302be6c4956ull;   /* i_f4PositionTexcoord full-screen post-process quad */
/* Everything drawn on the display target is HUD (16:9, native aspect, not stretched) except the full-screen 3D composite / post-process, flat-colour fades and the blit of a captured frame. */
static bool is_hud_draw(const Ctx &c, Program *vprog, Program *fprog, bool fp_on) {
    if (!is_display_target()) return false;
    if (vprog->hash == VS_TONEMAP) { S.tm_seen = true; return false; }
    if (vprog->hash == VS_COMPOSITE) return false;
    if (fp_on && fprog->hash == FS_SOLID) return false;   /* flat colour quads (screen fades, wipes) must cover the whole screen */
    if (fp_on) {   /* the blit of a (widened) captured frame is a full-screen image; sprites, fonts, movie frames are HUD */
        for (int i = 0; i < 16; i++) {
            if (!((fprog->tex_used >> i) & 1) || !c.ftex_set[i]) continue;
            TexInfo t; tex_parse(c.ftex[i], t); uint32_t a, b;
            if (t.data && !t.cube) { RImg *r = find_rt(t.data, &a, &b); if (r && r != S.col && r->sx != r->sy) { S.cap_seen = true; g_cap_t = wide_now(); return false; } }
        }
    }
    return true;
}
/* Edge anchoring (gameplay HUD only): -1 / 0 / +1 = the draw's quad(s) sit in the left / middle / right part of the 16:9 HUD, estimated from the vertex positions
 * (pass-through 2D VS: NDC x directly; UI VS: through its MVP matrix). Rigid per-draw translation, so nothing is distorted. */
static bool quad_extent(const Ctx &c, VertexProgram *vp, Program *vprog, uint32_t idxfmt, uint32_t index_data, uint32_t count, float *xmin_o, float *xmax_o, float *ymin_o = nullptr, float *ymax_o = nullptr) {
    if (vprog->hash != VS_UI && vprog->hash != VS_PASS2D && vprog->hash != VS_UI_SKIN && vprog->hash != VS_PRIM) return false;
    if (count == 0 || count > 8192 || !index_data) return false;
    const bool skin = vprog->hash == VS_UI_SKIN;
    uint32_t loc = ~0u, loc_si = ~0u, loc_sw = ~0u; for (auto &a : vprog->attrs) { if ((a.name == "i_f3Position" || a.name == "i_position")) loc = a.location; else if (a.name == "i_f4SkinIndices") loc_si = a.location; else if (a.name == "i_f4SkinWeight") loc_sw = a.location; }
    const VkVertexInputAttributeDescription *at = nullptr, *at_si = nullptr, *at_sw = nullptr; for (auto &a : vp->attrs) { if (a.location == loc) at = &a; if (a.location == loc_si) at_si = &a; if (a.location == loc_sw) at_sw = &a; }
    if (!at || at->format != VK_FORMAT_R32G32B32_SFLOAT) { if (!at || at->format != VK_FORMAT_R32G32B32A32_SFLOAT) return false; }
    auto stride_of = [&](const VkVertexInputAttributeDescription *a) { uint32_t st = 0; for (auto &b : vp->binds) if (b.binding == a->binding) st = b.stride; return st; };
    uint32_t stride = stride_of(at);
    uint32_t sp = c.streams[at->binding]; if (!stride || !sp) return false;
    /* skinned HUD (VS_UI_SKIN): clip = (x*R0 + y*R1 + z*R2 + R3) * MVP with Rk = sum_i w_i * row k of bone matrix idx_i (4x4, 64 bytes each, vertex UB slot 1); the bone matrices carry the widget's real position */
    uint32_t sps = 0, spw = 0, strs = 0, strw = 0; uint32_t bone_ub = 0;
    if (skin) {
        if (wide_trace_on()) { static int n = 0; if (n++ < 6) GXM_LOGI("skin ext: si=%p fmt %d sw=%p fmt %d pos fmt %d ub1=0x%x", (void *)at_si, at_si ? (int)at_si->format : -1, (void *)at_sw, at_sw ? (int)at_sw->format : -1, (int)at->format, c.ub[0][1]); }
        if (!at_si || !at_sw || (at_si->format != VK_FORMAT_R32G32B32A32_SFLOAT && at_si->format != VK_FORMAT_R8G8B8A8_USCALED) || at_sw->format != VK_FORMAT_R32G32B32A32_SFLOAT) return false;
        strs = stride_of(at_si); strw = stride_of(at_sw); sps = c.streams[at_si->binding]; spw = c.streams[at_sw->binding]; bone_ub = c.ub[0][1];
        if (!strs || !strw || !sps || !spw || !bone_ub) return false;
    }
    float m[16]; bool mvp = vprog->hash != VS_PASS2D;   /* VS_UI / VS_UI_SKIN / VS_PRIM: MVP in the default UB */
    if (mvp) { uint32_t gp = c.ub[0][GXM_DEFAULT_UB]; if (!gp) return false; memcpy(m, H(gp), sizeof m); }
    float xmin = 1e9f, xmax = -1e9f, ymin = 1e9f, ymax = -1e9f; const uint8_t *ip = H(index_data);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t v = idxfmt == GXM_INDEX_U32 ? ((const uint32_t *)ip)[i] : ((const uint16_t *)ip)[i];
        float p[3]; memcpy(p, H(sp) + (uint64_t)v * stride + at->offset, 12);
        float x = p[0], y = p[1];
        if (skin) {
            float si[4], sw[4];
            if (at_si->format == VK_FORMAT_R8G8B8A8_USCALED) { const uint8_t *q = H(sps) + (uint64_t)v * strs + at_si->offset; for (int k = 0; k < 4; k++) si[k] = (float)q[k]; } else memcpy(si, H(sps) + (uint64_t)v * strs + at_si->offset, 16);
             memcpy(sw, H(spw) + (uint64_t)v * strw + at_sw->offset, 16);
            float R[4][4] = {};
            for (int k = 0; k < 4; k++) {
                if (!(si[k] == si[k]) || si[k] < 0.0f || si[k] > 255.0f) return false;
                if (sw[k] == 0.0f) continue;
                float b[16]; memcpy(b, H(bone_ub) + (uint64_t)(int)si[k] * 64, 64);
                for (int r = 0; r < 4; r++) for (int j = 0; j < 4; j++) R[r][j] += sw[k] * b[r * 4 + j];
            }
            float s4[4]; for (int j = 0; j < 4; j++) s4[j] = p[0] * R[0][j] + p[1] * R[1][j] + p[2] * R[2][j] + R[3][j];
            float cx = m[0] * s4[0] + m[4] * s4[1] + m[8] * s4[2] + m[12] * s4[3], cy = m[1] * s4[0] + m[5] * s4[1] + m[9] * s4[2] + m[13] * s4[3], cw = m[3] * s4[0] + m[7] * s4[1] + m[11] * s4[2] + m[15] * s4[3];
            x = fabsf(cw) > 1e-6f ? cx / cw : 0.0f; y = fabsf(cw) > 1e-6f ? cy / cw : 0.0f;
        } else if (mvp) { float cx = m[0] * p[0] + m[4] * p[1] + m[8] * p[2] + m[12], cy = m[1] * p[0] + m[5] * p[1] + m[9] * p[2] + m[13], cw = m[3] * p[0] + m[7] * p[1] + m[11] * p[2] + m[15]; x = fabsf(cw) > 1e-6f ? cx / cw : 0.0f; y = fabsf(cw) > 1e-6f ? cy / cw : 0.0f; }
        if (!(x == x) || !(y == y)) return false;
        xmin = std::min(xmin, x); xmax = std::max(xmax, x); ymin = std::min(ymin, y); ymax = std::max(ymax, y);
    }
    *xmin_o = xmin; *xmax_o = xmax; if (ymin_o) *ymin_o = ymin; if (ymax_o) *ymax_o = ymax; return true;
}
static int anchor_class(float xmin, float xmax, float ymin, float ymax, uint64_t vsh) {
    /* Only the corner clusters of the 16:9 HUD belong to the screen edges: top-left (gravity gauge ring / arc / HP bar and their frames, together as one unit) and top-right (counters), plus pieces hugging the
     * very edge. Everything else (world markers, lock-on rings, menus, bubbles inside the box) stays in the centred box where the 16:9-projecting guest patch puts it, so it stays on its world target. */
    float w = xmax - xmin;
    int k = w > 1.2f ? 0 : ((xmax <= -0.50f && ymin >= -0.55f) || xmax <= -0.78f) ? -1 : ((xmin >= 0.50f && ymin >= 0.50f) || xmin >= 0.78f) ? 1 : 0;
    if (wide_trace_on()) { static int n = 0; if (n++ < 400) GXM_LOGI("wide anchor: vs=%016llx x=[%.3f %.3f] y=[%.3f %.3f] -> %d", (unsigned long long)vsh, xmin, xmax, ymin, ymax, k); }
    return k;
}
/* ---- stable HUD anchoring ----
 * A HUD draw whose extent cannot be measured (skinned / animated gauge fill, other vertex programs) used to inherit the class of the draw before it. When other widgets appear
 * (quest prompt, answer bubbles) the draw order around the gauge changes and the inherited class flipped (the HP bar jumped between the left edge and the centre). Every HUD draw now
 * has an identity key (vertex program, fragment program, first texture, index count); the class of a key is remembered across frames: measured draws set it (with hysteresis against
 * jitter at the class borders), unmeasured draws use their remembered class and only fall back to the neighbour rule the first time they are seen. */
struct AncMem { int8_t cls; bool measured; uint8_t n; };   /* n: consecutive frames in which the neighbour rule disagreed with an unmeasured key's centred class */
static std::unordered_map<uint64_t, AncMem> g_anc_mem;
static uint64_t hud_key(const Ctx &c, Program *vprog, Program *fprog, bool fp_on, uint32_t count) {
    uint64_t k = vprog->hash * 0x9E3779B97F4A7C15ull ^ (fp_on ? fprog->hash : 0x1234567ull) * 0xC2B2AE3D27D4EB4Full ^ ((uint64_t)count << 20);
    if (fp_on) for (int i = 0; i < 16; i++) if (((fprog->tex_used >> i) & 1) && c.ftex_set[i]) { TexInfo t; tex_parse(c.ftex[i], t); k ^= ((uint64_t)t.data << 7) * 0x165667B19E3779F9ull ^ ((uint64_t)t.width << 40) ^ ((uint64_t)t.height << 52); break; }
    return k;
}
/* VS_UI / VS_UI_SKIN MVP of a draw that is a perspective projection built with the camera's (widened) aspect: HUD-pass 3D objects (gui target rings, world-attached gauges). Their clip x/y rows have the
 * length ratio 1/aspect whatever the model/view rotation is; 2D HUD (orthographic, or the marker projection that the guest patch fixes to 16/9) does not. Such draws belong to the full-width 3D mapping. */
static bool camera_projected_ui(const Ctx &c, Program *vprog) {
    if (vprog->hash != VS_UI && vprog->hash != VS_UI_SKIN) return false;
    uint32_t gp = c.ub[0][GXM_DEFAULT_UB]; if (!gp) return false;
    float m[16]; memcpy(m, H(gp), sizeof m);
    if (fabsf(m[3]) + fabsf(m[7]) + fabsf(m[11]) < 1e-6f) return false;   /* orthographic */
    float n0 = sqrtf(m[0] * m[0] + m[4] * m[4] + m[8] * m[8]), n1 = sqrtf(m[1] * m[1] + m[5] * m[5] + m[9] * m[9]);
    if (!(n0 > 1e-9f) || !(n1 > 1e-9f)) return false;
    float A = (float)S.col->w / (float)S.col->h, r = n0 / n1;
    bool cam = fabsf(r * A - 1.0f) < 0.04f, std16 = fabsf(r * (16.0f / 9.0f) - 1.0f) < 0.06f;
    if (wide_trace_on()) { static int n = 0; if (n++ < 300) GXM_LOGI("wide perspective ui: vs=%016llx row ratio %.4f (camera %.4f, 16:9 %.4f) -> %s", (unsigned long long)vprog->hash, r, 1.0f / A, 9.0f / 16.0f, cam && !std16 ? "full width" : "box"); }
    return cam && !std16;
}
static XMap draw_xmap(const Ctx &c, Program *vprog, Program *fprog, bool fp_on, VertexProgram *vp, uint32_t idxfmt, uint32_t index_data, uint32_t count) {
    const FragmentProgram *fpo = c.fp;
    if (S.sx == S.scale) return { 0.0f, S.scale, false };
    if (is_hud_draw(c, vprog, fprog, fp_on)) {
        const bool narrow = vkc_aspect_narrow(), game = S.tm_seen && !S.cap_seen && !g_wide_noanchor && !wide_ui_screen();
        if (game && camera_projected_ui(c, vprog)) return { 0.0f, S.sx, false };
        const float hs = hud_scale(), yo = hud_yoff();
        float off = hud_off(), x0, x1, y0 = 0, y1 = 0; bool measured = false;
        const uint64_t key = game && !narrow ? hud_key(c, vprog, fprog, fp_on, count) : 0;
        bool have_ext = quad_extent(c, vp, vprog, idxfmt, index_data, count, &x0, &x1, &y0, &y1);
        const bool plain = vprog->hash != VS_PRIM;   /* exact extent (skinned UI: bones applied); VS_PRIM is a widget-level estimate */
        if (have_ext) {
            { static int n = 0; if (wide_trace_on() && x1 - x0 >= 1.5f && n++ < 6000) { TexInfo t0{}; for (int i = 0; i < 16; i++) if (fp_on && ((fprog->tex_used >> i) & 1) && c.ftex_set[i]) { tex_parse(c.ftex[i], t0); break; } GXM_LOGI("wide big quad: vs=%016llx fs=%016llx x=[%.2f %.2f] blend=%d count=%u tex %ux%u base=0x%x data=0x%08x", (unsigned long long)vprog->hash, (unsigned long long)fprog->hash, x0, x1, fpo && fpo->blend.valid, count, t0.width, t0.height, t0.base, t0.data); } }
            /* count <= 6: a single quad. The main menu's 30-index page-border piece (32x32 texture, x = +-1.063, i.e. 0.063 NDC of white margin beyond the 16:9 box, off-screen on the Vita)
             * must stay in the centred box; mapped over the whole widened target it drew 2 px white lines at both screen edges (tester feedback 6, item 3). */
            if (plain && x1 - x0 >= 1.95f && count <= 6 && fp_on && fpo && fpo->blend.valid) return { 0.0f, S.sx, false };   /* blended full-screen quad (dim / vignette overlays) covers the whole screen */
            /* World-to-screen markers (waypoint / lock-on / target arrows): the guest projects them with the stock 16:9 aspect (patch of FUN_8115751c, tools/gen_marker_patches.py), so their HUD coordinates are
             * already correct in the centred 16:9 box and run past it (x outside [-1,1]) for targets in the wings. A piece that leaves the box is such a marker: never edge-anchored (that would shift it away from its
             * target), and drawn unclipped over the whole target instead of being cut at the box edge (vk_draw_impl: full-width viewport, x scaled by wf in the vertex data / MVP). */
            const int k0 = game && !narrow ? anchor_class(x0, x1, y0, y1, vprog->hash) : 0;
            if (plain && k0 == 0 && !narrow && game && !g_wide_nowing && x1 - x0 <= 1.2f && (g_wide_wingtest || x0 < -1.03f || x1 > 1.03f)) {
                if (wide_trace_on()) { static int n = 0; if (n++ < 400) GXM_LOGI("wide marker (wings): vs=%016llx x=[%.3f %.3f]", (unsigned long long)vprog->hash, x0, x1); }
                return { off, S.scale, true, true, ceilf(S.vw * S.scale) / (float)S.col->w };
            }
            if (game && !narrow) {
                int k = k0;
                if (!plain && k == 0) { /* a skinned/other piece whose widget-level position is centred: not trusted (bones may carry the real position) -> neighbour rule below */ }
                else {
                    if (g_anc_mem.size() > 4096) g_anc_mem.clear();
                    g_anc_mem[key] = { (int8_t)k, true, 0 };
                    off += (float)k * off; S.anc_last = k; S.anc_age = 0; measured = true;
                    /* draws before this one that had no neighbour to learn from (first sight, start of the frame): they belong to the cluster of the first measured draw after them */
                    if (k != 0) for (int i = 0; i < S.anc_npend; i++) { auto pi = g_anc_mem.find(S.anc_pend[i]); if (pi != g_anc_mem.end() && !pi->second.measured && pi->second.cls == 0) { pi->second.cls = (int8_t)k; if (wide_trace_on()) GXM_LOGI("wide anchor: pending key -> %d (next measured draw)", k); } }
                    S.anc_npend = 0;
                }
            }
        }
        if (!measured && game && !narrow) {
            /* neighbour rule: the class of the previous measured draw if it is only a few HUD draws back (frame, fill and icon of one gauge are consecutive draws), else unknown */
            const int e = S.anc_age < 6 ? S.anc_last : 99;
            auto it = g_anc_mem.find(key);
            if (it != g_anc_mem.end()) {   /* remembered class of this very widget; an edge class learnt from neighbours can replace a remembered centre only after 3 consecutive frames of evidence */
                AncMem &mm = it->second;
                if (!mm.measured && e != 99 && e != mm.cls && e != 0 && mm.cls == 0) { if (++mm.n >= 3) { mm.cls = (int8_t)e; mm.n = 0; } } else if (e == mm.cls || e == 99) mm.n = 0;
                off += (float)mm.cls * off;
                if (wide_trace_on()) { static int n = 0; if (n++ < 400) GXM_LOGI("wide anchor: vs=%016llx unmeasured -> remembered %d (neighbour %d)", (unsigned long long)vprog->hash, (int)mm.cls, e == 99 ? 0 : e); }
            } else {
                int k = e == 99 ? 0 : e;
                if (g_anc_mem.size() > 4096) g_anc_mem.clear();
                g_anc_mem[key] = { (int8_t)k, false, 0 };
                off += (float)k * off;
                if (e == 99 && S.anc_npend < 8) S.anc_pend[S.anc_npend++] = key;
                if (wide_trace_on()) { static int n = 0; if (n++ < 400) GXM_LOGI("wide anchor: vs=%016llx unmeasured first sight -> %d (age %d)", (unsigned long long)vprog->hash, k, S.anc_age); }
            }
        }
        if (!measured) S.anc_age++;
        { static int n = 0; if (wide_trace_on() && n++ < 2000) GXM_LOGI("wide hud draw: vs=%016llx fs=%016llx off=%.0f count=%u tex0fmt blend=%d", (unsigned long long)vprog->hash, (unsigned long long)fprog->hash, off, count, fpo && fpo->blend.valid); }
        XMap m{ off, hs, true }; if (narrow) { m.ysc = hs; m.yoff = yo; }
        return m;
    }
    return { 0.0f, S.sx, false };
}
/* scaled-pixel rectangle a draw can touch: viewport rectangle intersected with the region-clip scissor and the target */
static Scene::Rc draw_rect(const Ctx &c, const XMap &xm) {
    float vxo, vxs, vyo, vys; const float sc = xm.ysc > 0.0f ? xm.ysc : S.scale, yo = xm.yoff;
    if (c.viewport_set) { vxo = c.vx_off; vxs = c.vx_sc; vyo = c.vy_off; vys = c.vy_sc; } else { vxo = 0.5f * S.vw; vxs = 0.5f * S.vw; vyo = 0.5f * S.vh; vys = -0.5f * S.vh; }
    float px = xm.off + (vxo - fabsf(vxs)) * xm.sc, py = yo + (vyo - vys) * sc, pw = 2.0f * fabsf(vxs) * xm.sc, ph = 2.0f * vys * sc;
    Scene::Rc r{ (int32_t)std::min(px, px + pw), (int32_t)std::min(py, py + ph), (int32_t)ceilf(std::max(px, px + pw)), (int32_t)ceilf(std::max(py, py + ph)) };
    int32_t sx0 = 0, sy0 = 0, sx1 = (int32_t)S.col->w, sy1 = (int32_t)S.col->h;
    if (c.rc_mode == GXM_REGION_OUTSIDE) { sx0 = (int32_t)(xm.off + c.rc_x0 * xm.sc); sy0 = (int32_t)(yo + c.rc_y0 * sc); sx1 = std::min<int32_t>(sx1, (int32_t)(xm.off + (c.rc_x1 + 1) * xm.sc)); sy1 = std::min<int32_t>(sy1, (int32_t)(yo + (c.rc_y1 + 1) * sc)); }
    r.x0 = std::max(r.x0, sx0); r.y0 = std::max(r.y0, sy0); r.x1 = std::min(r.x1, sx1); r.y1 = std::min(r.y1, sy1);
    return r;
}
template<size_t IndexSize>
static void expand_triangle_fan(uint8_t *out, const uint8_t *in, uint32_t count) {
    // (i+1, i+2, 0) preserves both winding and Vulkan's first provoking vertex.
    const uint8_t *edge = in + IndexSize;
    for (uint32_t i = 2; i < count; i++, edge += IndexSize, out += 3 * IndexSize) {
        memcpy(out, edge, 2 * IndexSize);
        memcpy(out + 2 * IndexSize, in, IndexSize);
    }
}

static int vk_draw_impl(Ctx &c, uint32_t prim, uint32_t idxfmt, uint32_t index_data, uint32_t count) {
    uint64_t ta0 = g_ubstat ? rt_time_us() : 0;
    if (!S.active) { TRACE("draw: not in scene"); return GXM_ERR_NOT_WITHIN_SCENE; }
    if (!c.vp || !c.fp) { TRACE("draw: null program vp=%p fp=%p", (void *)c.vp, (void *)c.fp); return GXM_ERR_NULL_PROGRAM; }
    if (count == 0) { TRACE("draw: count 0"); return GXM_OK; }
    VertexProgram *vp = c.vp; FragmentProgram *fp = c.fp;
    Program *vprog = vp->prog, *fprog = fp->prog;
    const bool fp_on = c.fp_enable;
    { static const uint64_t skip_vs = getenv("GXM_SKIP_VS") ? strtoull(getenv("GXM_SKIP_VS"), nullptr, 16) : 0; if (skip_vs && vprog->hash == skip_vs) return GXM_OK; }   /* debug: drop every draw of this vertex program */
    if (!vprog->module || (fp_on && !fprog->module)) { TRACE("draw: SKIP missing module vs=%016llx fs=%016llx", (unsigned long long)vprog->hash, (unsigned long long)fprog->hash); if (g_skip_missing) return GXM_OK; }
    if (!vprog->module || (fp_on && !fprog->module)) return GXM_OK;
    if (!index_data) return GXM_ERR_INVALID_POINTER;
    const bool fetch = fp_on && fprog->fb_fetch;
    if (fetch && !S.fbf) {   /* switch this target to the framebuffer-fetch render pass variant (one split, then remembered) */
        S.col->fbf_hint = true; g_prof.split_fbf++; split_scene();
    }

    const XMap xm = draw_xmap(c, vprog, fprog, fp_on, vp, idxfmt, index_data, count);
    if (S.sx != S.scale) {   /* GXM_WIDE_DUMP=<seconds>: list every draw on widened/display targets for ~0.2 s from that log time (finding which draw is which HUD piece) */
        static const char *wd = getenv("GXM_WIDE_DUMP"); static double wd_t0 = wd ? atof(wd) : 0;
        double tn = rt_time_us() / 1000000.0;
        if (wd && tn >= wd_t0 && tn < wd_t0 + 0.2) {
            float x0 = 0, x1 = 0, y0 = 0, y1 = 0; bool me = quad_extent(c, vp, vprog, idxfmt, index_data, count, &x0, &x1, &y0, &y1); TexInfo t0{}; int ti = -1;
            for (int i = 0; i < 16; i++) if (fp_on && ((fprog->tex_used >> i) & 1) && c.ftex_set[i]) { tex_parse(c.ftex[i], t0); ti = i; break; }
            GXM_LOGI("wdump: tgt %ux%u disp=%d vs=%016llx fs=%016llx prim=%u n=%u ext=%s[%.3f %.3f] y[%.3f %.3f] blend=%d tex%d %ux%u data=0x%08x off=%.0f hud=%d wing=%d", S.vw, S.vh, (int)is_display_target(), (unsigned long long)vprog->hash, (unsigned long long)fprog->hash, prim, count, me ? "y" : "n", x0, x1, y0, y1, (int)(c.fp && c.fp->blend.valid), ti, t0.width, t0.height, t0.data, xm.off, (int)xm.hud, (int)xm.wing);
        }
    }
    bool wing = false;   /* wing marker with the stock full-screen guest viewport (the only case the pre-scaled full-width viewport reproduces exactly) */
    if (xm.wing) {
        float vxo_ = 0.5f * S.vw, vxs_ = 0.5f * S.vw; if (c.viewport_set) { vxo_ = c.vx_off; vxs_ = c.vx_sc; }
        wing = fabsf(vxs_ - 0.5f * S.vw) < 0.5f && fabsf(vxo_ - 0.5f * S.vw) < 0.5f && fabsf(xm.off + vxo_ * xm.sc - 0.5f * (float)S.col->w) < 1.5f;
    }
    uint32_t wing_bind = ~0u, wing_off = 0;   /* VS_PASS2D: stream / byte offset of i_f3Position (x is NDC in the vertex data) */
    if (wing && vprog->hash == VS_PASS2D) {
        uint32_t loc = ~0u; for (auto &a : vprog->attrs) if (a.name == "i_f3Position") loc = a.location;
        for (auto &a : vp->attrs) if (a.location == loc) { wing_bind = a.binding; wing_off = a.offset; }
        if (wing_bind == ~0u) wing = false;
    }
    {   /* a draw sampling a region of the surface it renders into: flush the pass only if that region was already written in this pass
         * (the Vita read tile memory); otherwise the region can be copied out from the previous state at the start of this slot */
        bool hazard = false, selfsample = false;
        const uint64_t sgen = (g_rt_gen << 20) ^ (V.frame >> 5);   /* same validity as the find_rt cache */
        auto &sm = c.smemo; const bool smemo_ok = !g_hazard_tracking && sm.vp == vprog && sm.fp == fprog && sm.col == S.col && sm.fp_on == fp_on && sm.gen == sgen && sm.tgen == c.tex_gen;
        if (smemo_ok) selfsample = sm.self;
        for (int i = 0; i < 16 && !hazard && !smemo_ok; i++) {
            for (int st = 0; st < 2 && !hazard; st++) {
                Program *pr = st == 0 ? vprog : (fp_on ? fprog : nullptr); if (!pr || !((pr->tex_used >> i) & 1)) continue;
                const uint32_t *cw = st == 0 ? c.vtex[i] : c.ftex[i]; if (!(st == 0 ? c.vtex_set[i] : c.ftex_set[i])) continue;
                TexInfo t; tex_parse(cw, t); uint32_t a, b2; if (!t.data || t.cube || find_rt(t.data, &a, &b2) != S.col) continue; selfsample = true;
                const float tx = S.col->sx, ty = S.col->sy;
                int32_t rx0 = (int32_t)(a * tx), ry0 = (int32_t)(b2 * ty), rx1 = (int32_t)ceilf((a + t.width) * tx), ry1 = (int32_t)ceilf((b2 + t.height) * ty);
                for (auto &w : S.written) if (w.x0 < rx1 && rx0 < w.x1 && w.y0 < ry1 && ry0 < w.y1) { hazard = true; break; }
            }
        }
        if (!smemo_ok && !g_hazard_tracking) { sm.vp = vprog; sm.fp = fprog; sm.col = S.col; sm.fp_on = fp_on; sm.gen = sgen; sm.tgen = c.tex_gen; sm.self = selfsample; }
        /* region-overlap tracking (skip the split when the sampled region was not written in this pass) is experimental: it coincided with hangs, so it is opt-in */
        if (g_hazard_tracking ? hazard : S.pass_draws > 0 && selfsample) { Scene::Rc dr = draw_rect(c, xm); g_prof.split_self++; split_scene(&dr); }
        else if (!S.area_full) {   /* pass limited to a sub-rectangle: a draw outside it needs a full-target pass */
            Scene::Rc dr = draw_rect(c, xm);
            if (dr.x0 < S.area.x0 || dr.y0 < S.area.y0 || dr.x1 > S.area.x1 || dr.y1 > S.area.y1) { g_prof.split_area++; split_scene(); }
        }
    }
    if (g_ubstat) { static std::atomic<uint64_t> au{0}, an{0}; au += rt_time_us() - ta0; if ((++an % 200000) == 0) GXM_LOGI("prestat: xmap+hazard avg %.2fus", (double)au / an); }
    const bool lower_fan = prim == GXM_PRIM_TRIANGLE_FAN && !V.have_triangle_fans;
    const bool expand_fan = lower_fan && count >= 3;
    const uint64_t draw_count = expand_fan ? (count - 2) * uint64_t{3} : count;
    for (int attempt = 0; attempt < 2; attempt++) {
        Slot &sl = V.slots[g_cur_slot];
        const bool idx32 = (idxfmt == GXM_INDEX_U32);
        uint64_t sg0 = pnow();
        const uint32_t isz = idx32 ? 4 : 2;
        const uint8_t *ip = H(index_data);
        const uint32_t mn = PRE.mn, mx = PRE.mx;
        if (mx - mn > (1u << 24)) return GXM_OK;

        /* --- ring data: indices, streams, uniforms --- */
        uint64_t off_idx = 0, off_vb[GXM_MAX_STREAMS] = { 0 };
        uint8_t *p = vkc_ring_alloc(draw_count * isz, 4, &off_idx);
        bool ok = p != nullptr;
        if (ok) {
            if (!expand_fan) memcpy(p, ip, (size_t)count * isz);
            else if (idx32) expand_triangle_fan<4>(p, ip, count);
            else expand_triangle_fan<2>(p, ip, count);
        }
        VkBuffer vbufs[GXM_MAX_STREAMS]; VkDeviceSize voffs[GXM_MAX_STREAMS]; uint32_t first_binding = 0, nb = 0; (void)first_binding;
        VkBuffer vbl[GXM_MAX_STREAMS]; VkDeviceSize vol[GXM_MAX_STREAMS]; uint32_t vbind[GXM_MAX_STREAMS]; uint32_t nvb = 0;
        for (auto &b : vp->binds) {
            if (!ok) break;
            uint32_t s = b.binding, stride = b.stride;
            if (!c.streams[s]) { GXM_LOGW("draw: vertex stream %u not set", s); return GXM_OK; }
            uint64_t lo, bytes;
            if (b.inputRate == VK_VERTEX_INPUT_RATE_VERTEX) { lo = (uint64_t)mn * stride; bytes = (uint64_t)(mx - mn + 1) * stride; } else { lo = 0; bytes = stride; }
            p = vkc_ring_alloc(bytes + 16, 16, &off_vb[s]);
            if (!p) { ok = false; break; }
            memcpy(p, H(c.streams[s]) + lo, (size_t)bytes);
            if (wing && s == wing_bind && b.inputRate == VK_VERTEX_INPUT_RATE_VERTEX)   /* box NDC -> full-width viewport NDC */
                for (uint32_t v = mn; v <= mx; v++) { float *fx = (float *)(p + (uint64_t)(v - mn) * stride + wing_off); *fx *= xm.wf; }
            if (nvb < GXM_MAX_STREAMS) { vbl[nvb] = V.ring; vol[nvb] = off_vb[s]; vbind[nvb] = s; nvb++; }
        }
        (void)vbufs; (void)voffs; (void)nb;
        uint64_t sg1 = pnow(); g_prof.s_idx += pd(sg0, sg1);
        PC pc; memset(&pc, 0xFF, sizeof pc);
        for (int st = 0; st < 2 && ok; st++) {
            Program *pr = st == 0 ? vprog : fprog; if (st == 1 && !fp_on) continue;
            for (uint32_t i = 0; i < GXM_MAX_UB; i++) {
                int slot; if (!ub_slot_for(i, &slot)) continue;
                const PreUb &pu = PRE.ub[st][slot]; if (!pu.gp || c.ub[st][i] != pu.gp) continue;
                const uint32_t gp = pu.gp, bytes = pu.bytes; (void)pr;
                UbCache &uc = S.ub[st][slot];
                if (g_ubstat) { g_ubs[st][slot].n++; g_ubs[st][slot].bytes += bytes; if (!pu.hit) { g_ubs[st][slot].miss++; g_ubs[st][slot].mbytes += bytes; } }
                const bool wing_mvp = wing && st == 0 && i == GXM_DEFAULT_UB && (vprog->hash == VS_UI || vprog->hash == VS_UI_SKIN) && bytes >= 64;   /* VS_UI: the MVP (first 16 floats of the default UB) maps to box NDC */
                if (!wing_mvp && pu.hit && uc.off != ~0ull && uc.ptr == gp && uc.size >= bytes) { pc.base[st * 8 + slot] = (uint32_t)(uc.off / 16); continue; }
                uint64_t off; uint8_t *q = vkc_ring_alloc(bytes + 16, 16, &off);
                if (!q) { ok = false; break; }
                { UbShadow &sh = g_sh[st][slot]; if (sh.cap < bytes) { free(sh.p); sh.cap = (bytes + 4095) & ~4095u; sh.p = (uint8_t *)malloc(sh.cap); }
                  memcpy(sh.p, H(gp), bytes); memcpy(q, sh.p, bytes); memset(q + bytes, 0, 16);
                  if (wing_mvp) { float mm[16]; memcpy(mm, sh.p, sizeof mm); mm[0] *= xm.wf; mm[4] *= xm.wf; mm[8] *= xm.wf; mm[12] *= xm.wf; memcpy(q, mm, sizeof mm); } }   /* row 0 (clip x) pre-scaled for the full-width viewport */   /* snapshot to the shadow first, ring from the shadow: both always agree and the ring (write-combined) is never read */
                if (wing_mvp) {   /* this copy must never be reused by a later draw sharing the guest buffer */
                    uc.ptr = 0; uc.size = 0; uc.hash = 0; uc.off = ~0ull; pc.base[st * 8 + slot] = (uint32_t)(off / 16); continue;
                }
                if (g_ub_late) S.ub_recs.push_back({ gp, bytes, off, i == GXM_DEFAULT_UB });
                uc.ptr = gp; uc.size = bytes; uc.hash = 0; uc.off = off; pc.base[st * 8 + slot] = (uint32_t)(off / 16);
            }
        }
        uint64_t sg2 = pnow(); g_prof.s_ubvb += pd(sg1, sg2);
        uint64_t dt0 = pnow();
        VkDescriptorSet tset = ok ? get_texture_set(c, vprog, fp_on ? fprog : nullptr, fetch) : VK_NULL_HANDLE;
        g_prof.desc_us += pd(dt0, pnow());
        if (!ok || !tset) {
            if (attempt == 0) { g_prof.split_ring++; split_scene(); continue; }
            GXM_LOGW("draw skipped: ring/descriptor exhaustion"); return GXM_OK;
        }
        uint64_t sg3 = pnow();
        const uint32_t pipeline_prim = lower_fan ? GXM_PRIM_TRIANGLES : prim;
        bool dsb = fetch && V.dual_source_blend && fprog->dsb_module && S.cfmt == VK_FORMAT_R16G16B16A16_SFLOAT
                && (!fp->blend.valid || (fp->blend.color_func == 0 && fp->blend.alpha_func == 0));
        const bool fetch_stops_lrz = V.a650_fetch_lrz && fetch && S.dep && S.has_stencil
            && (c.depth_write & GXM_DEPTH_WRITE_DISABLED) == 0 && cop((c.stencil.func >> 25) & 7) == VK_COMPARE_OP_ALWAYS;
        bool stop_lrz = fetch_stops_lrz && !dsb;
        VkPipeline pipe = get_pipeline(c, pipeline_prim, fp_on, fetch, dsb, stop_lrz);
        if (!pipe && dsb) {
            dsb = false;
            stop_lrz = fetch_stops_lrz;
            pipe = get_pipeline(c, pipeline_prim, fp_on, fetch, dsb, stop_lrz);
        }
        if (!pipe) return GXM_OK;
        VkCommandBuffer cb = sl.cb;
        if (S.pass_pending) {
            if (c.a650_last_draw_pipeline != pipe) a650_pipeline_switch_barrier(cb, true);
            record_pass_begin(cb);
        }
        if (!S.dset0) { vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, V.pl, 0, 1, &V.dset0, 0, nullptr); S.dset0 = true; }
        if (S.pipe != pipe) { vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe); S.pipe = pipe; }
        if (S.tset != tset) { vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, V.pl, 1, 1, &tset, 0, nullptr); S.tset = tset; }

        /* viewport / scissor */
        float vxo, vxs, vyo, vys, vzo, vzs;
        if (c.viewport_set) { vxo = c.vx_off; vxs = c.vx_sc; vyo = c.vy_off; vys = c.vy_sc; vzo = c.vz_off; vzs = c.vz_sc; }
        else { vxo = 0.5f * S.vw; vxs = 0.5f * S.vw; vyo = 0.5f * S.vh; vys = -0.5f * S.vh; vzo = 0.5f; vzs = 0.5f; }
        VkViewport vpt; const float sc = S.scale, ysc = xm.ysc > 0.0f ? xm.ysc : S.scale, yo = xm.yoff;
        vpt.x = xm.off + (vxo - fabsf(vxs)) * xm.sc; vpt.y = yo + (vyo - vys) * ysc; vpt.width = 2.0f * fabsf(vxs) * xm.sc; vpt.height = 2.0f * vys * ysc; vpt.minDepth = 0.0f; vpt.maxDepth = 1.0f;
        if (wing) { vpt.x = 0.0f; vpt.width = (float)S.col->w; }   /* x ndc is pre-scaled by xm.wf (vertex data / MVP), so box x ndc +-1 still lands on the box edges but the guard against clipping is the whole target */
        if (!S.vp_valid || memcmp(&S.vp, &vpt, sizeof vpt) != 0) { vkCmdSetViewport(cb, 0, 1, &vpt); S.vp = vpt; S.vp_valid = true; }
        VkRect2D scr; scr.offset = { 0, 0 }; scr.extent = { S.col->w, S.col->h };
        if (xm.hud && !wing && xm.off == hud_off()) { scr.offset = { (int32_t)xm.off, 0 }; scr.extent = { (uint32_t)std::max(0.0f, std::min(ceilf(S.vw * xm.sc), (float)S.col->w - xm.off)), S.col->h };
            if (xm.yoff > 0.0f) { scr.offset.y = (int32_t)xm.yoff; scr.extent.height = (uint32_t)std::max(0.0f, std::min(ceilf(S.vh * ysc), (float)S.col->h - xm.yoff)); } }   /* centred HUD never draws into the wings (edge-anchored pieces may) */
        if (c.rc_mode == GXM_REGION_OUTSIDE) {
            int32_t x0 = (int32_t)(xm.off + c.rc_x0 * xm.sc), y0 = (int32_t)(yo + c.rc_y0 * ysc), x1 = (int32_t)(xm.off + (c.rc_x1 + 1) * xm.sc), y1 = (int32_t)(yo + (c.rc_y1 + 1) * ysc);
            x0 = std::max<int32_t>(x0, scr.offset.x); x1 = std::min<int32_t>(x1, scr.offset.x + (int32_t)scr.extent.width);
            x1 = std::min<int32_t>(x1, (int32_t)S.col->w); y0 = std::max<int32_t>(y0, scr.offset.y); y1 = std::min<int32_t>(y1, std::min<int32_t>((int32_t)S.col->h, scr.offset.y + (int32_t)scr.extent.height));
            scr.offset = { x0, y0 }; scr.extent = { (uint32_t)std::max(0, x1 - x0), (uint32_t)std::max(0, y1 - y0) };
        } else if (c.rc_mode == GXM_REGION_ALL) scr.extent = { 0, 0 };
        if (!S.sc_valid || memcmp(&S.sc, &scr, sizeof scr) != 0) { vkCmdSetScissor(cb, 0, 1, &scr); S.sc = scr; S.sc_valid = true; }
        {   /* region written by this draw: scissor intersected with the viewport rectangle */
            int32_t vx0 = (int32_t)std::min(vpt.x, vpt.x + vpt.width), vx1 = (int32_t)ceilf(std::max(vpt.x, vpt.x + vpt.width)), vy0 = (int32_t)std::min(vpt.y, vpt.y + vpt.height), vy1 = (int32_t)ceilf(std::max(vpt.y, vpt.y + vpt.height));
            S.written.push_back({ std::max<int32_t>(vx0, scr.offset.x), std::max<int32_t>(vy0, scr.offset.y), std::min<int32_t>(vx1, scr.offset.x + (int32_t)scr.extent.width), std::min<int32_t>(vy1, scr.offset.y + (int32_t)scr.extent.height) });
            if (S.written.size() > 256) { S.written.assign(1, { 0, 0, (int32_t)S.col->w, (int32_t)S.col->h }); }
        }
        float bc = (float)c.bias_units, bs = (float)c.bias_factor;
        if (S.bias_c != bc || S.bias_s != bs) { vkCmdSetDepthBias(cb, bc, 0.0f, bs); S.bias_c = bc; S.bias_s = bs; }
        if (S.has_stencil) {
            const uint32_t compare_mask = stop_lrz ? 0 : c.stencil.cmask;
            if (S.st_ref != c.stencil.ref) { vkCmdSetStencilReference(cb, VK_STENCIL_FRONT_AND_BACK, c.stencil.ref); S.st_ref = c.stencil.ref; }
            if (S.st_cm != compare_mask) { vkCmdSetStencilCompareMask(cb, VK_STENCIL_FRONT_AND_BACK, compare_mask); S.st_cm = compare_mask; }
            if (S.st_wm != c.stencil.wmask) { vkCmdSetStencilWriteMask(cb, VK_STENCIL_FRONT_AND_BACK, c.stencil.wmask); S.st_wm = c.stencil.wmask; }
        }
        pc.fb[0] = sc; pc.fb[1] = 1.0f / sc; pc.fb[2] = (float)S.col->w; pc.fb[3] = (float)S.col->h;
        /* fragpos.x = (gl_FragCoord.x - zv.z) * fb.y * (1 + zv.w): undo the HUD offset / the anisotropic x scale so shaders keep seeing Vita pixel coordinates (zero = stock behaviour) */
        pc.zv[0] = vzo; pc.zv[1] = vzs; pc.zv[2] = xm.off; pc.zv[3] = sc / xm.sc - 1.0f;
        pc.yv[0] = yo; pc.yv[1] = sc / ysc - 1.0f; pc.yv[2] = pc.yv[3] = 0.0f;   /* fragpos.y = (y - yo) / ysc */
        { static thread_local PC s_lpc; static thread_local uint64_t s_lpc_pass = 0;   /* unchanged push constants within the same pass (same command buffer): skip the call */
          if (s_lpc_pass != S.pass_id || memcmp(&s_lpc, &pc, sizeof pc) != 0) { vkCmdPushConstants(cb, V.pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc); s_lpc = pc; s_lpc_pass = S.pass_id; } }
        /* visibility test */
        int want = (c.vis_enable && c.vis_buffer) ? (int)c.vis_index : -1;
        if (want != S.vis_cur) {
            if (S.vis_cur >= 0 && S.vis.back().q != ~0u) vkCmdEndQuery(cb, sl.qpool, S.vis.back().q);
            S.vis_cur = -1;
            if (want >= 0) {
                /* out of queries: report 'visible' (q = ~0) instead of leaving a stale/zero entry, which would make the game cull the object (pop-in) */
                uint32_t q = ~0u;
                if (sl.qused < QUERY_MAX) { q = sl.qused++; vkCmdBeginQuery(cb, sl.qpool, q, 0); } else { static int w = 0; if (w++ < 3) GXM_LOGW("visibility query pool exhausted (%u): remaining tests report visible", QUERY_MAX); }
                g_prof.vis_q++; if (q == ~0u) g_prof.vis_over++;
                if (g_vislog) rt_log(RT_LOG_INFO, "VISQ scene %llu slot %d q %u idx %u op %x buf %08x tgt %08x %ux%u (img %ux%u) vp [%.0f %.0f %.0f %.0f] zv[%.2f %.2f] cull %u zfunc %u zw %d tex0 %d vs=%016llx",
                    (unsigned long long)S.scene_id, g_cur_slot, q, (unsigned)want, c.vis_op, c.vis_buffer, S.cd.data, S.vw, S.vh, S.col->w, S.col->h, vpt.x, vpt.y, vpt.width, vpt.height, vzo, vzs, c.cull, (c.depth_func >> 22) & 7, (c.depth_write & GXM_DEPTH_WRITE_DISABLED) == 0, c.ftex_set[0], (unsigned long long)vprog->hash);
                S.vis.push_back({ q, (uint32_t)want, c.vis_op, want == S.vis_resume }); S.vis_resume = -1; S.vis_buf = c.vis_buffer; S.vis_stride = c.vis_stride; S.vis_cur = want;
            }
        }
        if (nvb) {
            /* bind each binding individually (bindings may be sparse) */
            for (uint32_t i = 0; i < nvb; i++) { VkDeviceSize o = vol[i]; vkCmdBindVertexBuffers(cb, vbind[i], 1, &vbl[i], &o); }
        }
        if (fetch && !dsb && (V.fbf_mode & FBF_DRAW_BARRIER)) {   /* make previous color writes visible to the input-attachment read of this draw */
            VkMemoryBarrier mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER }; mb.srcAccessMask = mb.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_DEPENDENCY_BY_REGION_BIT, 1, &mb, 0, nullptr, 0, nullptr);
        }
        vkCmdBindIndexBuffer(cb, V.ring, off_idx, idx32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        TRACE("draw: scene %llu vs=%016llx fs=%016llx%s prim=0x%x idx=%u(%s) min=%u max=%u binds=%u attrs=%u vp=[%.0f %.0f %.0f %.0f] sc=[%d %d %u %u] cull=%u zfunc=%u zw=%d fp_on=%d fetch=%d blend=%d mask=%x tex0=%d tgt=%ux%u",
              (unsigned long long)S.scene_id, (unsigned long long)vprog->hash, (unsigned long long)fprog->hash, fprog->fallback ? "(fb)" : "", prim, count, idx32 ? "u32" : "u16", mn, mx,
              (unsigned)vp->binds.size(), (unsigned)vp->attrs.size(), vpt.x, vpt.y, vpt.width, vpt.height, scr.offset.x, scr.offset.y, scr.extent.width, scr.extent.height, c.cull,
              (c.depth_func >> 22) & 7, (c.depth_write & GXM_DEPTH_WRITE_DISABLED) == 0, fp_on, fetch, fp->blend.valid ? fp->blend.color_func : -1, fp->blend.valid ? fp->blend.color_mask : 0xF, c.ftex_set[0], S.col->w, S.col->h);
        if (g_trace >= 4) {
            for (int st = 0; st < 2; st++) for (int bi = 0; bi < GXM_MAX_UB; bi++) if (c.ub[st][bi]) {
                const uint32_t *w = (const uint32_t *)H(c.ub[st][bi]); char buf[256]; int n = 0;
                for (int k = 0; k < 16; k++) n += snprintf(buf + n, sizeof buf - n, "%08x ", w[k]);
                TRACE("   ub[%s][%d]=0x%08x: %s", st ? "frag" : "vert", bi, c.ub[st][bi], buf);
            }
        }
        if (g_trace >= 2) {
            for (auto &a : vp->attrs) TRACE("   attr loc=%u bind=%u off=%u vkfmt=%d", a.location, a.binding, a.offset, (int)a.format);
            for (auto &bd : vp->binds) TRACE("   bind %u stride=%u rate=%d ptr=0x%08x", bd.binding, bd.stride, (int)bd.inputRate, c.streams[bd.binding]);
            for (auto &at : vprog->attrs) TRACE("   prog attr %s res=%u loc=%u comps=%u ptype=%u", at.name.c_str(), at.resource_index, at.location, at.comps, at.ptype);
        }
        if (V.a650_cross_pass_barrier) {
            if (S.pass_draws && c.a650_last_draw_pipeline != pipe && (S.cd.data >> 28) != 0xFu)
                a650_pipeline_switch_barrier(cb, false);
            c.a650_last_draw_pipeline = pipe;
        }
        if (stop_lrz) {
            static bool logged = false;
            if (!logged) { logged = true; GXM_LOGI("A650 diagnostic: first framebuffer-fetch draw with LRZ workaround recorded"); }
        }
        { uint64_t sg4 = pnow(); g_prof.s_pipe += pd(sg3, sg4); g_prof.s_rec += pd(sg3, sg4); }
        vkCmdDrawIndexed(cb, (uint32_t)draw_count, 1, 0, -(int32_t)mn, 0);
        if (fetch) (dsb ? g_prof.dsb_draws : g_prof.fetch_draws).fetch_add(1, std::memory_order_relaxed);
        S.draws++; S.pass_draws++; g_prof.draws++;
        return GXM_OK;
    }
    return GXM_OK;
}

/* ================================================================================================ */
/* present source lookup                                                                             */
/* ================================================================================================ */
RImg *vkd_find_present_image(const DisplayFB &fb) {
    std::lock_guard<std::recursive_mutex> lk(g_be_mu);
    auto it = V.colors.find(fb.base);
    if (it != V.colors.end() && it->second->valid) { it->second->is_display = true; return it->second; }
    /* not a rendered surface: upload the raw memory (A8B8G8R8) once per call */
    if (!fb.base) return nullptr;
    uint32_t w = fb.width ? fb.width : 960, h = fb.height ? fb.height : 544, pitch = fb.pitch ? fb.pitch : w;
    if (!V.raw_fb || V.raw_fb->w != w || V.raw_fb->h != h) {
        if (V.raw_fb) { vk_wait_serial(vk_last_serial()); vkc_destroy_rimg_now(V.raw_fb); }
        V.raw_fb = vkc_create_rimg(0, w, h, VK_FORMAT_R8G8B8A8_UNORM, false, false); if (!V.raw_fb) return nullptr;
        V.raw_fb->vw = w; V.raw_fb->vh = h;
    }
    VkBuffer stg; VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO }; bi.size = (uint64_t)w * h * 4; bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    vkCreateBuffer(V.dev, &bi, nullptr, &stg); VkMemoryRequirements rq; vkGetBufferMemoryRequirements(V.dev, stg, &rq);
    Alloc sm = gpu_alloc(rq, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0, true);
    vkBindBufferMemory(V.dev, stg, sm.mem, sm.off);
    for (uint32_t y = 0; y < h; y++) memcpy(sm.mapped + (uint64_t)y * w * 4, H(fb.base) + (uint64_t)y * pitch * 4, (size_t)w * 4);
    VkCommandBuffer cb = V.pres_cb[0]; if (V.pres_cb_serial[0]) vk_wait_serial(V.pres_cb_serial[0]); vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo cbi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }; cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT; vkBeginCommandBuffer(cb, &cbi);
    VkImageMemoryBarrier b; vkc_fill_image_barrier(b, V.raw_fb->img, VK_IMAGE_ASPECT_COLOR_BIT, V.raw_fb->valid ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VkBufferImageCopy rg{}; rg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; rg.imageExtent = { w, h, 1 };
    vkCmdCopyBufferToImage(cb, stg, V.raw_fb->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
    vkc_fill_image_barrier(b, V.raw_fb->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    vkEndCommandBuffer(cb);
    VkFence fe; VkFenceCreateInfo fi{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }; vkCreateFence(V.dev, &fi, nullptr, &fe);
    VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO }; si.commandBufferCount = 1; si.pCommandBuffers = &cb;
    { std::lock_guard<std::mutex> qk(V.queue_mu); vkQueueSubmit(V.queue, 1, &si, fe); }
    vkWaitForFences(V.dev, 1, &fe, VK_TRUE, ~0ull); vkDestroyFence(V.dev, fe, nullptr);
    vkDestroyBuffer(V.dev, stg, nullptr); gpu_free(sm);
    V.raw_fb->valid = true;
    return V.raw_fb;
}

/* ================================================================================================ */
/* debug readback (tests)                                                                            */
bool gxm_debug_readback(uint32_t data_addr, std::vector<uint8_t> *rgba, uint32_t *w, uint32_t *h) {
    vk_finish();
    auto it = V.colors.find(data_addr); if (it == V.colors.end()) return false;
    RImg *r = it->second; if (r->fmt != VK_FORMAT_R8G8B8A8_UNORM) return false;
    VkBuffer stg; VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO }; bi.size = (uint64_t)r->w * r->h * 4; bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    vkCreateBuffer(V.dev, &bi, nullptr, &stg); VkMemoryRequirements rq; vkGetBufferMemoryRequirements(V.dev, stg, &rq);
    Alloc sm = gpu_alloc(rq, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0, true); vkBindBufferMemory(V.dev, stg, sm.mem, sm.off);
    std::lock_guard<std::mutex> pl(V.pres_mu);
    VkCommandBuffer cb = V.pres_cb[1]; if (V.pres_cb_serial[1]) vk_wait_serial(V.pres_cb_serial[1]); vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo cbi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }; cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT; vkBeginCommandBuffer(cb, &cbi);
    VkImageMemoryBarrier b; vkc_fill_image_barrier(b, r->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VkBufferImageCopy rg{}; rg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; rg.imageExtent = { r->w, r->h, 1 };
    vkCmdCopyImageToBuffer(cb, r->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stg, 1, &rg);
    vkc_fill_image_barrier(b, r->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    vkEndCommandBuffer(cb);
    VkFence fe; VkFenceCreateInfo fi{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }; vkCreateFence(V.dev, &fi, nullptr, &fe);
    VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO }; si.commandBufferCount = 1; si.pCommandBuffers = &cb;
    { std::lock_guard<std::mutex> qk(V.queue_mu); vkQueueSubmit(V.queue, 1, &si, fe); }
    vkWaitForFences(V.dev, 1, &fe, VK_TRUE, ~0ull); vkDestroyFence(V.dev, fe, nullptr);
    rgba->assign(sm.mapped, sm.mapped + (size_t)r->w * r->h * 4); *w = r->w; *h = r->h;
    vkDestroyBuffer(V.dev, stg, nullptr); gpu_free(sm); return true;
}

void gxm_debug_pipeline_stats(uint32_t *total, uint32_t *failed) {
    *total = (uint32_t)s_pipes.size(); *failed = 0;
    for (auto &kv : s_pipes) if (!kv.second) (*failed)++;
}

bool gxm_debug_fetch_stats(uint32_t *dsb, uint32_t *fetch) {
    *dsb = (uint32_t)std::min<uint64_t>(UINT32_MAX, g_prof.dsb_draws.load(std::memory_order_relaxed));
    *fetch = (uint32_t)std::min<uint64_t>(UINT32_MAX, g_prof.fetch_draws.load(std::memory_order_relaxed));
    return V.dual_source_blend;
}

/* ================================================================================================ */
/* debug: dump every live color target as PPM (env GXM_DUMP_TARGETS=<comma list of present counts>, GXM_DUMP_DIR) */
static float half_to_float(uint16_t h) {
    uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023; float f;
    if (e == 0) f = ldexpf((float)m, -24); else if (e == 31) f = m ? NAN : INFINITY; else f = ldexpf((float)(m | 1024), (int)e - 25);
    return s ? -f : f;
}
void gxm_debug_dump_targets(uint64_t frame_no);
void gxm_debug_dump_targets(uint64_t frame_no) {
    static std::vector<uint64_t> list; static bool init = false; static std::string dir;
    if (!init) {
        init = true; const char *e = getenv("GXM_DUMP_TARGETS"); if (e) { const char *p = e; while (*p) { list.push_back(strtoull(p, nullptr, 10)); while (*p && *p != ',') p++; if (*p == ',') p++; } }
        const char *d = getenv("GXM_DUMP_DIR"); dir = d ? d : "gxm_dump";
    }
    static uint64_t last = ~0ull; if (frame_no == last || std::find(list.begin(), list.end(), frame_no) == list.end()) return; last = frame_no;
    vk_finish();
    float hdr_scale = getenv("GXM_DUMP_SCALE") ? (float)atof(getenv("GXM_DUMP_SCALE")) : 1.0f;
    for (auto &kv : V.depths) {   /* depth buffers: grayscale of the depth aspect, with min/max */
        RImg *r = kv.second; if (!r->valid || (r->fmt != VK_FORMAT_D32_SFLOAT && r->fmt != VK_FORMAT_D32_SFLOAT_S8_UINT)) continue;
        VkBuffer stg; VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO }; bi.size = (uint64_t)r->w * r->h * 4; bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        vkCreateBuffer(V.dev, &bi, nullptr, &stg); VkMemoryRequirements rq; vkGetBufferMemoryRequirements(V.dev, stg, &rq);
        Alloc sm = gpu_alloc(rq, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0, true); vkBindBufferMemory(V.dev, stg, sm.mem, sm.off);
        std::lock_guard<std::mutex> pl(V.pres_mu);
        VkCommandBuffer cb = V.pres_cb[1]; if (V.pres_cb_serial[1]) vk_wait_serial(V.pres_cb_serial[1]); vkResetCommandBuffer(cb, 0);
        VkCommandBufferBeginInfo cbi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }; cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT; vkBeginCommandBuffer(cb, &cbi);
        VkImageAspectFlags all = VK_IMAGE_ASPECT_DEPTH_BIT | (r->stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        VkImageMemoryBarrier b; vkc_fill_image_barrier(b, r->img, all, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        VkBufferImageCopy rg{}; rg.imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 }; rg.imageExtent = { r->w, r->h, 1 };
        vkCmdCopyImageToBuffer(cb, r->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stg, 1, &rg);
        vkc_fill_image_barrier(b, r->img, all, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        vkEndCommandBuffer(cb);
        VkFence fe; VkFenceCreateInfo fi{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }; vkCreateFence(V.dev, &fi, nullptr, &fe);
        VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO }; si.commandBufferCount = 1; si.pCommandBuffers = &cb;
        { std::lock_guard<std::mutex> qk(V.queue_mu); vkQueueSubmit(V.queue, 1, &si, fe); }
        vkWaitForFences(V.dev, 1, &fe, VK_TRUE, ~0ull); vkDestroyFence(V.dev, fe, nullptr);
        const float *d = (const float *)sm.mapped; float mn = 1e30f, mx = -1e30f; for (size_t i = 0; i < (size_t)r->w * r->h; i++) { mn = std::min(mn, d[i]); mx = std::max(mx, d[i]); }
        char path[512]; snprintf(path, sizeof path, "%s/f%llu_depth_%08x_%ux%u.ppm", dir.c_str(), (unsigned long long)frame_no, r->key, r->w, r->h);
        FILE *f = fopen(path, "wb");
        if (f) { fprintf(f, "P5%c%u %u%c255%c", 10, r->w, r->h, 10, 10); std::vector<uint8_t> row(r->w); float lo = mn, span = std::max(mx - mn, 1e-6f);
            for (uint32_t y = 0; y < r->h; y++) { for (uint32_t x = 0; x < r->w; x++) row[x] = (uint8_t)(255.0f * (d[(size_t)y * r->w + x] - lo) / span); fwrite(row.data(), 1, row.size(), f); } fclose(f); }
        GXM_LOGI("dump depth %s min %.6f max %.6f", path, mn, mx);
        vkDestroyBuffer(V.dev, stg, nullptr); gpu_free(sm);
    }
    for (auto &kv : V.colors) {
        RImg *r = kv.second; uint32_t bpp = 0;
        switch (r->fmt) { case VK_FORMAT_R8G8B8A8_UNORM: bpp = 4; break; case VK_FORMAT_R16G16B16A16_SFLOAT: bpp = 8; break; case VK_FORMAT_R8_UNORM: bpp = 1; break; case VK_FORMAT_R8G8_UNORM: bpp = 2; break;
                    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: bpp = 4; break; case VK_FORMAT_R16_SFLOAT: bpp = 2; break; case VK_FORMAT_R32_SFLOAT: bpp = 4; break; default: break; }
        if (!bpp) continue;
        VkBuffer stg; VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO }; bi.size = (uint64_t)r->w * r->h * bpp; bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        vkCreateBuffer(V.dev, &bi, nullptr, &stg); VkMemoryRequirements rq; vkGetBufferMemoryRequirements(V.dev, stg, &rq);
        Alloc sm = gpu_alloc(rq, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0, true); vkBindBufferMemory(V.dev, stg, sm.mem, sm.off);
        std::lock_guard<std::mutex> pl(V.pres_mu);
        VkCommandBuffer cb = V.pres_cb[1]; if (V.pres_cb_serial[1]) vk_wait_serial(V.pres_cb_serial[1]); vkResetCommandBuffer(cb, 0);
        VkCommandBufferBeginInfo cbi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }; cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT; vkBeginCommandBuffer(cb, &cbi);
        VkImageMemoryBarrier b; vkc_fill_image_barrier(b, r->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        if (!r->valid) b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        VkBufferImageCopy rg{}; rg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; rg.imageExtent = { r->w, r->h, 1 };
        vkCmdCopyImageToBuffer(cb, r->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stg, 1, &rg);
        vkc_fill_image_barrier(b, r->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        vkEndCommandBuffer(cb);
        VkFence fe; VkFenceCreateInfo fi{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }; vkCreateFence(V.dev, &fi, nullptr, &fe);
        VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO }; si.commandBufferCount = 1; si.pCommandBuffers = &cb;
        { std::lock_guard<std::mutex> qk(V.queue_mu); vkQueueSubmit(V.queue, 1, &si, fe); }
        vkWaitForFences(V.dev, 1, &fe, VK_TRUE, ~0ull); vkDestroyFence(V.dev, fe, nullptr);
        char path[512]; snprintf(path, sizeof path, "%s/f%llu_%08x_fmt%d_%ux%u.ppm", dir.c_str(), (unsigned long long)frame_no, kv.first, (int)r->fmt, r->w, r->h);
        FILE *f = fopen(path, "wb");
        if (f) {
            fprintf(f, "P6\n%u %u\n255\n", r->w, r->h); const uint8_t *src = sm.mapped; float mx[3] = { 0, 0, 0 };
            std::vector<uint8_t> row((size_t)r->w * 3);
            for (uint32_t y = 0; y < r->h; y++) {
                for (uint32_t x = 0; x < r->w; x++) {
                    const uint8_t *p = src + ((size_t)y * r->w + x) * bpp; float c[3] = { 0, 0, 0 };
                    switch (r->fmt) {
                    case VK_FORMAT_R8G8B8A8_UNORM: for (int k = 0; k < 3; k++) c[k] = p[k] / 255.0f; break;
                    case VK_FORMAT_R16G16B16A16_SFLOAT: for (int k = 0; k < 3; k++) { uint16_t h; memcpy(&h, p + 2 * k, 2); c[k] = half_to_float(h) * hdr_scale; mx[k] = std::max(mx[k], c[k]); } break;
                    case VK_FORMAT_R8_UNORM: c[0] = c[1] = c[2] = p[0] / 255.0f; break;
                    case VK_FORMAT_R8G8_UNORM: c[0] = p[0] / 255.0f; c[1] = p[1] / 255.0f; break;
                    case VK_FORMAT_R16_SFLOAT: { uint16_t h; memcpy(&h, p, 2); c[0] = c[1] = c[2] = half_to_float(h) * hdr_scale; break; }
                    case VK_FORMAT_R32_SFLOAT: { float v; memcpy(&v, p, 4); c[0] = c[1] = c[2] = v * hdr_scale; break; }
                    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: { uint32_t v; memcpy(&v, p, 4); c[0] = (v & 1023) / 1023.0f; c[1] = ((v >> 10) & 1023) / 1023.0f; c[2] = ((v >> 20) & 1023) / 1023.0f; break; }
                    default: break;
                    }
                    for (int k = 0; k < 3; k++) { float v = c[k] < 0 ? 0 : c[k] > 1 ? 1 : c[k]; row[x * 3 + k] = (uint8_t)(v * 255.0f + 0.5f); }
                }
                fwrite(row.data(), 1, row.size(), f);
            }
            fclose(f);
            if (r->fmt == VK_FORMAT_R16G16B16A16_SFLOAT) GXM_LOGI("dump %s (HDR max rgb %.2f %.2f %.2f, scale %.2f)", path, mx[0] / hdr_scale, mx[1] / hdr_scale, mx[2] / hdr_scale, hdr_scale); else GXM_LOGI("dump %s", path);
        }
        vkDestroyBuffer(V.dev, stg, nullptr); gpu_free(sm);
    }
}
