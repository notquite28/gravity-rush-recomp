/* gxm_test - standalone desktop test driving the SceGxm/SceDisplay exports exactly like guest code would
 * (through the RtExport table with a fake GuestCtx), with hand-written GLSL->SPIR-V shaders (test/shaders).
 * Scenes: 1) render-to-texture (checker, tinted) into an offscreen surface; 2) display buffer: background quad,
 * swizzled checker quad, render-target-as-texture quad. Verifies pixels with gxm_debug_readback, presents via the
 * display queue + callback into an SDL window. Exit code 0 = all checks passed.
 *   gxm_test [--frames N] [--scale S] [--hold] [--require-dsb] (GXM_VALIDATION=1 enables validation layers) */
#define SDL_MAIN_HANDLED
#include <SDL.h>
#include <SDL_vulkan.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <chrono>
#include <thread>
#include <vector>
#include <string>
#include <mutex>
#include <functional>
#include <filesystem>
#include <algorithm>
#include <array>
#include "core/rt_export.h"
#include "platform.h"
#include "gxm_vk_internal.h"   /* for the DSB capability predicate */

extern "C" const RtExport rt_exports_gxm[];

/* ---------------------------------------------------------------------------------------------- */
/* runtime stubs                                                                                   */
uint8_t *g_mem = nullptr;
static constexpr uint32_t GUEST_MEMORY_SIZE = 512u << 20;
static uint32_t g_brk = 0x01000000;
static std::mutex g_brk_mu;
extern "C" {
void rt_log(int lvl, const char *fmt, ...) {
    static const char *n[] = { "D", "I", "W", "E" };
    if (lvl == 0 && !getenv("GXM_TEST_DEBUG")) return;
    char buf[1024]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap); fprintf(stderr, "[%s] %s\n", n[lvl & 3], buf);
}
void rt_fatal(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); abort(); }
uint32_t rt_galloc(uint32_t size, uint32_t align) {
    std::lock_guard<std::mutex> lk(g_brk_mu);
    if (align < 4) align = 4; g_brk = (g_brk + align - 1) / align * align; uint32_t a = g_brk; g_brk += size; return a;
}
void rt_gfree(uint32_t) {}
bool mem_is_committed(uint32_t addr) { return addr < GUEST_MEMORY_SIZE; }
uint64_t rt_time_us(void) { static auto t0 = std::chrono::steady_clock::now(); return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count(); }
static std::vector<std::pair<RtImportFn, const char *>> g_thunks;
uint32_t rt_make_thunk(RtImportFn fn, const char *name) { g_thunks.push_back({ fn, name }); return 0x80000000u + 4u * (uint32_t)(g_thunks.size() - 1); }
uint32_t rt_call_guest(GuestCtx *c, uint32_t addr, int nargs, ...) {
    va_list ap; va_start(ap, nargs); uint32_t saved[4]; memcpy(saved, c->r, 16);
    for (int i = 0; i < nargs && i < 4; i++) c->r[i] = va_arg(ap, uint32_t);
    va_end(ap);
    uint32_t idx = (addr & ~1u) - 0x80000000u; idx /= 4;
    if (idx < g_thunks.size()) g_thunks[idx].first(c); else rt_fatal("rt_call_guest: unknown address %08x", addr);
    uint32_t r = c->r[0]; memcpy(c->r, saved, 16); return r;
}
static std::vector<uint32_t> g_kthreads;
int32_t kthread_create(const char *, uint32_t entry, int, uint32_t, uint32_t, uint32_t) { g_kthreads.push_back(entry); return (int32_t)g_kthreads.size(); }
int kthread_start(int32_t uid, uint32_t, uint32_t) {
    uint32_t entry = g_kthreads[uid - 1];
    std::thread([entry] {
        GuestCtx *c = (GuestCtx *)calloc(1, sizeof(GuestCtx)); c->mem = g_mem; c->r[13] = rt_galloc(0x10000, 16) + 0x10000;
        rt_call_guest(c, entry, 0);
    }).detach();
    return 0;
}

/* platform */
static SDL_Window *g_win = nullptr;
static std::vector<const char *> g_ext;
const char *plat_data_root(void) { return "gxm_test_data"; }
const char *const *plat_vk_instance_extensions(uint32_t *count) {
    unsigned n = 0; SDL_Vulkan_GetInstanceExtensions(g_win, &n, nullptr); g_ext.resize(n); SDL_Vulkan_GetInstanceExtensions(g_win, &n, g_ext.data()); *count = n; return g_ext.data();
}
int plat_vk_create_surface(void *instance, uint64_t *out) { VkSurfaceKHR s; if (!SDL_Vulkan_CreateSurface(g_win, (VkInstance)instance, &s)) return -1; *out = (uint64_t)s; return 0; }
void *plat_vk_get_instance_proc_addr(void) { return (void *)SDL_Vulkan_GetVkGetInstanceProcAddr(); }
void plat_get_drawable_size(int *w, int *h) { SDL_Vulkan_GetDrawableSize(g_win, w, h); }
int plat_surface_generation(void) { return 0; }
}

