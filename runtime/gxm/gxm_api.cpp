/* gxm_api.cpp - the SceGxm import implementations (RtExport table rt_exports_gxm). */
#include "gxm_internal.h"
#include "gxm_nids.h"
#include <chrono>

extern void vk_build_vertex_input(VertexProgram &vp, const uint8_t *attrs, uint32_t attr_count, const uint8_t *streams, uint32_t stream_count);

/* ------------------------------------------------------------------------------------------------ */
/* guest handle table                                                                                */
/* ------------------------------------------------------------------------------------------------ */
enum { HT_CTX = 1, HT_RT, HT_SYNC, HT_PATCHER, HT_PROGRAM, HT_VP, HT_FP };
struct HandleRec { void *obj; int type; };
static std::unordered_map<uint32_t, HandleRec> s_handles;
static std::mutex s_hmu;
static uint32_t s_prog_ids = 1;

static uint32_t new_handle(void *obj, int type) {
    uint32_t g = rt_galloc(32, 16);
    if (!g) { static int warned; if (!warned++) rt_log(RT_LOG_ERROR, "GXM: runtime guest heap exhausted, cannot allocate a handle (type %d)", type); return 0; }
    memset(H(g), 0, 32); memcpy(H(g), &type, 4);
    std::lock_guard<std::mutex> lk(s_hmu); s_handles[g] = { obj, type }; return g;
}
/* Handle lookup runs for every sceGxmSet-or-Draw call (15+ per draw, from DrawThread and the visibility thread): a per-thread direct-mapped cache in front of the locked map
 * (invalidated by a generation counter that every free_handle bumps; a new handle can only reuse an address after a free) removes the global mutex + hash lookup from the hot path. */
static std::atomic<uint32_t> s_hgen{1};
struct HCache { uint32_t g; int type; void *obj; uint32_t gen; };
template <class T> static T *get_h(uint32_t g, int type) {
    static thread_local HCache hc[8];
    HCache &e = hc[(g >> 4) & 7]; const uint32_t gen = s_hgen.load(std::memory_order_acquire);
    if (e.g == g && e.gen == gen && e.type == type) return (T *)e.obj;
    std::lock_guard<std::mutex> lk(s_hmu);
    auto it = s_handles.find(g); if (it == s_handles.end() || it->second.type != type) return nullptr;
    e = { g, type, it->second.obj, gen }; return (T *)it->second.obj;
}
static void free_handle(uint32_t g) { std::lock_guard<std::mutex> lk(s_hmu); s_handles.erase(g); s_hgen.fetch_add(1, std::memory_order_release); }

#define CTXARG(i) get_h<Ctx>(ARG(i), HT_CTX)
#define NEED_INIT() do { if (!G.initialized) { RET(GXM_ERR_UNINITIALIZED); return; } } while (0)

static inline void setb(uint32_t &w, int lo, int n, uint32_t v) { uint32_t m = ((n >= 32) ? ~0u : ((1u << n) - 1u)) << lo; w = (w & ~m) | ((v << lo) & m); }
static inline uint32_t getb(uint32_t w, int lo, int n) { return (w >> lo) & ((n >= 32) ? ~0u : ((1u << n) - 1u)); }

/* ================================================================================================ */
/* init / contexts                                                                                   */
/* ================================================================================================ */
static void x_sceGxmInitialize(GuestCtx *c) {
    if (G.initialized) { RET(GXM_ERR_ALREADY_INITIALIZED); return; }
    g_gmem = c->mem;
    uint32_t p = ARG(0);
    if (!p) { RET(GXM_ERR_INVALID_POINTER); return; }
    G.init.flags = R32(c, p); G.init.max_pending = R32(c, p + 4); G.init.callback = R32(c, p + 8); G.init.cb_data_size = R32(c, p + 12); G.init.param_buf_size = R32(c, p + 16);
    if (G.init.max_pending == 0) G.init.max_pending = 2;
    if (!vk_init(G.init)) { GXM_LOGE("Vulkan init failed"); RET(GXM_ERR_UNSUPPORTED); return; }
    G.notif_region = rt_galloc(0x10000, 64); memset(H(G.notif_region), 0, 0x10000);
    display_init();
    G.initialized = true;
    GXM_LOGI("sceGxmInitialize: pending=%u callback=0x%08x dataSize=%u", G.init.max_pending, G.init.callback, G.init.cb_data_size);
    RET(0);
}
static void x_sceGxmTerminate(GuestCtx *c) {
    if (!G.initialized) { RET(GXM_ERR_UNINITIALIZED); return; }
    vk_finish(); display_shutdown(); G.initialized = false; RET(0);
}

static std::map<uint32_t, uint32_t> s_maps;
static void x_sceGxmMapMemory(GuestCtx *c) { std::lock_guard<std::mutex> lk(s_hmu); s_maps[ARG(0)] = ARG(1); RET(0); }
static void x_sceGxmUnmapMemory(GuestCtx *c) {
    uint32_t base = ARG(0), size = 0;
    { std::lock_guard<std::mutex> lk(s_hmu); auto it = s_maps.find(base); if (it != s_maps.end()) { size = it->second; s_maps.erase(it); } }
    if (size && G.initialized) vk_invalidate_range(base, size);
    RET(0);
}
static void x_sceGxmMapVertexUsseMemory(GuestCtx *c) { if (ARG(2)) W32(c, ARG(2), ARG(0) & 0x0FFFFFFFu); RET(0); }
static void x_sceGxmUnmapVertexUsseMemory(GuestCtx *c) { RET(0); }
static void x_sceGxmMapFragmentUsseMemory(GuestCtx *c) { if (ARG(2)) W32(c, ARG(2), ARG(0) & 0x0FFFFFFFu); RET(0); }
static void x_sceGxmUnmapFragmentUsseMemory(GuestCtx *c) { RET(0); }