/* ---------------------------------------------------------------------------------------------- */
/* guest-call helper                                                                               */
static GuestCtx g_c;
static uint32_t U(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static RtImportFn find_export(const char *name) { for (const RtExport *e = rt_exports_gxm; e->fn; e++) if (!strcmp(e->name, name)) return e->fn; fprintf(stderr, "no export %s\n", name); exit(2); }
static uint32_t call(GuestCtx &c, const char *name, std::initializer_list<uint32_t> args) {
    RtImportFn fn = find_export(name); uint32_t sp = c.r[13], i = 0;
    std::vector<uint32_t> a(args);
    if (a.size() > 4) { c.r[13] -= 4 * ((uint32_t)a.size() - 4); c.r[13] &= ~7u; for (size_t k = 4; k < a.size(); k++) memcpy(g_mem + c.r[13] + 4 * (k - 4), &a[k], 4); }
    for (i = 0; i < a.size() && i < 4; i++) c.r[i] = a[i];
    fn(&c); c.r[13] = sp; return c.r[0];
}
static uint32_t gcopy(const void *p, uint32_t n, uint32_t align = 16) { uint32_t a = rt_galloc(n, align); memcpy(g_mem + a, p, n); return a; }
static void w32(uint32_t a, uint32_t v) { memcpy(g_mem + a, &v, 4); }
static void w16(uint32_t a, uint16_t v) { memcpy(g_mem + a, &v, 2); }
static uint32_t r32(uint32_t a) { uint32_t v; memcpy(&v, g_mem + a, 4); return v; }
#define CHECK(call_) do { uint32_t _r = (call_); if (_r != 0) { fprintf(stderr, "FAIL: %s returned 0x%08x (line %d)\n", #call_, _r, __LINE__); exit(3); } } while (0)

/* ---------------------------------------------------------------------------------------------- */
/* fabricate GXP programs                                                                          */
struct PD { int cat, type, comps, container, semantic, sem_idx, array_size, res; const char *name; };
static uint32_t make_gxp(bool frag, const std::vector<PD> &ps, uint32_t default_words, uint32_t tag = 0) {
    std::vector<uint8_t> b(160 + 16 * ps.size(), 0); std::vector<uint32_t> name_pos;
    uint32_t ptab = 160;
    for (auto &p : ps) { name_pos.push_back((uint32_t)b.size()); b.insert(b.end(), p.name, p.name + strlen(p.name) + 1); }
    while (b.size() & 15) b.push_back(0);
    uint32_t vary = (uint32_t)b.size(); b.resize(b.size() + 32, 0);
    auto W = [&](uint32_t off, uint32_t v) { memcpy(&b[off], &v, 4); };
    memcpy(&b[0], "GXP\0", 4); b[4] = 1; b[5] = 4; W(8, (uint32_t)b.size()); W(12, 0x1234 + frag + tag); W(20, frag ? 1 : 0);
    W(36, (uint32_t)ps.size()); W(40, ptab - 40); W(44, vary - 44); W(100, default_words);
    for (size_t i = 0; i < ps.size(); i++) {
        uint32_t o = ptab + 16 * (uint32_t)i; const PD &p = ps[i];
        W(o, name_pos[i] - o); b[o + 4] = (uint8_t)(p.cat | (p.type << 4)); b[o + 5] = (uint8_t)(p.comps | (p.container << 4)); b[o + 6] = (uint8_t)p.semantic; b[o + 7] = (uint8_t)p.sem_idx;
        W(o + 8, p.array_size); W(o + 12, p.res);
    }
    return gcopy(b.data(), (uint32_t)b.size(), 64);
}

static bool copy_file(const std::string &from, const std::string &to) {
    std::error_code ec;
    return std::filesystem::copy_file(from, to, std::filesystem::copy_options::overwrite_existing, ec);
}

static void display_cb(GuestCtx *c) {   /* "game" display queue callback: r0 = callback data */
    uint32_t data = c->r[0], base = r32(data);
    uint32_t fb = rt_galloc(24, 8); w32(fb, 24); w32(fb + 4, base); w32(fb + 8, 960); w32(fb + 12, 0); w32(fb + 16, 960); w32(fb + 20, 544);
    call(*c, "sceDisplaySetFrameBuf", { fb, 0 });
    call(*c, "sceDisplayWaitSetFrameBufMulti", { 1 });
}

static int g_fail = 0;
static void expect_px(const std::vector<uint8_t> &img, uint32_t w, int vx, int vy, int er, int eg, int eb, const char *what, float scale) {
    int x = (int)(vx * scale), y = (int)(vy * scale); const uint8_t *p = &img[((size_t)y * w + x) * 4];
    bool ok = abs(p[0] - er) <= 3 && abs(p[1] - eg) <= 3 && abs(p[2] - eb) <= 3;
    printf("  %-34s (%3d,%3d) got %3d,%3d,%3d expect %3d,%3d,%3d  %s\n", what, vx, vy, p[0], p[1], p[2], er, eg, eb, ok ? "ok" : "FAIL");
    if (!ok) g_fail++;
}

static void set_runtime_env(const char *name, const char *value, bool overwrite = true) {
#ifdef _WIN32
    // SDL_setenv writes the Win32 environment, not the CRT's getenv table.
    if (!overwrite && getenv(name)) return;
    int err = _putenv((std::string(name) + "=" + value).c_str());
#else
    int err = setenv(name, value, overwrite);
#endif
    if (err) { perror(name); exit(2); }
}

int main(int argc, char **argv) {
    int frames = 90; bool hold = false, require_dsb = false; const char *scale = nullptr; std::string smoke_corpus, smoke_out;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--scale") && i + 1 < argc) scale = argv[++i];
        else if (!strcmp(argv[i], "--hold")) hold = true;
        else if (!strcmp(argv[i], "--require-dsb")) require_dsb = true;
        else if (!strcmp(argv[i], "--smoke") && i + 2 < argc) { smoke_corpus = argv[++i]; smoke_out = argv[++i]; }
    }
    const std::string shader_dir = smoke_corpus.empty() ? "gxm_test_data/shaders" : smoke_out;
    set_runtime_env("GR_SHADER_DIR", shader_dir.c_str());
    if (scale) set_runtime_env("GXM_SCALE", scale);
    g_mem = (uint8_t *)calloc(1, GUEST_MEMORY_SIZE); g_gmem = g_mem; g_c.mem = g_mem; g_c.r[13] = rt_galloc(0x20000, 16) + 0x20000;
    SDL_setenv("VK_LOADER_LAYERS_DISABLE", "~implicit~", 1);   /* overlays can break device enumeration */
    set_runtime_env("GXM_ASYNC_PIPELINES", "0");   /* tests need each pipeline on its first draw */
    set_runtime_env("GXM_WRITEBACK", "1");
    SDL_SetMainReady();
    if (SDL_Init(SDL_INIT_VIDEO) < 0) { fprintf(stderr, "SDL_Init: %s\n", SDL_GetError()); return 2; }
    g_win = SDL_CreateWindow("gxm_test", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 1280, 720, SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_SHOWN);
    if (!g_win) { fprintf(stderr, "window: %s\n", SDL_GetError()); return 2; }

    /* init */
    uint32_t cbthunk = rt_make_thunk(display_cb, "display_cb");
    uint32_t ip = rt_galloc(20, 4); w32(ip, 0); w32(ip + 4, 2); w32(ip + 8, cbthunk); w32(ip + 12, 16); w32(ip + 16, 0x1000000);
    CHECK(call(g_c, "sceGxmInitialize", { ip }));
    uint32_t dsb_before, fetch_before;
    const bool dsb_enabled = gxm_debug_fetch_stats(&dsb_before, &fetch_before);
    if (require_dsb && !dsb_enabled) {
        fprintf(stderr, "--require-dsb: dual-source framebuffer blending is not enabled\n");
        CHECK(call(g_c, "sceGxmTerminate", {}));
        return 3;
    }
    uint32_t ring = rt_galloc(1 << 20, 64);
    uint32_t cp = rt_galloc(44, 4); for (int i = 0; i < 11; i++) w32(cp + 4 * i, 0); w32(cp + 16, ring); w32(cp + 20, 1 << 20);
    uint32_t ctxp = rt_galloc(4, 4); CHECK(call(g_c, "sceGxmCreateContext", { cp, ctxp })); uint32_t ctx = r32(ctxp);
    uint32_t rtp = rt_galloc(24, 4); for (int i = 0; i < 6; i++) w32(rtp + 4 * i, 0); w16(rtp + 4, 960); w16(rtp + 6, 544); w16(rtp + 8, 1);
    uint32_t rtout = rt_galloc(4, 4); CHECK(call(g_c, "sceGxmCreateRenderTarget", { rtp, rtout })); uint32_t rtobj = r32(rtout);

    uint32_t bufs[3], csurf[3], syncs[3];
    for (int i = 0; i < 3; i++) {
        bufs[i] = rt_galloc(960 * 544 * 4, 256); csurf[i] = rt_galloc(48, 16);
        CHECK(call(g_c, "sceGxmColorSurfaceInit", { csurf[i], 0, 0, 0, 0, 960, 544, 960, bufs[i] }));
        CHECK(call(g_c, "sceGxmSyncObjectCreate", { rtout })); syncs[i] = r32(rtout);
    }
    uint32_t dsurf = rt_galloc(32, 16), dbuf = rt_galloc(960 * 544 * 4, 256);
    CHECK(call(g_c, "sceGxmDepthStencilSurfaceInit", { dsurf, 0x00044000u, 0, 960, dbuf, 0 }));

    const uint16_t idx[] = { 0, 1, 2, 2, 1, 3 };
    /* shader patcher + programs */
    uint32_t pp = rt_galloc(68, 4); memset(g_mem + pp, 0, 68); uint32_t spout = rt_galloc(4, 4);
    CHECK(call(g_c, "sceGxmShaderPatcherCreate", { pp, spout })); uint32_t sp = r32(spout);

    if (!smoke_corpus.empty()) {   /* ---- smoke test: every real shader -> load module + create pipeline + draw ---- */
        namespace fs = std::filesystem;
        std::vector<fs::path> files; for (auto &e : fs::directory_iterator(smoke_corpus)) if (e.path().extension() == ".gxp") files.push_back(e.path());
        std::sort(files.begin(), files.end());
        struct Prog { uint32_t gxp, id; bool frag; std::string name; };
        std::vector<Prog> vs, fsd; int bad_hash = 0, missing = 0;
        for (auto &f : files) {
            FILE *fh = fopen(f.string().c_str(), "rb"); std::vector<uint8_t> d; fseek(fh, 0, SEEK_END); d.resize(ftell(fh)); fseek(fh, 0, SEEK_SET); fread(d.data(), 1, d.size(), fh); fclose(fh);
            uint32_t g = gcopy(d.data(), (uint32_t)d.size(), 64), idp = rt_galloc(4, 4);
            CHECK(call(g_c, "sceGxmShaderPatcherRegisterProgram", { sp, g, idp }));
            const GxpHeader *h = (const GxpHeader *)(g_mem + g); char hn[32]; snprintf(hn, sizeof hn, "%016llx", (unsigned long long)gxp_hash(g_mem + g, h->size));
            if (f.stem().string() != hn) bad_hash++;
            if (!fs::exists(fs::path(smoke_out) / (std::string(hn) + ".spv"))) missing++;
            Prog p{ g, r32(idp), (h->program_flags & 1) != 0, hn }; (p.frag ? fsd : vs).push_back(p);
        }
        printf("smoke: %zu vertex + %zu fragment programs, hash mismatches %d, missing spv %d\n", vs.size(), fsd.size(), bad_hash, missing);
        std::vector<uint32_t> vprogs;
        for (auto &v : vs) {
            const GxpHeader *h = (const GxpHeader *)(g_mem + v.gxp); std::vector<uint8_t> at; uint32_t n = 0;
            for (uint32_t i = 0; i < h->parameter_count; i++) {
                const GxpParam *pa = gxp_param(h, i); if (pa->category() != 0) continue;
                uint16_t st = 0, off = (uint16_t)(n * 16), reg = (uint16_t)pa->resource_index; uint8_t fmt = (pa->type() >= 3 && pa->type() <= 8) ? 10 : 9, cmp = (uint8_t)std::max(1, pa->comps());
                at.insert(at.end(), (uint8_t *)&st, (uint8_t *)&st + 2); at.insert(at.end(), (uint8_t *)&off, (uint8_t *)&off + 2); at.push_back(fmt); at.push_back(cmp); at.insert(at.end(), (uint8_t *)&reg, (uint8_t *)&reg + 2); n++;
            }
            uint32_t ab = gcopy(at.data(), (uint32_t)std::max<size_t>(at.size(), 8)), st = rt_galloc(4, 4); w16(st, (uint16_t)(16 * std::max(n, 1u))); w16(st + 2, 0);
            uint32_t o = rt_galloc(4, 4); CHECK(call(g_c, "sceGxmShaderPatcherCreateVertexProgram", { sp, v.id, ab, n, st, 1, o })); vprogs.push_back(r32(o));
        }
        std::vector<uint32_t> fprogs;
        for (auto &f : fsd) { uint32_t o = rt_galloc(4, 4); CHECK(call(g_c, "sceGxmShaderPatcherCreateFragmentProgram", { sp, f.id, 1, 0, 0, vs[0].gxp, o })); fprogs.push_back(r32(o)); }
        std::vector<uint8_t> zeros(1 << 16, 0); uint32_t zbuf = gcopy(zeros.data(), (uint32_t)zeros.size(), 64);
        uint32_t ib2 = gcopy(idx, sizeof idx), sb2 = rt_galloc(4, 4);
        auto t0 = std::chrono::steady_clock::now(); int draws = 0;
        CHECK(call(g_c, "sceGxmBeginScene", { ctx, 0, rtobj, 0, 0, 0, csurf[0], dsurf }));
        auto do_draw = [&](uint32_t vp, uint32_t fp) {
            call(g_c, "sceGxmSetVertexProgram", { ctx, vp }); call(g_c, "sceGxmSetFragmentProgram", { ctx, fp });
            for (int b = 0; b < 3; b++) { call(g_c, "sceGxmSetVertexUniformBuffer", { ctx, (uint32_t)b, zbuf }); call(g_c, "sceGxmSetFragmentUniformBuffer", { ctx, (uint32_t)b, zbuf }); }
            call(g_c, "sceGxmReserveVertexDefaultUniformBuffer", { ctx, sb2 }); call(g_c, "sceGxmReserveFragmentDefaultUniformBuffer", { ctx, sb2 });
            call(g_c, "sceGxmSetVertexStream", { ctx, 0, zbuf }); call(g_c, "sceGxmDraw", { ctx, 0, 0, ib2, 6 }); draws++;
        };
        for (size_t i = 0; i < fprogs.size(); i++) do_draw(vprogs[i % vprogs.size()], fprogs[i]);
        size_t plain = 0; for (size_t i = 0; i < fsd.size(); i++) { Program *pp = gxp_register(fsd[i].gxp); if (!pp->fb_fetch) { plain = i; break; } }
        for (size_t i = 0; i < vprogs.size(); i++) do_draw(vprogs[i], fprogs[plain]);
        CHECK(call(g_c, "sceGxmEndScene", { ctx, 0, 0 })); call(g_c, "sceGxmFinish", { ctx });
        uint32_t tot, fail; gxm_debug_pipeline_stats(&tot, &fail); int nfetch = 0; for (auto &f : fsd) if (gxp_register(f.gxp)->fb_fetch) nfetch++;
        printf("smoke: %d draws, %u pipelines created, %u failed, %d fb_fetch fragment programs, %.1fs\n", draws, tot, fail, nfetch, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
        bool ok = !bad_hash && !missing && !fail && tot > 0; printf(ok ? "SMOKE PASSED\n" : "SMOKE FAILED\n"); return ok ? 0 : 1;
    }
    /* Pixel fixtures are not used by corpus smoke. */
    uint32_t rtp2 = rt_galloc(24, 4); for (int i = 0; i < 6; i++) w32(rtp2 + 4 * i, 0); w16(rtp2 + 4, 256); w16(rtp2 + 6, 256); w16(rtp2 + 8, 1);
    CHECK(call(g_c, "sceGxmCreateRenderTarget", { rtp2, rtout })); uint32_t rtobj2 = r32(rtout);
    uint32_t offbuf = rt_galloc(256 * 256 * 4, 256), offsurf = rt_galloc(48, 16);
    CHECK(call(g_c, "sceGxmColorSurfaceInit", { offsurf, 0, 0, 0, 0, 256, 256, 256, offbuf }));

    std::vector<PD> vps = { { 0, 0, 3, 0, 11, 0, 1, 0, "aPosition" }, { 0, 0, 2, 0, 14, 0, 1, 4, "aTexcoord" }, { 1, 0, 4, 14, 0, 0, 1, 0, "uScaleOff" } };
    std::vector<PD> fps = { { 2, 0, 0, 0, 0, 0, 1, 0, "tex0" }, { 1, 0, 4, 14, 0, 0, 1, 0, "tint" } };
    uint32_t vgxp = make_gxp(false, vps, 4), fgxp = make_gxp(true, fps, 4), fgxp2 = make_gxp(true, fps, 4, 77);
    {   /* install our test shaders under their hashes */
        const GxpHeader *vh = (const GxpHeader *)(g_mem + vgxp), *fh = (const GxpHeader *)(g_mem + fgxp);
        char vn[64], fn[64]; snprintf(vn, sizeof vn, "%016llx", (unsigned long long)gxp_hash(g_mem + vgxp, vh->size)); snprintf(fn, sizeof fn, "%016llx", (unsigned long long)gxp_hash(g_mem + fgxp, fh->size));
        std::error_code ec;
        std::filesystem::create_directories(shader_dir, ec);
        if (ec) { fprintf(stderr, "cannot create %s: %s\n", shader_dir.c_str(), ec.message().c_str()); return 2; }
        std::string src = TEST_SHADER_DIR;
        const GxpHeader *f2 = (const GxpHeader *)(g_mem + fgxp2);
        char n2[64]; snprintf(n2, sizeof n2, "%016llx", (unsigned long long)gxp_hash(g_mem + fgxp2, f2->size));
        if (!copy_file(src + "/quad.vert.spv", shader_dir + "/" + vn + ".spv") ||
            !copy_file(src + "/quad.frag.spv", shader_dir + "/" + fn + ".spv") ||
            !copy_file(src + "/fbfetch.frag.spv", shader_dir + "/" + n2 + ".spv")) {
            fprintf(stderr, "cannot install test shaders from %s in %s\n", src.c_str(), shader_dir.c_str());
            return 2;
        }
        std::string reflection = shader_dir + "/" + n2 + ".json";
        FILE *jf = fopen(reflection.c_str(), "wb");
        if (!jf) { perror(reflection.c_str()); return 2; }
        int written = fputs("{\"stage\": \"fragment\", \"fb_fetch\": true}", jf);
        if (fclose(jf) == EOF || written == EOF) { perror(reflection.c_str()); return 2; }
    }

    uint32_t vid = rt_galloc(4, 4), fid = rt_galloc(4, 4);
    CHECK(call(g_c, "sceGxmShaderPatcherRegisterProgram", { sp, vgxp, vid })); CHECK(call(g_c, "sceGxmShaderPatcherRegisterProgram", { sp, fgxp, fid }));
    uint32_t fid2 = rt_galloc(4, 4); CHECK(call(g_c, "sceGxmShaderPatcherRegisterProgram", { sp, fgxp2, fid2 }));
    uint32_t attrs = rt_galloc(16, 4);   /* {stream u16, offset u16, format u8, comps u8, regIndex u16} */
    w16(attrs, 0); w16(attrs + 2, 0); g_mem[attrs + 4] = 9; g_mem[attrs + 5] = 3; w16(attrs + 6, 0);
    w16(attrs + 8, 0); w16(attrs + 10, 12); g_mem[attrs + 12] = 9; g_mem[attrs + 13] = 2; w16(attrs + 14, 4);
    uint32_t stream = rt_galloc(4, 4); w16(stream, 20); w16(stream + 2, 0);
    uint32_t vpout = rt_galloc(4, 4), fpout = rt_galloc(4, 4), fpout2 = rt_galloc(4, 4);
    CHECK(call(g_c, "sceGxmShaderPatcherCreateVertexProgram", { sp, r32(vid), attrs, 2, stream, 1, vpout }));
    /* blend: SRC_ALPHA / ONE_MINUS_SRC_ALPHA, mask all */
    uint32_t bi = 0xF | (1u << 8) | (1u << 12) | (4u << 16) | (5u << 20) | (1u << 24) | (0u << 28);
    uint32_t blend = rt_galloc(4, 4); w32(blend, bi);
    CHECK(call(g_c, "sceGxmShaderPatcherCreateFragmentProgram", { sp, r32(fid), 1, 0, 0, vgxp, fpout }));
    CHECK(call(g_c, "sceGxmShaderPatcherCreateFragmentProgram", { sp, r32(fid), 1, 0, blend, vgxp, fpout2 }));
    uint32_t fpout3 = rt_galloc(4, 4); CHECK(call(g_c, "sceGxmShaderPatcherCreateFragmentProgram", { sp, r32(fid2), 1, 0, 0, vgxp, fpout3 }));
    uint32_t fprog_fetch = r32(fpout3);
    uint32_t vprog = r32(vpout), fprog_opaque = r32(fpout), fprog_blend = r32(fpout2);
    /* parameter queries */
    uint32_t pcount = call(g_c, "sceGxmProgramGetParameterCount", { vgxp });
    uint32_t pscale = call(g_c, "sceGxmProgramFindParameterByName", { vgxp, gcopy("uScaleOff", 10) });
    uint32_t ptint = call(g_c, "sceGxmProgramFindParameterByName", { fgxp, gcopy("tint", 5) });
    printf("vertex program: %u parameters, uScaleOff param at 0x%08x (res idx %u), default ub size %u bytes\n", pcount, pscale, call(g_c, "sceGxmProgramParameterGetResourceIndex", { pscale }), call(g_c, "sceGxmProgramGetDefaultUniformBufferSize", { vgxp }));
    if (!pscale || !ptint) { fprintf(stderr, "param lookup failed\n"); return 3; }

    /* geometry */
    float verts[] = { -1, 1, 0.5f, 0, 0, -1, -1, 0.5f, 0, 1, 1, 1, 0.5f, 1, 0, 1, -1, 0.5f, 1, 1 };
    const uint16_t fan16[] = { 0, 1, 3, 2 };
    const uint32_t fan32[] = { 0, 1, 3, 2 };
    uint32_t vbuf = gcopy(verts, sizeof verts), ibuf = gcopy(idx, sizeof idx);
    uint32_t fanbuf16 = gcopy(fan16, sizeof fan16), fanbuf32 = gcopy(fan32, sizeof fan32);

    /* textures */
    std::vector<uint32_t> chk(64 * 64);   /* swizzled 64x64 quadrant checker */
    auto morton = [](uint32_t x, uint32_t y) { uint32_t r = 0; for (int b = 0; b < 6; b++) { r |= ((y >> b) & 1) << (2 * b); r |= ((x >> b) & 1) << (2 * b + 1); } return r; };
    for (uint32_t y = 0; y < 64; y++) for (uint32_t x = 0; x < 64; x++) {
        uint32_t col = (y < 32) ? (x < 32 ? 0xFF0000FFu : 0xFF00FF00u) : (x < 32 ? 0xFFFF0000u : 0xFFFFFFFFu);   /* ABGR: r=low byte */
        chk[morton(x, y)] = col;
    }
    uint32_t texA_data = gcopy(chk.data(), (uint32_t)chk.size() * 4, 256);
    std::vector<uint32_t> orange(16 * 16, 0xFF0080FFu); uint32_t texB_data = gcopy(orange.data(), 16 * 16 * 4, 256);
    uint32_t texA = rt_galloc(16, 16), texB = rt_galloc(16, 16), texO = rt_galloc(16, 16);
    CHECK(call(g_c, "sceGxmTextureInitSwizzled", { texA, texA_data, 0x0C000000u, 64, 64, 1 }));
    CHECK(call(g_c, "sceGxmTextureInitLinear", { texB, texB_data, 0x0C000000u, 16, 16, 1 }));
    CHECK(call(g_c, "sceGxmTextureInitLinear", { texO, offbuf, 0x0C000000u, 256, 256, 1 }));
    CHECK(call(g_c, "sceGxmTextureSetMinFilter", { texA, 0 })); CHECK(call(g_c, "sceGxmTextureSetMagFilter", { texA, 0 }));
    CHECK(call(g_c, "sceGxmTextureSetMagFilter", { texB, 1 })); CHECK(call(g_c, "sceGxmTextureSetMinFilter", { texB, 1 }));
    CHECK(call(g_c, "sceGxmTextureSetMagFilter", { texO, 0 })); CHECK(call(g_c, "sceGxmTextureSetMinFilter", { texO, 0 }));
    printf("texA: %ux%u fmt 0x%08x data 0x%08x\n", call(g_c, "sceGxmTextureGetWidth", { texA }), call(g_c, "sceGxmTextureGetHeight", { texA }), call(g_c, "sceGxmTextureGetFormat", { texA }), call(g_c, "sceGxmTextureGetData", { texA }));

    uint32_t sbuf = rt_galloc(16, 4), fbuf = rt_galloc(16, 4);
    auto set_uniform = [&](uint32_t ub, uint32_t param, float a, float b, float c, float d) { float v[4] = { a, b, c, d }; return call(g_c, "sceGxmSetUniformDataF", { ub, param, 0, 4, gcopy(v, 16) }); };
    auto draw_quad = [&](uint32_t fp, uint32_t tex, float sx, float sy, float ox, float oy, float tr, float tg, float tb, float ta,
                         uint32_t fanbuf = 0, uint32_t idxfmt = GXM_INDEX_U16) {
        uint32_t vub, fub;
        call(g_c, "sceGxmSetFragmentProgram", { ctx, fp });
        CHECK(call(g_c, "sceGxmReserveVertexDefaultUniformBuffer", { ctx, sbuf })); vub = r32(sbuf);
        CHECK(call(g_c, "sceGxmReserveFragmentDefaultUniformBuffer", { ctx, fbuf })); fub = r32(fbuf);
        CHECK(set_uniform(vub, pscale, sx, sy, ox, oy)); CHECK(set_uniform(fub, ptint, tr, tg, tb, ta));
        CHECK(call(g_c, "sceGxmSetFragmentTexture", { ctx, 0, tex }));
        CHECK(call(g_c, "sceGxmDraw", { ctx, fanbuf ? GXM_PRIM_TRIANGLE_FAN : GXM_PRIM_TRIANGLES,
                                       idxfmt, fanbuf ? fanbuf : ibuf, fanbuf ? 4u : 6u }));
    };
    auto scene = [&](uint32_t rtobj_, uint32_t color, uint32_t depth, uint32_t vsync, uint32_t fsync) {
        CHECK(call(g_c, "sceGxmBeginScene", { ctx, 0, rtobj_, 0, vsync, fsync, color, depth }));
        call(g_c, "sceGxmSetVertexProgram", { ctx, vprog }); CHECK(call(g_c, "sceGxmSetVertexStream", { ctx, 0, vbuf }));
    };

    /* A 128x128 MSAA draw with no downscale writes samples across a 256x256 surface. */
    w16(rtp2 + 4, 128); w16(rtp2 + 6, 128); w16(rtp2 + 10, GXM_MULTISAMPLE_4X);
    CHECK(call(g_c, "sceGxmCreateRenderTarget", { rtp2, rtout }));
    uint32_t msaa_rt = r32(rtout);
    scene(msaa_rt, offsurf, 0, 0, 0);
    g_c.vfp.f[0] = g_c.vfp.f[1] = g_c.vfp.f[2] = 64.0f;
    g_c.vfp.f[3] = -64.0f; g_c.vfp.f[4] = g_c.vfp.f[5] = 0.5f;
    call(g_c, "sceGxmSetViewport", { ctx });
    draw_quad(fprog_opaque, texA, 1, 1, 0, 0, 1, 1, 1, 1);
    CHECK(call(g_c, "sceGxmEndScene", { ctx, 0, 0 }));
    CHECK(call(g_c, "sceGxmDestroyRenderTarget", { msaa_rt }));
    {
        std::vector<uint8_t> img; uint32_t w, h;
        if (!gxm_debug_readback(offbuf, &img, &w, &h)) { fprintf(stderr, "MSAA readback failed\n"); return 3; }
        const float scale = (float)w / 256.0f;
        expect_px(img, w, 64, 64, 255, 0, 0, "MSAA storage top-left", scale);
        expect_px(img, w, 192, 192, 255, 255, 255, "MSAA storage bottom-right", scale);
    }

    /* Evaluate the capability gates even on hosts where every available ICD supports DSB. */
    if (vkc_dsb_requested(nullptr) || vkc_dsb_requested("") || vkc_dsb_requested("0")
            || vkc_dsb_requested("10") || !vkc_dsb_requested("1")
            || vkc_dsb_enabled(false, true, 1, true)
            || vkc_dsb_enabled(true, false, 1, true)
            || vkc_dsb_enabled(true, true, 0, true)
            || vkc_dsb_enabled(true, true, 1, false)
            || !vkc_dsb_enabled(true, true, 1, true)) {
        fprintf(stderr, "dual-source capability gates failed\n");
        return 3;
    }
    printf("dual-source capability gates passed\n");

    enum class Variant { Good, Missing, WrongSize, BadMagic };
    auto register_affine = [&](uint32_t tag, Variant variant) {
        namespace fs = std::filesystem;
        uint32_t gxp = make_gxp(true, fps, 4, tag);
        char hash[17];
        const auto *h = (const GxpHeader *)(g_mem + gxp);
        snprintf(hash, sizeof hash, "%016llx", (unsigned long long)gxp_hash(g_mem + gxp, h->size));
        const std::string path = shader_dir + "/" + hash;
        const std::string dsb = path + ".dsb.spv";
        const std::string dsb_fixture = TEST_SHADER_DIR "/hdr_dsb.frag.spv";
        if (!copy_file(TEST_SHADER_DIR "/hdr_fetch.frag.spv", path + ".spv")
                || (variant != Variant::Missing && !copy_file(dsb_fixture, dsb)))
            rt_fatal("cannot install HDR test shaders\n");
        const auto size = fs::file_size(dsb_fixture);
        if (variant == Variant::Missing) fs::remove(dsb);
        else if (variant == Variant::WrongSize) fs::resize_file(dsb, size - 4);
        else if (variant == Variant::BadMagic) {
            FILE *f = fopen(dsb.c_str(), "r+b");
            if (!f) rt_fatal("cannot open HDR shader for header test\n");
            const int wrote = fputc(0, f), closed = fclose(f);
            if (wrote == EOF || closed == EOF) rt_fatal("cannot corrupt HDR fixture header\n");
        }
        FILE *f = fopen((path + ".json").c_str(), "wb");
        if (!f) rt_fatal("cannot open HDR shader receipt\n");
        const int wrote = fprintf(f, "{\"stage\": \"fragment\", \"fb_fetch\": true, \"dsb_size\": %ju}", (uintmax_t)size);
        const int closed = fclose(f);
        if (wrote < 0 || closed == EOF) rt_fatal("cannot write HDR shader receipt\n");
        uint32_t id = rt_galloc(4, 4);
        CHECK(call(g_c, "sceGxmShaderPatcherRegisterProgram", { sp, gxp, id }));
        return r32(id);
    };
    const uint32_t affine = register_affine(80, Variant::Good);
    const uint32_t missing = register_affine(81, Variant::Missing);
    const uint32_t wrong_size = register_affine(82, Variant::WrongSize);
    const uint32_t bad_magic = register_affine(83, Variant::BadMagic);
    auto make_affine = [&](uint32_t id, uint32_t blend_info) {
        uint32_t out = rt_galloc(4, 4);
        CHECK(call(g_c, "sceGxmShaderPatcherCreateFragmentProgram", { sp, id, 1, 0, blend_info, vgxp, out }));
        return r32(out);
    };
    const uint32_t rgb_mask = rt_galloc(4, 4);
    w32(rgb_mask, 0xE);   /* R/G/B enabled, alpha disabled, no guest blend equation */
    const uint32_t fp_affine = make_affine(affine, 0), fp_masked = make_affine(affine, rgb_mask);
    const uint32_t fp_active = make_affine(affine, blend);
    const uint32_t fp_missing = make_affine(missing, 0), fp_wrong_size = make_affine(wrong_size, 0);
    const uint32_t fp_bad_magic = make_affine(bad_magic, 0);
    const uint32_t hdrbuf = rt_galloc(256 * 256 * 8, 256), hdrsurf = rt_galloc(48, 16);
    CHECK(call(g_c, "sceGxmColorSurfaceInit", { hdrsurf, 0x01000000, 0, 0, 0, 256, 256, 256, hdrbuf }));
    const uint32_t white = 0xFFFFFFFF, white_data = gcopy(&white, sizeof white, 256), white_tex = rt_galloc(16, 16);
    CHECK(call(g_c, "sceGxmTextureInitLinear", { white_tex, white_data, 0x0C000000u, 1, 1, 1 }));
    auto check_routes = [&](const char *name, uint32_t want_dsb, uint32_t want_fetch) {
        uint32_t dsb, fetch;
        gxm_debug_fetch_stats(&dsb, &fetch);
        uint32_t dn = dsb - dsb_before, fn = fetch - fetch_before;
        const bool ok = dn == want_dsb && fn == want_fetch;
        printf("  %-34s dsb=%u fetch=%u expect %u/%u  %s\n", name, dn, fn, want_dsb, want_fetch, ok ? "ok" : "FAIL");
        if (!ok) g_fail++;
        dsb_before = dsb;
        fetch_before = fetch;
    };
    auto hdr_case = [&](const char *name, std::initializer_list<uint32_t> draws, uint32_t eligible,
                        const std::array<uint16_t, 4> &expected, bool negative = false) {
        scene(rtobj2, hdrsurf, 0, 0, 0);
        draw_quad(fprog_opaque, white_tex, 1, 1, 0, 0, negative ? 0.5f : 0.25f, 0.5f, 0.75f, 0.5f);
        for (uint32_t fp : draws)
            draw_quad(fp, white_tex, 1, 1, 0, 0, negative ? 0.0f : 0.5f, 0.125f, 1.0f, 0.25f);
        CHECK(call(g_c, "sceGxmEndScene", { ctx, 0, 0 }));
        call(g_c, "sceGxmFinish", { ctx });
        std::array<uint16_t, 4> half;
        memcpy(half.data(), g_mem + hdrbuf + (64 * 256 + 64) * 8, 8);
        const bool ok = half == expected;
        printf("  %-34s half %04x,%04x,%04x,%04x expect %04x,%04x,%04x,%04x  %s\n", name,
               half[0], half[1], half[2], half[3], expected[0], expected[1], expected[2], expected[3], ok ? "ok" : "FAIL");
        if (!ok) g_fail++;
        const uint32_t dsb = dsb_enabled ? eligible : 0;
        check_routes(name, dsb, (uint32_t)draws.size() - dsb);
    };
    /* Exact half words for (0.8125, 0.1875, 1.6875, 0.34375) and related cases. */
    hdr_case("HDR two overlapping draws", {fp_affine, fp_affine}, 2, {0x3a80, 0x3200, 0x3ec0, 0x3580});
    hdr_case("HDR alpha write masked", {fp_masked, fp_masked}, 2, {0x3a80, 0x3200, 0x3ec0, 0x3800});
    hdr_case("HDR negative factor", {fp_affine}, 1, {0xb400, 0x3400, 0x3d80, 0x3600}, true);
    hdr_case("HDR variant / missing / variant", {fp_affine, fp_missing, fp_affine}, 2, {0x3b40, 0x3180, 0x3f60, 0x3560});
    hdr_case("HDR active guest blend", {fp_active}, 0, {0x3900, 0x3400, 0x3d80, 0x3600});
    hdr_case("HDR wrong size / bad magic", {fp_wrong_size, fp_bad_magic}, 0, {0x3a80, 0x3200, 0x3ec0, 0x3580});

    scene(rtobj2, offsurf, 0, 0, 0);
    draw_quad(fprog_opaque, white_tex, 1, 1, 0, 0, 0.25f, 0.5f, 0.75f, 0.5f);
    draw_quad(fp_affine, white_tex, 1, 1, 0, 0, 0.5f, 0.125f, 1.0f, 0.25f);
    CHECK(call(g_c, "sceGxmEndScene", { ctx, 0, 0 }));
    {
        std::vector<uint8_t> img; uint32_t w, h;
        if (!gxm_debug_readback(offbuf, &img, &w, &h)) { fprintf(stderr, "RGBA8 fallback readback failed\n"); return 3; }
        expect_px(img, w, 64, 64, 160, 64, 255, "RGBA8 variant available", (float)w / 256);
        check_routes("RGBA8 variant available", 0, 1);
    }

    uint32_t notif = call(g_c, "sceGxmGetNotificationRegion", {}); (void)notif;
    uint32_t nstruct = rt_galloc(8, 4);
    uint32_t cbdata = rt_galloc(16, 4);
    uint32_t last = 0;
    bool quit = false; auto t_start = std::chrono::steady_clock::now(); int shown = 0;
    for (int f = 0; f < frames && !quit; f++) {
        SDL_Event ev; while (SDL_PollEvent(&ev)) if (ev.type == SDL_QUIT) quit = true;
        /* scene 1: render-to-texture */
        scene(rtobj2, offsurf, 0, 0, 0);
        call(g_c, "sceGxmSetCullMode", { ctx, 0 });
        draw_quad(fprog_opaque, texA, 1, 1, 0, 0, 0.5f, 0.5f, 1.0f, 1.0f, fanbuf16);
        CHECK(call(g_c, "sceGxmEndScene", { ctx, 0, 0 }));
        /* scene 2: display buffer */
        int b = f % 3; last = bufs[b];
        w32(nstruct, notif + 16); w32(nstruct + 4, f + 1);
        scene(rtobj, csurf[b], dsurf, 0, syncs[b]);
        draw_quad(fprog_opaque, texB, 1, 1, 0, 0, 1, 1, 1, 1);
        float wob = 0.05f * sinf(f * 0.1f);
        draw_quad(fprog_blend, texA, 0.5f, 0.5f, -0.5f, wob, 1, 1, 1, 1, fanbuf32, GXM_INDEX_U32);
        draw_quad(fprog_blend, texO, 0.5f, 0.5f, 0.5f, -wob, 1, 1, 1, 1);
        draw_quad(fprog_fetch, texA, 0.25f, 0.25f, 0.0f, 0.75f, 1, 1, 1, 1);   /* programmable blending over the orange background */
        CHECK(call(g_c, "sceGxmEndScene", { ctx, 0, nstruct }));
        w32(cbdata, bufs[b]);
        CHECK(call(g_c, "sceGxmDisplayQueueAddEntry", { syncs[(b + 2) % 3], syncs[b], cbdata }));
        if (f == 20) {   /* pixel verification (frame 20: wob is small but nonzero; sample well inside the quads) */
            call(g_c, "sceGxmNotificationWait", { nstruct });
            std::vector<uint8_t> img; uint32_t w, h;
            if (!gxm_debug_readback(bufs[b], &img, &w, &h)) { fprintf(stderr, "readback failed\n"); return 3; }
            float s = (float)w / 960.0f; printf("readback %ux%u (scale %.2f), frame %d\n", w, h, s, f);
            expect_px(img, w, 20, 20, 255, 128, 0, "background (texB orange)", s);
            expect_px(img, w, 940, 20, 255, 128, 0, "background top-right", s);
            expect_px(img, w, 120, 190, 255, 0, 0, "quad A top-left quadrant (red)", s);
            expect_px(img, w, 360, 190, 0, 255, 0, "quad A top-right quadrant (green)", s);
            expect_px(img, w, 120, 330, 0, 0, 255, "quad A bottom-left quadrant (blue)", s);
            expect_px(img, w, 360, 330, 255, 255, 255, "quad A bottom-right quadrant (white)", s);
            expect_px(img, w, 420, 34, 255, 64, 0, "fb_fetch quad (red over orange)", s);
            expect_px(img, w, 540, 34, 128, 192, 0, "fb_fetch quad (green over orange)", s);
            expect_px(img, w, 600, 190, 128, 0, 0, "quad O (RTT) top-left (red*.5)", s);
            expect_px(img, w, 840, 190, 0, 128, 0, "quad O (RTT) top-right (green*.5)", s);
            expect_px(img, w, 600, 330, 0, 0, 255, "quad O (RTT) bottom-left (blue)", s);
            expect_px(img, w, 840, 330, 128, 128, 255, "quad O (RTT) bottom-right (white*(.5,.5,1))", s);
            /* GPU->guest writeback of the offscreen (render-to-texture) surface: scene 1 drew the tinted checker into offbuf (RGBA8 linear, 256x256) */
            call(g_c, "sceGxmFinish", { ctx });
            { const uint8_t *q = g_mem + offbuf + ((size_t)64 * 256 + 64) * 4; bool ok = abs(q[0] - 128) <= 3 && q[1] <= 3 && q[2] <= 3 && q[3] >= 252;
              printf("  guest-memory writeback of RT (64,64)       got %3d,%3d,%3d,%3d expect 128,  0,  0,255  %s\n", q[0], q[1], q[2], q[3], ok ? "ok" : "FAIL"); if (!ok) g_fail++; }
            FILE *pf = fopen("gxm_test_frame.ppm", "wb"); if (pf) { fprintf(pf, "P6\n%u %u\n255\n", w, h); for (size_t i = 0; i < (size_t)w * h; i++) fwrite(&img[i * 4], 1, 3, pf); fclose(pf); }
        }
        shown++;
    }
    call(g_c, "sceGxmDisplayQueueFinish", {}); call(g_c, "sceGxmFinish", { ctx });
    check_routes("RGBA8 display fetch", 0, (uint32_t)shown);
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count();
    printf("%d frames in %.2fs = %.1f fps (display callback waits 1 vblank)\n", shown, secs, shown / secs);
    if (const char *preserve = getenv("GXM_PRESERVE_SPLIT_DEPTH"); preserve && !strcmp(preserve, "1")) {
        uint32_t color = rt_galloc(48, 16), ds = rt_galloc(32, 16);
        for (bool stencil : {false, true}) {
            const uint32_t buf = rt_galloc(256 * 256 * 4, 256), depth = rt_galloc(256 * 256 * 4, 256);
            CHECK(call(g_c, "sceGxmColorSurfaceInit", { color, 0, 0, 0, 0, 256, 256, 256, buf }));
            CHECK(call(g_c, "sceGxmDepthStencilSurfaceInit", { ds, stencil ? 0u : 0x00044000u, 0, 256, depth, 0 }));
            scene(rtobj2, color, ds, 0, 0);
            call(g_c, "sceGxmSetFrontDepthFunc", { ctx, 7u << 22 });
            call(g_c, "sceGxmSetFrontStencilRef", { ctx, 1 });
            call(g_c, "sceGxmSetFrontStencilFunc", { ctx, 7u << 25, 0, 0, 2, 255, 255 });
            draw_quad(fprog_opaque, white_tex, 0.5f, 1, -0.5f, 0, 1, 0, 0, 1);
            call(g_c, "sceGxmSetFrontDepthFunc", { ctx, (stencil ? 7u : 1u) << 22 });
            call(g_c, "sceGxmSetFrontStencilFunc", { ctx, 2u << 25, 0, 0, 0, 255, 255 });
            /* First framebuffer fetch for this target splits the scene after the depth/stencil write. */
            draw_quad(fprog_fetch, white_tex, 1, 1, 0, 0, 0, 0, 1, 1);
            CHECK(call(g_c, "sceGxmEndScene", { ctx, 0, 0 }));
            std::vector<uint8_t> img; uint32_t w, h;
            if (!gxm_debug_readback(buf, &img, &w, &h)) { fprintf(stderr, "split depth/stencil readback failed\n"); return 3; }
            float s = (float)w / 256.0f;
            expect_px(img, w, 64, 128, stencil ? 128 : 255, 0, stencil ? 128 : 0, stencil ? "split preserved stencil mark" : "split preserved depth occluder", s);
            expect_px(img, w, 192, 128, 0, 0, stencil ? 0 : 128, stencil ? "split preserved stencil clear" : "split preserved depth clear", s);

            /* Internal storage must not make the guest's unstored depth valid at the next scene. */
            const uint32_t next = rt_galloc(256 * 256 * 4, 256);
            CHECK(call(g_c, "sceGxmColorSurfaceInit", { color, 0, 0, 0, 0, 256, 256, 256, next }));
            call(g_c, "sceGxmDepthStencilSurfaceSetForceLoadMode", { ds, 2 });
            scene(rtobj2, color, ds, 0, 0);
            draw_quad(fprog_opaque, white_tex, 1, 1, 0, 0, 0, 1, 0, 1);
            CHECK(call(g_c, "sceGxmEndScene", { ctx, 0, 0 }));
            if (!gxm_debug_readback(next, &img, &w, &h)) { fprintf(stderr, "next scene depth/stencil readback failed\n"); return 3; }
            expect_px(img, w, 64, 128, 0, stencil ? 0 : 255, 0, stencil ? "unstored stencil clears next scene" : "unstored depth clears next scene", (float)w / 256.0f);
        }
    }
    if (hold) { while (!quit) { SDL_Event ev; while (SDL_PollEvent(&ev)) if (ev.type == SDL_QUIT) quit = true; SDL_Delay(10); } }
    CHECK(call(g_c, "sceGxmTerminate", {}));
    printf(g_fail ? "TEST FAILED (%d pixel checks)\n" : "ALL TESTS PASSED\n", g_fail);
    return g_fail ? 1 : 0;
}