static void x_sceGxmCreateContext(GuestCtx *c) {
    NEED_INIT();
    uint32_t p = ARG(0), out = ARG(1);
    if (!p || !out) { RET(GXM_ERR_INVALID_POINTER); return; }
    Ctx *cx = new Ctx();
    cx->vtx_ring_base = R32(c, p + 16); cx->vtx_ring_size = R32(c, p + 20);
    if (!cx->vtx_ring_base || cx->vtx_ring_size < 4096) { cx->vtx_ring_size = 1 << 20; cx->vtx_ring_base = rt_galloc(cx->vtx_ring_size, 64); }
    cx->guest = new_handle(cx, HT_CTX);
    W32(c, out, cx->guest); RET(0);
}
static void x_sceGxmDestroyContext(GuestCtx *c) { Ctx *cx = CTXARG(0); if (cx) { free_handle(ARG(0)); delete cx; } RET(0); }

static void x_sceGxmCreateRenderTarget(GuestCtx *c) {
    NEED_INIT();
    uint32_t p = ARG(0); if (!p || !ARG(1)) { RET(GXM_ERR_INVALID_POINTER); return; }
    RenderTargetObj *rt = new RenderTargetObj(); rt->flags = R32(c, p); rt->w = R16(c, p + 4); rt->h = R16(c, p + 6); rt->samples = R16(c, p + 10);
    W32(c, ARG(1), new_handle(rt, HT_RT)); RET(0);
}
static void x_sceGxmDestroyRenderTarget(GuestCtx *c) { auto *rt = get_h<RenderTargetObj>(ARG(0), HT_RT); if (rt) { free_handle(ARG(0)); delete rt; } RET(0); }
static void x_sceGxmGetRenderTargetMemSizes(GuestCtx *c) { if (ARG(1)) W32(c, ARG(1), 0x400); /* this game's SDK: 2 args (params, *hostMemSize); r2 is garbage */ RET(0); }

static void x_sceGxmSyncObjectCreate(GuestCtx *c) { SyncObj *s = new SyncObj(); W32(c, ARG(0), new_handle(s, HT_SYNC)); RET(0); }
static void x_sceGxmSyncObjectDestroy(GuestCtx *c) { auto *s = get_h<SyncObj>(ARG(0), HT_SYNC); if (s) { free_handle(ARG(0)); /* leak: the display thread may still reference it */ } RET(0); }

/* ================================================================================================ */
/* surfaces (guest struct layout is private to this implementation)                                  */
/*  color : w0 data, w1 width, w2 height, w3 stride, w4 format, w5 type, w6 gamma, w7 scale|regsize  */
/*  depth : w0 zls (format | force flags), w1 depthData, w2 stencilData, w3 bgDepth, w4 type|bgStencil<<8 */
/* ================================================================================================ */
static void x_sceGxmColorSurfaceInit(GuestCtx *c) {
    uint32_t s = ARG(0); if (!s) { RET(GXM_ERR_INVALID_POINTER); return; }
    memset(H(s), 0, 48);
    W32(c, s, ARG(8)); W32(c, s + 4, ARG(5)); W32(c, s + 8, ARG(6)); W32(c, s + 12, ARG(7)); W32(c, s + 16, ARG(1)); W32(c, s + 20, ARG(2)); W32(c, s + 24, 0);
    W32(c, s + 28, ARG(3) | (ARG(4) << 8)); W32(c, s + 44, 0x47585343u);
    RET(0);
}
static void x_sceGxmColorSurfaceSetGammaMode(GuestCtx *c) { uint32_t s = ARG(0); if (!s) { RET(GXM_ERR_INVALID_POINTER); return; } W32(c, s + 24, ARG(1)); GXM_LOGD("ColorSurfaceSetGammaMode(0x%08x, 0x%x)", R32(c, s), ARG(1)); RET(0); }
static void x_sceGxmDepthStencilSurfaceInit(GuestCtx *c) {
    uint32_t s = ARG(0); if (!s) { RET(GXM_ERR_INVALID_POINTER); return; }
    W32(c, s, ARG(1)); W32(c, s + 4, ARG(4)); W32(c, s + 8, ARG(5)); W32(c, s + 12, rt_f2u(1.0f)); W32(c, s + 16, ARG(2)); RET(0);
}
static void x_sceGxmDepthStencilSurfaceSetBackgroundDepth(GuestCtx *c) { uint32_t s = ARG(0); if (s) W32(c, s + 12, rt_f2u(c->vfp.f[0])); /* hard-float ABI */ }
static void x_sceGxmDepthStencilSurfaceSetBackgroundStencil(GuestCtx *c) { uint32_t s = ARG(0); if (s) W32(c, s + 16, (R32(c, s + 16) & ~0xFF00u) | ((ARG(1) & 0xFF) << 8)); }
static void x_sceGxmDepthStencilSurfaceSetForceLoadMode(GuestCtx *c) { uint32_t s = ARG(0); if (s) W32(c, s, (R32(c, s) & ~2u) | (ARG(1) & 2u)); }
static void x_sceGxmDepthStencilSurfaceSetForceStoreMode(GuestCtx *c) { uint32_t s = ARG(0); if (s) W32(c, s, (R32(c, s) & ~4u) | (ARG(1) & 4u)); }

static bool read_color(GuestCtx *c, uint32_t s, SurfaceDesc &d) {
    if (!s || R32(c, s + 44) != 0x47585343u) return false;
    d.data = R32(c, s); d.width = R32(c, s + 4); d.height = R32(c, s + 8); d.stride = R32(c, s + 12); d.format = R32(c, s + 16); d.type = R32(c, s + 20); d.gamma = R32(c, s + 24);
    d.scale_mode = R32(c, s + 28) & 0xFFu; d.valid = true; return true;
}
static bool read_depth(GuestCtx *c, uint32_t s, DepthDesc &d) {
    if (!s) return false;
    uint32_t z = R32(c, s); d.format = z & ~0x7u; d.flags = z & 7u; d.depth_data = R32(c, s + 4); d.stencil_data = R32(c, s + 8); d.bg_depth = rt_u2f(R32(c, s + 12));
    uint32_t bc = R32(c, s + 16); d.type = bc & 0xFF0000FFu; d.bg_stencil = (uint8_t)((bc >> 8) & 0xFF); d.valid = true; return true;
}

/* ================================================================================================ */
/* scenes                                                                                            */
/* ================================================================================================ */
static void x_sceGxmBeginScene(GuestCtx *c) {
    NEED_INIT();
    Ctx *cx = CTXARG(0); if (!cx) { RET(GXM_ERR_INVALID_POINTER); return; }
    if (cx->in_scene) { RET(GXM_ERR_WITHIN_SCENE); return; }
    auto *rt = get_h<RenderTargetObj>(ARG(2), HT_RT);
    SyncObj *vs = ARG(4) ? get_h<SyncObj>(ARG(4), HT_SYNC) : nullptr, *fs = ARG(5) ? get_h<SyncObj>(ARG(5), HT_SYNC) : nullptr;
    SurfaceDesc cd; DepthDesc dd;
    if (!read_color(c, ARG(6), cd)) {
        /* depth-only scene: render into a hidden color target sized like the render target */
        cd.width = rt ? rt->w : 960; cd.height = rt ? rt->h : 544; cd.format = 0; cd.valid = true;
        cd.data = 0xF0000000u | ((cd.width & 0xFFFu) << 12) | (cd.height & 0xFFFu);   /* key per size: the game alternates shadow-map sizes, one shared key would recreate the image every scene */
    }
    read_depth(c, ARG(7), dd);
    cx->fp_enable = true;
    if (!vk_begin_scene(*cx, rt, cd, dd, vs, fs)) { RET(GXM_ERR_DRIVER); return; }
    RET(0);
}
static void x_sceGxmEndScene(GuestCtx *c) {
    Ctx *cx = CTXARG(0); if (!cx) { RET(GXM_ERR_INVALID_POINTER); return; }
    if (!cx->in_scene) { RET(GXM_ERR_NOT_WITHIN_SCENE); return; }
    Notif vn, fn;
    if (ARG(1)) { vn.address = R32(c, ARG(1)); vn.value = R32(c, ARG(1) + 4); }
    if (ARG(2)) { fn.address = R32(c, ARG(2)); fn.value = R32(c, ARG(2) + 4); }
    vk_end_scene(*cx, vn, fn); RET(0);
}
static void x_sceGxmFinish(GuestCtx *c) { (void)c; vk_finish(); }
static void x_sceGxmGetNotificationRegion(GuestCtx *c) { RET(G.notif_region); }
static void x_sceGxmNotificationWait(GuestCtx *c) {
    uint32_t n = ARG(0); if (!n) { RET(GXM_ERR_INVALID_POINTER); return; }
    uint32_t addr = R32(c, n), val = R32(c, n + 4);
    uint64_t t0 = rt_time_us(); bool warned = false;
    while (true) {
        std::atomic_thread_fence(std::memory_order_acquire);
        uint32_t cur; memcpy(&cur, H(addr), 4);
        if (cur == val) break;
        if (!warned && rt_time_us() - t0 > 5000000ull) { GXM_LOGW("NotificationWait(0x%08x == %u) taking > 5s (cur %u)", addr, val, cur); warned = true; }
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    RET(0);
}

/* ================================================================================================ */
/* state                                                                                             */
/* ================================================================================================ */
static void x_sceGxmSetVertexProgram(GuestCtx *c) { Ctx *cx = CTXARG(0); if (cx) cx->vp = get_h<VertexProgram>(ARG(1), HT_VP); }
static void x_sceGxmSetFragmentProgram(GuestCtx *c) { Ctx *cx = CTXARG(0); if (cx) cx->fp = get_h<FragmentProgram>(ARG(1), HT_FP); }
static void x_sceGxmSetVertexStream(GuestCtx *c) { Ctx *cx = CTXARG(0); if (!cx || ARG(1) >= GXM_MAX_STREAMS) { RET(GXM_ERR_INVALID_VALUE); return; } cx->streams[ARG(1)] = ARG(2); RET(0); }
static void x_sceGxmSetVertexUniformBuffer(GuestCtx *c) { Ctx *cx = CTXARG(0); if (!cx || ARG(1) >= GXM_DEFAULT_UB) { RET(GXM_ERR_INVALID_VALUE); return; } cx->ub[0][ARG(1)] = ARG(2); RET(0); }
static void x_sceGxmSetFragmentUniformBuffer(GuestCtx *c) { Ctx *cx = CTXARG(0); if (!cx || ARG(1) >= GXM_DEFAULT_UB) { RET(GXM_ERR_INVALID_VALUE); return; } cx->ub[1][ARG(1)] = ARG(2); RET(0); }
static int set_tex(GuestCtx *c, bool vertex) {
    Ctx *cx = CTXARG(0); if (!cx || ARG(1) >= GXM_MAX_TEX) return GXM_ERR_INVALID_VALUE;
    uint32_t t = ARG(2); cx->tex_gen++;
    if (!t) { (vertex ? cx->vtex_set : cx->ftex_set)[ARG(1)] = false; return 0; }
    memcpy((vertex ? cx->vtex : cx->ftex)[ARG(1)], H(t), 16); (vertex ? cx->vtex_set : cx->ftex_set)[ARG(1)] = true; return 0;
}
static void x_sceGxmSetFragmentTexture(GuestCtx *c) { RET(set_tex(c, false)); }
static void x__sceGxmSetVertexTexture(GuestCtx *c) { RET(set_tex(c, true)); }
static void x_sceGxmSetViewport(GuestCtx *c) {
    Ctx *cx = CTXARG(0); if (!cx) return;
    /* Vita ABI is hard-float: float args arrive in s0..s5 (ctx in r0) */
    cx->vx_off = c->vfp.f[0]; cx->vx_sc = c->vfp.f[1]; cx->vy_off = c->vfp.f[2]; cx->vy_sc = c->vfp.f[3]; cx->vz_off = c->vfp.f[4]; cx->vz_sc = c->vfp.f[5]; cx->viewport_set = true;
}
static void x_sceGxmSetRegionClip(GuestCtx *c) { Ctx *cx = CTXARG(0); if (!cx) return; cx->rc_mode = ARG(1); cx->rc_x0 = ARG(2); cx->rc_y0 = ARG(3); cx->rc_x1 = ARG(4); cx->rc_y1 = ARG(5); }
static void x_sceGxmSetCullMode(GuestCtx *c) { Ctx *cx = CTXARG(0); if (cx) cx->cull = ARG(1); }
static void x_sceGxmSetFrontPolygonMode(GuestCtx *c) { Ctx *cx = CTXARG(0); if (cx) cx->poly_front = ARG(1); }
static void x_sceGxmSetBackPolygonMode(GuestCtx *c) { Ctx *cx = CTXARG(0); if (cx) cx->poly_back = ARG(1); }
static void x_sceGxmSetFrontDepthFunc(GuestCtx *c) { Ctx *cx = CTXARG(0); if (cx) cx->depth_func = ARG(1); }
static void x_sceGxmSetFrontDepthWriteEnable(GuestCtx *c) { Ctx *cx = CTXARG(0); if (cx) cx->depth_write = ARG(1); }
static void x_sceGxmSetFrontDepthBias(GuestCtx *c) { Ctx *cx = CTXARG(0); if (cx) { cx->bias_factor = (int)ARG(1); cx->bias_units = (int)ARG(2); } }
static void x_sceGxmSetFrontStencilFunc(GuestCtx *c) {
    Ctx *cx = CTXARG(0); if (!cx) return;
    cx->stencil.func = ARG(1); cx->stencil.fail = ARG(2); cx->stencil.zfail = ARG(3); cx->stencil.zpass = ARG(4); cx->stencil.cmask = (uint8_t)ARG(5); cx->stencil.wmask = (uint8_t)ARG(6);
}
static void x_sceGxmSetFrontStencilRef(GuestCtx *c) { Ctx *cx = CTXARG(0); if (cx) cx->stencil.ref = ARG(1); }
static void x_sceGxmSetFrontFragmentProgramEnable(GuestCtx *c) { Ctx *cx = CTXARG(0); if (cx) cx->fp_enable = (ARG(1) & GXM_FRAGPROG_DISABLED) == 0; }
static void x_sceGxmSetFrontVisibilityTestEnable(GuestCtx *c) { Ctx *cx = CTXARG(0); if (cx) cx->vis_enable = (ARG(1) & GXM_VIS_ENABLED) != 0; }
static void x_sceGxmSetFrontVisibilityTestIndex(GuestCtx *c) { Ctx *cx = CTXARG(0); if (cx) cx->vis_index = ARG(1); }
static void x_sceGxmSetFrontVisibilityTestOp(GuestCtx *c) { Ctx *cx = CTXARG(0); if (cx) cx->vis_op = ARG(1); }
static void x_sceGxmSetVisibilityBuffer(GuestCtx *c) { Ctx *cx = CTXARG(0); if (!cx) { RET(GXM_ERR_INVALID_POINTER); return; } cx->vis_buffer = ARG(1); cx->vis_stride = ARG(2); RET(0); }

static void x_sceGxmDraw(GuestCtx *c) {
    Ctx *cx = CTXARG(0); if (!cx) { RET(GXM_ERR_INVALID_POINTER); return; }
    RET(vk_draw(*cx, ARG(1), ARG(2), ARG(3), ARG(4)));
}

static int reserve_default(GuestCtx *c, bool frag) {
    Ctx *cx = CTXARG(0); uint32_t out = ARG(1);
    if (!cx || !out) return GXM_ERR_INVALID_POINTER;
    Program *p = frag ? (cx->fp ? cx->fp->prog : nullptr) : (cx->vp ? cx->vp->prog : nullptr);
    if (!p) return GXM_ERR_NULL_PROGRAM;
    uint32_t bytes = (p->default_words * 4 + 15) & ~15u;
    if (!bytes) { W32(c, out, 0); cx->ub[frag][GXM_DEFAULT_UB] = 0; return 0; }
    if (cx->vtx_ring_pos + bytes > cx->vtx_ring_size) cx->vtx_ring_pos = 0;
    uint32_t a = cx->vtx_ring_base + cx->vtx_ring_pos; cx->vtx_ring_pos += bytes;
    memset(H(a), 0, bytes);
    cx->ub[frag][GXM_DEFAULT_UB] = a; W32(c, out, a); return 0;
}
static void x_sceGxmReserveVertexDefaultUniformBuffer(GuestCtx *c) { RET(reserve_default(c, false)); }
static void x_sceGxmReserveFragmentDefaultUniformBuffer(GuestCtx *c) { RET(reserve_default(c, true)); }

/* ---- uniform data ---- */
static uint16_t f2h(float f) {
    uint32_t x; memcpy(&x, &f, 4); uint32_t s = (x >> 16) & 0x8000, e = (x >> 23) & 0xFF, m = x & 0x7FFFFF;
    if (e == 255) return (uint16_t)(s | 0x7C00 | (m ? 0x200 : 0));
    int ne = (int)e - 127 + 15;
    if (ne >= 31) return (uint16_t)(s | 0x7C00);
    if (ne <= 0) { if (ne < -10) return (uint16_t)s; m |= 0x800000; int sh = 14 - ne; return (uint16_t)(s | ((m + (1u << (sh - 1))) >> sh)); }
    return (uint16_t)(s | (ne << 10) | ((m + 0x1000) >> 13));
}
static void x_sceGxmSetUniformDataF(GuestCtx *c) {
    uint32_t ub = ARG(0), pg = ARG(1), coff = ARG(2), ccount = ARG(3), src = ARG(4);
    if (!ub || !pg || !src) { RET(GXM_ERR_INVALID_POINTER); return; }
    const GxpParam *pa = (const GxpParam *)H(pg);
    if (pa->category() != GXM_PARAM_UNIFORM) { RET(GXM_ERR_INVALID_VALUE); return; }
    { static const char *want = getenv("GXM_TRACE_UNIFORM");   /* substring of a parameter name */
      if (want && strstr(pa->name(), want)) { const float *f = (const float *)H(src); GXM_LOGI("SetUniformDataF %s off=%u cnt=%u: %g %g %g %g (lr=0x%08x)", pa->name(), coff, ccount, ccount > 0 ? f[0] : 0, ccount > 1 ? f[1] : 0, ccount > 2 ? f[2] : 0, ccount > 3 ? f[3] : 0, c->r[14]); } }
    const float *sf = (const float *)H(src);
    int type = pa->type();
    int csz = (type == GXM_PT_F32 || type == GXM_PT_U32 || type == GXM_PT_S32) ? 4 : (type == GXM_PT_F16 || type == GXM_PT_U16 || type == GXM_PT_S16) ? 2 : (type == GXM_PT_U8 || type == GXM_PT_S8) ? 1 : 4;
    uint8_t conv_stack[1056]; std::vector<uint8_t> conv_heap;   /* no heap allocation for the usual small uniform updates */
    const size_t conv_n = (size_t)ccount * 4 + 16; uint8_t *conv = conv_n <= sizeof conv_stack ? conv_stack : (conv_heap.resize(conv_n), conv_heap.data());
    auto put = [&](uint32_t i, float v) {   /* convert float input to the parameter's native type */
        switch (type) {
        case GXM_PT_F32: memcpy(&conv[(size_t)i * 4], &v, 4); break;
        case GXM_PT_F16: { uint16_t h = f2h(v); memcpy(&conv[(size_t)i * 2], &h, 2); break; }
        case GXM_PT_U32: { uint32_t x = (uint32_t)v; memcpy(&conv[(size_t)i * 4], &x, 4); break; }
        case GXM_PT_S32: { int32_t x = (int32_t)v; memcpy(&conv[(size_t)i * 4], &x, 4); break; }
        case GXM_PT_U16: { uint16_t x = (uint16_t)v; memcpy(&conv[(size_t)i * 2], &x, 2); break; }
        case GXM_PT_S16: { int16_t x = (int16_t)v; memcpy(&conv[(size_t)i * 2], &x, 2); break; }
        case GXM_PT_U8: conv[i] = (uint8_t)v; break;
        case GXM_PT_S8: conv[i] = (uint8_t)(int8_t)v; break;
        default: memcpy(&conv[(size_t)i * 4], &v, 4); break;
        }
    };
    if (type == GXM_PT_F32) memcpy(conv, sf, (size_t)ccount * 4); else for (uint32_t i = 0; i < ccount; i++) put(i, sf[i]);
    uint8_t *dst = H(ub) + (uint64_t)pa->resource_index * 4;
    int comps = pa->comps() ? pa->comps() : 1;
    if (pa->array_size <= 1 || comps == 1) {
        if (comps == 1) csz = 4;     /* scalars occupy a full word */
        if (comps == 1 && type != GXM_PT_F32) {   /* re-expand to 32-bit */
            for (uint32_t i = 0; i < ccount; i++) {
                uint32_t w = 0;
                switch (type) { case GXM_PT_F16: { uint16_t h = f2h(sf[i]); w = h; break; } case GXM_PT_U16: w = (uint16_t)sf[i]; break; case GXM_PT_S16: w = (uint32_t)(int32_t)(int16_t)sf[i]; break;
                    case GXM_PT_U8: w = (uint8_t)sf[i]; break; case GXM_PT_S8: w = (uint32_t)(int32_t)(int8_t)sf[i]; break; case GXM_PT_U32: w = (uint32_t)sf[i]; break; case GXM_PT_S32: w = (uint32_t)(int32_t)sf[i]; break; default: memcpy(&w, &sf[i], 4); }
                memcpy(dst + (uint64_t)(coff + i) * 4, &w, 4);
            }
        } else memcpy(dst + (uint64_t)coff * csz, conv, (size_t)ccount * csz);
    } else {
        uint32_t esize = comps * csz, pad = 0; bool isf = (type == GXM_PT_F32 || type == GXM_PT_F16);
        if (isf) { if (esize & 7) pad = 8 - (esize & 7); } else if (esize & 3) pad = 4 - (esize & 3);
        uint32_t vec0 = coff / comps, in0 = coff % comps; uint8_t *d = dst + (uint64_t)vec0 * (esize + pad) + in0 * csz;
        uint32_t left = ccount, remain = comps - in0; const uint8_t *s = conv;
        while (left > 0) {
            uint32_t n = std::min(left, remain); memcpy(d, s, (size_t)n * csz);
            d += (size_t)n * csz + pad; s += (size_t)n * csz; left -= n; remain = comps;
        }
    }
    RET(0);
}

/* ================================================================================================ */
/* programs                                                                                          */
/* ================================================================================================ */
static void x_sceGxmProgramCheck(GuestCtx *c) { uint32_t p = ARG(0); if (!p) RET(GXM_ERR_INVALID_POINTER); else if (!gxp_valid(H(p))) RET(GXM_ERR_NULL_PROGRAM); else RET(0); }
static void x_sceGxmProgramGetParameterCount(GuestCtx *c) { uint32_t p = ARG(0); RET(p ? ((const GxpHeader *)H(p))->parameter_count : 0); }
static void x_sceGxmProgramGetParameter(GuestCtx *c) {
    uint32_t p = ARG(0); if (!p) { RET(0); return; }
    const GxpHeader *h = (const GxpHeader *)H(p); const GxpParam *pa = gxp_param(h, ARG(1));
    RET(pa ? p + (uint32_t)((const uint8_t *)pa - (const uint8_t *)h) : 0);
}
static void x_sceGxmProgramFindParameterByName(GuestCtx *c) {
    uint32_t p = ARG(0), n = ARG(1); if (!p || !n) { RET(0); return; }
    const GxpHeader *h = (const GxpHeader *)H(p);
    for (uint32_t i = 0; i < h->parameter_count; i++) { const GxpParam *pa = gxp_param(h, i); if (pa && !strcmp(pa->name(), (const char *)H(n))) { RET(p + (uint32_t)((const uint8_t *)pa - (const uint8_t *)h)); return; } }
    RET(0);
}
static void x__sceGxmProgramFindParameterBySemantic(GuestCtx *c) {
    uint32_t p = ARG(0); if (!p) { RET(0); return; }
    const GxpHeader *h = (const GxpHeader *)H(p);
    for (uint32_t i = 0; i < h->parameter_count; i++) {
        const GxpParam *pa = gxp_param(h, i);
        if (pa && pa->semantic == ARG(1) && pa->semantic_index == ARG(2)) { RET(p + (uint32_t)((const uint8_t *)pa - (const uint8_t *)h)); return; }
    }
    RET(0);
}
static void x_sceGxmProgramParameterGetCategory(GuestCtx *c) { RET(((const GxpParam *)H(ARG(0)))->category()); }
static void x_sceGxmProgramParameterGetResourceIndex(GuestCtx *c) { RET(((const GxpParam *)H(ARG(0)))->resource_index); }
static void x_sceGxmProgramParameterIsRegFormat(GuestCtx *c) {
    uint32_t p = ARG(0); const GxpParam *pa = (const GxpParam *)H(ARG(1));
    const GxpHeader *h = (const GxpHeader *)H(p);
    if ((h->program_flags & 1) || pa->category() != GXM_PARAM_ATTRIBUTE || !h->varyings_offset) { RET(0); return; }
    const GxpVaryings *v = (const GxpVaryings *)((const uint8_t *)&h->varyings_offset + h->varyings_offset);
    RET(pa->resource_index < 64 && ((v->untyped_pa_regs >> pa->resource_index) & 1) ? 1 : 0);
}
static void x_sceGxmProgramGetDefaultUniformBufferSize(GuestCtx *c) { uint32_t p = ARG(0); RET(p ? ((const GxpHeader *)H(p))->default_uniform_buffer_count * 4 : 0); }

/* ---- shader patcher ---- */
static void x_sceGxmShaderPatcherCreate(GuestCtx *c) { NEED_INIT(); if (!ARG(0) || !ARG(1)) { RET(GXM_ERR_INVALID_POINTER); return; } W32(c, ARG(1), new_handle(new int(1), HT_PATCHER)); RET(0); }
static void x_sceGxmShaderPatcherRegisterProgram(GuestCtx *c) {
    uint32_t pg = ARG(1), out = ARG(2);
    if (!pg || !out) { RET(GXM_ERR_INVALID_POINTER); return; }
    Program *pr = gxp_register(pg);
    if (!pr) { RET(GXM_ERR_NULL_PROGRAM); return; }
    W32(c, out, new_handle(pr, HT_PROGRAM)); RET(0);
}
static void x_sceGxmShaderPatcherCreateVertexProgram(GuestCtx *c) {
    Program *pr = get_h<Program>(ARG(1), HT_PROGRAM); uint32_t out = ARG(6);
    if (!pr || !out) { RET(GXM_ERR_INVALID_POINTER); return; }
    VertexProgram *vp = new VertexProgram(); vp->prog = pr; vp->id = s_prog_ids++;
    uint32_t na = ARG(3), ns = ARG(5);
    vk_build_vertex_input(*vp, ARG(2) ? H(ARG(2)) : nullptr, ARG(2) ? na : 0, ARG(4) ? H(ARG(4)) : nullptr, ARG(4) ? ns : 0);
    uint32_t hv = new_handle(vp, HT_VP); if (!hv) { delete vp; RET(GXM_ERR_OUT_OF_MEMORY); return; }
    W32(c, out, hv); RET(0);
}
/* The game calls CreateFragmentProgram for (nearly) every draw; the real SDK returns the same refcounted object for identical parameters.
 * A new handle (32 bytes of the 16 MB runtime guest heap) per call exhausted that heap after ~3 minutes, the next rt_galloc returned 0
 * and the memset at guest address 0 crashed (S25+ crash report). Dedupe by (program, output format, msaa, blend word). */
struct FpKey { uint32_t prog, fmt, msaa, blend; bool operator==(const FpKey &o) const { return prog == o.prog && fmt == o.fmt && msaa == o.msaa && blend == o.blend; } };
struct FpKeyHash { size_t operator()(const FpKey &k) const { uint64_t h = k.prog * 0x9E3779B97F4A7C15ull; h ^= (k.fmt + 0x7F4A7C15u) * 0xC2B2AE3D27D4EB4Full; h ^= ((uint64_t)k.msaa << 32 | k.blend) * 0x165667B19E3779F9ull; return (size_t)(h ^ (h >> 29)); } };
static std::unordered_map<FpKey, uint32_t, FpKeyHash> s_fp_cache;
static void x_sceGxmShaderPatcherCreateFragmentProgram(GuestCtx *c) {
    Program *pr = get_h<Program>(ARG(1), HT_PROGRAM); uint32_t out = ARG(6);
    if (!pr || !out) { RET(GXM_ERR_INVALID_POINTER); return; }
    FpKey key = { ARG(1), ARG(2), ARG(3) | (ARG(4) ? 0x80000000u : 0u), ARG(4) ? R32(c, ARG(4)) : 0u };
    {   std::lock_guard<std::mutex> lk(s_hmu);
        auto it = s_fp_cache.find(key);
        if (it != s_fp_cache.end() && s_handles.count(it->second)) { W32(c, out, it->second); RET(0); return; } }
    FragmentProgram *fp = new FragmentProgram(); fp->prog = pr; fp->id = s_prog_ids++; fp->out_fmt = ARG(2); fp->msaa = ARG(3);
    if (ARG(4)) {
        uint32_t b = R32(c, ARG(4)); fp->blend.valid = true;
        fp->blend.color_mask = b & 0xFF; fp->blend.color_func = (b >> 8) & 15; fp->blend.alpha_func = (b >> 12) & 15; fp->blend.color_src = (b >> 16) & 15; fp->blend.color_dst = (b >> 20) & 15;
        fp->blend.alpha_src = (b >> 24) & 15; fp->blend.alpha_dst = (b >> 28) & 15;
    }
    uint32_t hnd = new_handle(fp, HT_FP);
    if (!hnd) { delete fp; RET(GXM_ERR_OUT_OF_MEMORY); return; }
    { std::lock_guard<std::mutex> lk(s_hmu); s_fp_cache[key] = hnd; }
    W32(c, out, hnd); RET(0);
}

/* ================================================================================================ */
/* textures                                                                                          */
/* ================================================================================================ */
static uint32_t *TW(GuestCtx *c, uint32_t t) { return (uint32_t *)H(t); (void)c; }
static int tex_init_common(GuestCtx *c, uint32_t type, uint32_t strided_bytes) {
    uint32_t t = ARG(0), data = ARG(1), fmt = ARG(2), w = ARG(3), h = ARG(4), mip = ARG(5);
    if (!t) return GXM_ERR_INVALID_POINTER;
    uint32_t *cw = TW(c, t);
    if (w > 4096 || h > 4096 || (type != GXM_TT_LINEAR_STRIDED && mip > 13)) return GXM_ERR_INVALID_VALUE;
    memset(cw, 0, 16);
    if (type == GXM_TT_LINEAR_STRIDED) {
        if (strided_bytes & 3) return GXM_ERR_INVALID_ALIGNMENT;
        if (strided_bytes < 4 || strided_bytes > 131072) return GXM_ERR_INVALID_VALUE;
        uint32_t s = (strided_bytes >> 2) - 1;
        setb(cw[0], 9, 1, s & 1); setb(cw[0], 10, 2, (s >> 1) & 3); setb(cw[0], 17, 4, (s >> 3) & 15); setb(cw[0], 21, 6, (s >> 7) & 63); setb(cw[0], 1, 2, s >> 13);
        setb(cw[0], 12, 2, 0); setb(cw[0], 3, 3, 2); setb(cw[0], 6, 3, 2); setb(cw[0], 31, 1, fmt >> 31);
        setb(cw[1], 0, 12, h - 1); setb(cw[1], 12, 12, w - 1);
    } else {
        setb(cw[0], 17, 4, std::min<uint32_t>(15, mip - 1)); setb(cw[0], 31, 1, fmt >> 31); setb(cw[0], 21, 6, 31); setb(cw[0], 3, 3, 2); setb(cw[0], 6, 3, 2);
        if (type == GXM_TT_SWIZZLED || type == GXM_TT_CUBE) {
            if (!w || !h) return GXM_ERR_INVALID_VALUE;
            auto lg = [](uint32_t v) { uint32_t n = 0; while (v > 1) { v >>= 1; n++; } return n; };
            setb(cw[1], 0, 4, lg(h)); setb(cw[1], 16, 4, lg(w));
        } else { setb(cw[1], 0, 12, h - 1); setb(cw[1], 12, 12, w - 1); }
    }
    setb(cw[1], 24, 5, (fmt >> 24) & 0x1F); setb(cw[1], 29, 3, type >> 29);
    cw[2] = data & ~3u; setb(cw[3], 28, 3, (fmt >> 12) & 7); setb(cw[3], 31, 1, 1);
    return 0;
}
static void x_sceGxmTextureInitLinear(GuestCtx *c) { RET(tex_init_common(c, GXM_TT_LINEAR, 0)); }
static void x_sceGxmTextureInitLinearStrided(GuestCtx *c) { RET(tex_init_common(c, GXM_TT_LINEAR_STRIDED, ARG(5))); }
static void x_sceGxmTextureInitSwizzled(GuestCtx *c) {
    uint32_t w = ARG(3), h = ARG(4); if (!w || !h || (w & (w - 1)) || (h & (h - 1))) { RET(GXM_ERR_INVALID_ALIGNMENT); return; }
    RET(tex_init_common(c, GXM_TT_SWIZZLED, 0));
}
static void x_sceGxmTextureInitTiled(GuestCtx *c) { RET(tex_init_common(c, GXM_TT_TILED, 0)); }
static void x_sceGxmTextureSetData(GuestCtx *c) { uint32_t t = ARG(0); if (!t) { RET(GXM_ERR_INVALID_POINTER); return; } uint32_t *cw = TW(c, t); cw[2] = (cw[2] & 3u) | (ARG(1) & ~3u); RET(0); }
static void x_sceGxmTextureSetMinFilter(GuestCtx *c) { uint32_t t = ARG(0); if (!t) { RET(GXM_ERR_INVALID_POINTER); return; } uint32_t *cw = TW(c, t); if (getb(cw[1], 29, 3) == (GXM_TT_LINEAR_STRIDED >> 29)) { RET(GXM_ERR_UNSUPPORTED); return; } setb(cw[0], 10, 2, ARG(1)); RET(0); }
static void x_sceGxmTextureSetMagFilter(GuestCtx *c) { uint32_t t = ARG(0); if (!t) { RET(GXM_ERR_INVALID_POINTER); return; } setb(TW(c, t)[0], 12, 2, ARG(1)); RET(0); }
static void x_sceGxmTextureSetMipFilter(GuestCtx *c) { uint32_t t = ARG(0); if (!t) { RET(GXM_ERR_INVALID_POINTER); return; } uint32_t *cw = TW(c, t); if (getb(cw[1], 29, 3) == (GXM_TT_LINEAR_STRIDED >> 29)) { RET(GXM_ERR_UNSUPPORTED); return; } setb(cw[0], 9, 1, ARG(1) ? 1 : 0); RET(0); }
static void x_sceGxmTextureSetLodBias(GuestCtx *c) { uint32_t t = ARG(0); if (!t) { RET(GXM_ERR_INVALID_POINTER); return; } if (ARG(1) > 63) { RET(GXM_ERR_INVALID_VALUE); return; } uint32_t *cw = TW(c, t); if (getb(cw[1], 29, 3) == (GXM_TT_LINEAR_STRIDED >> 29)) { RET(GXM_ERR_UNSUPPORTED); return; } setb(cw[0], 21, 6, ARG(1)); RET(0); }
static void x_sceGxmTextureSetGammaMode(GuestCtx *c) { uint32_t t = ARG(0); if (!t) { RET(GXM_ERR_INVALID_POINTER); return; } setb(TW(c, t)[0], 27, 2, ARG(1) >> 27); RET(0); }
static void x_sceGxmTextureSetUAddrModeSafe(GuestCtx *c) { uint32_t t = ARG(0); if (!t) { RET(GXM_ERR_INVALID_POINTER); return; } setb(TW(c, t)[0], 6, 3, ARG(1)); RET(0); }
static void x_sceGxmTextureSetVAddrModeSafe(GuestCtx *c) { uint32_t t = ARG(0); if (!t) { RET(GXM_ERR_INVALID_POINTER); return; } setb(TW(c, t)[0], 3, 3, ARG(1)); RET(0); }
static void x_sceGxmTextureGetData(GuestCtx *c) { uint32_t t = ARG(0); RET(t ? (TW(c, t)[2] & ~3u) : 0); }
static void x_sceGxmTextureGetFormat(GuestCtx *c) { uint32_t t = ARG(0); if (!t) { RET(0); return; } uint32_t *cw = TW(c, t); RET((getb(cw[1], 24, 5) << 24) | (getb(cw[0], 31, 1) << 31) | (getb(cw[3], 28, 3) << 12)); }
static void x_sceGxmTextureGetWidth(GuestCtx *c) { uint32_t t = ARG(0); if (!t) { RET(0); return; } TexInfo ti; tex_parse(TW(c, t), ti); RET(ti.width); }
static void x_sceGxmTextureGetHeight(GuestCtx *c) { uint32_t t = ARG(0); if (!t) { RET(0); return; } TexInfo ti; tex_parse(TW(c, t), ti); RET(ti.height); }
static void x_sceGxmTextureGetMipmapCountUnsafe(GuestCtx *c) { uint32_t t = ARG(0); RET(t ? ((getb(TW(c, t)[0], 17, 4) + 1) & 15) : 0); }

/* ================================================================================================ */
/* display queue / sceDisplay                                                                        */
/* ================================================================================================ */
static void x_sceGxmDisplayQueueAddEntry(GuestCtx *c) {
    NEED_INIT();
    SyncObj *old = get_h<SyncObj>(ARG(0), HT_SYNC), *nw = get_h<SyncObj>(ARG(1), HT_SYNC);
    display_add_entry(old, nw, ARG(2)); RET(0);
}
static void x_sceGxmDisplayQueueFinish(GuestCtx *c) { display_queue_finish(); RET(0); }
static void x_sceDisplaySetFrameBuf(GuestCtx *c) { display_set_framebuf(c, ARG(0), ARG(1)); RET(0); }
static void x_sceDisplayWaitSetFrameBufMulti(GuestCtx *c) { display_wait_vblank(ARG(0)); RET(0); }
static void x_sceDisplayWaitSetFrameBuf(GuestCtx *c) { display_wait_displayed(); RET(0); }

/* ================================================================================================ */
#define X(n) { GXM_NID_##n, #n, x_##n }
extern "C" const RtExport rt_exports_gxm[] = {
    X(sceGxmInitialize), X(sceGxmTerminate), X(sceGxmMapMemory), X(sceGxmUnmapMemory), X(sceGxmMapVertexUsseMemory), X(sceGxmUnmapVertexUsseMemory),
    X(sceGxmMapFragmentUsseMemory), X(sceGxmUnmapFragmentUsseMemory), X(sceGxmCreateContext), X(sceGxmDestroyContext), X(sceGxmCreateRenderTarget),
    X(sceGxmDestroyRenderTarget), X(sceGxmGetRenderTargetMemSizes), X(sceGxmSyncObjectCreate), X(sceGxmSyncObjectDestroy), X(sceGxmColorSurfaceInit),
    X(sceGxmColorSurfaceSetGammaMode), X(sceGxmDepthStencilSurfaceInit), X(sceGxmDepthStencilSurfaceSetBackgroundDepth), X(sceGxmDepthStencilSurfaceSetBackgroundStencil),
    X(sceGxmDepthStencilSurfaceSetForceLoadMode), X(sceGxmDepthStencilSurfaceSetForceStoreMode), X(sceGxmBeginScene), X(sceGxmEndScene), X(sceGxmFinish),
    X(sceGxmGetNotificationRegion), X(sceGxmNotificationWait), X(sceGxmSetVertexProgram), X(sceGxmSetFragmentProgram), X(sceGxmSetVertexStream),
    X(sceGxmSetVertexUniformBuffer), X(sceGxmSetFragmentUniformBuffer), X(sceGxmSetFragmentTexture), X(_sceGxmSetVertexTexture), X(sceGxmSetViewport),
    X(sceGxmSetRegionClip), X(sceGxmSetCullMode), X(sceGxmSetFrontPolygonMode), X(sceGxmSetBackPolygonMode), X(sceGxmSetFrontDepthFunc),
    X(sceGxmSetFrontDepthWriteEnable), X(sceGxmSetFrontDepthBias), X(sceGxmSetFrontStencilFunc), X(sceGxmSetFrontStencilRef), X(sceGxmSetFrontFragmentProgramEnable),
    X(sceGxmSetFrontVisibilityTestEnable), X(sceGxmSetFrontVisibilityTestIndex), X(sceGxmSetFrontVisibilityTestOp), X(sceGxmSetVisibilityBuffer), X(sceGxmDraw),
    X(sceGxmReserveVertexDefaultUniformBuffer), X(sceGxmReserveFragmentDefaultUniformBuffer), X(sceGxmSetUniformDataF), X(sceGxmProgramCheck),
    X(sceGxmProgramGetParameterCount), X(sceGxmProgramGetParameter), X(sceGxmProgramFindParameterByName), X(_sceGxmProgramFindParameterBySemantic),
    X(sceGxmProgramParameterGetCategory), X(sceGxmProgramParameterGetResourceIndex), X(sceGxmProgramParameterIsRegFormat), X(sceGxmProgramGetDefaultUniformBufferSize),
    X(sceGxmShaderPatcherCreate), X(sceGxmShaderPatcherRegisterProgram), X(sceGxmShaderPatcherCreateVertexProgram), X(sceGxmShaderPatcherCreateFragmentProgram),
    X(sceGxmTextureInitLinear), X(sceGxmTextureInitLinearStrided), X(sceGxmTextureInitSwizzled), X(sceGxmTextureInitTiled), X(sceGxmTextureSetData),
    X(sceGxmTextureSetMinFilter), X(sceGxmTextureSetMagFilter), X(sceGxmTextureSetMipFilter), X(sceGxmTextureSetLodBias), X(sceGxmTextureSetGammaMode),
    X(sceGxmTextureSetUAddrModeSafe), X(sceGxmTextureSetVAddrModeSafe), X(sceGxmTextureGetData), X(sceGxmTextureGetFormat), X(sceGxmTextureGetWidth),
    X(sceGxmTextureGetHeight), X(sceGxmTextureGetMipmapCountUnsafe), X(sceGxmDisplayQueueAddEntry), X(sceGxmDisplayQueueFinish),
    X(sceDisplaySetFrameBuf), X(sceDisplayWaitSetFrameBufMulti), X(sceDisplayWaitSetFrameBuf),
    { 0, 0, 0 }
};
