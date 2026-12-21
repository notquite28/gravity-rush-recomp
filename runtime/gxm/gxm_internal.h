/* GxpHeader field names follow Vita3K (GPL-2.0-or-later, https://github.com/Vita3K/Vita3K); see THIRD_PARTY_NOTICES.md */
/* gxm_internal.h - shared declarations of the SceGxm/SceDisplay -> Vulkan layer. Owner: runtime/gxm.
 * Own implementation (Vita3K was used as a behavioural reference only). See SHADER_ABI.md. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <vector>
#include <string>
#include <map>
#include <unordered_map>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <deque>
#include <algorithm>
#include <memory>
#include <chrono>

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <volk.h>

#include "core/rt_export.h"
#include "platform.h"

struct SceGxmInitParamsHost { uint32_t flags = 0, max_pending = 2, callback = 0, cb_data_size = 0, param_buf_size = 0; };

/* ------------------------------------------------------------------------------------------------ */
/* GXM constants (values are the real SDK values)                                                    */
/* ------------------------------------------------------------------------------------------------ */
enum {
    GXM_OK = 0,
    GXM_ERR_UNINITIALIZED = (int)0x805B0000, GXM_ERR_ALREADY_INITIALIZED = (int)0x805B0001,
    GXM_ERR_OUT_OF_MEMORY = (int)0x805B0002, GXM_ERR_INVALID_VALUE = (int)0x805B0003,
    GXM_ERR_INVALID_POINTER = (int)0x805B0004, GXM_ERR_INVALID_ALIGNMENT = (int)0x805B0005,
    GXM_ERR_NOT_WITHIN_SCENE = (int)0x805B0006, GXM_ERR_WITHIN_SCENE = (int)0x805B0007,
    GXM_ERR_NULL_PROGRAM = (int)0x805B0008, GXM_ERR_UNSUPPORTED = (int)0x805B0009,
    GXM_ERR_RESERVE_FAILED = (int)0x805B000B, GXM_ERR_DRIVER = (int)0x805B0017,
    GXM_ERR_UNIFORM_BUFFER_NOT_RESERVED = (int)0x805B0011,
};

enum { GXM_MAX_STREAMS = 16, GXM_MAX_TEX = 16, GXM_MAX_UB = 15, GXM_DEFAULT_UB = 14 };

enum { /* SceGxmPrimitiveType */
    GXM_PRIM_TRIANGLES = 0x00000000u, GXM_PRIM_LINES = 0x04000000u, GXM_PRIM_POINTS = 0x08000000u,
    GXM_PRIM_TRIANGLE_STRIP = 0x0C000000u, GXM_PRIM_TRIANGLE_FAN = 0x10000000u, GXM_PRIM_TRIANGLE_EDGES = 0x14000000u };
enum { GXM_INDEX_U16 = 0, GXM_INDEX_U32 = 0x01000000u };
enum { GXM_CULL_NONE = 0, GXM_CULL_CW = 1, GXM_CULL_CCW = 2 };
enum { GXM_DEPTH_WRITE_DISABLED = 0x00100000u };
enum { GXM_FRAGPROG_DISABLED = 0x00200000u };
enum { GXM_VIS_ENABLED = 0x4000u };
enum { GXM_REGION_NONE = 0, GXM_REGION_ALL = 0x40000000u, GXM_REGION_OUTSIDE = 0x80000000u, GXM_REGION_INSIDE = 0xC0000000u };
enum { GXM_PARAM_ATTRIBUTE = 0, GXM_PARAM_UNIFORM = 1, GXM_PARAM_SAMPLER = 2, GXM_PARAM_AUX = 3, GXM_PARAM_UBUF = 4 };
enum { GXM_PT_F32, GXM_PT_F16, GXM_PT_C10, GXM_PT_U32, GXM_PT_S32, GXM_PT_U16, GXM_PT_S16, GXM_PT_U8, GXM_PT_S8, GXM_PT_AGG };
enum { /* SceGxmAttributeFormat */
    GXM_AF_U8, GXM_AF_S8, GXM_AF_U16, GXM_AF_S16, GXM_AF_U8N, GXM_AF_S8N, GXM_AF_U16N, GXM_AF_S16N, GXM_AF_F16, GXM_AF_F32, GXM_AF_UNTYPED };
enum { /* SceGxmTextureType (<<29 of the 3-bit field) */
    GXM_TT_SWIZZLED = 0x00000000u, GXM_TT_CUBE = 0x40000000u, GXM_TT_LINEAR = 0x60000000u, GXM_TT_TILED = 0x80000000u,
    GXM_TT_SWIZZLED_ARB = 0xA0000000u, GXM_TT_LINEAR_STRIDED = 0xC0000000u, GXM_TT_CUBE_ARB = 0xE0000000u };

/* texture base formats (value of the 5-bit base_format field << 24, plus 0x80000000 for the "format0" ones) */
enum {
    TBF_U8 = 0x00, TBF_S8 = 0x01, TBF_U4U4U4U4 = 0x02, TBF_U8U3U3U2 = 0x03, TBF_U1U5U5U5 = 0x04, TBF_U5U6U5 = 0x05, TBF_S5S5U6 = 0x06,
    TBF_U8U8 = 0x07, TBF_S8S8 = 0x08, TBF_U16 = 0x09, TBF_S16 = 0x0A, TBF_F16 = 0x0B, TBF_U8U8U8U8 = 0x0C, TBF_S8S8S8S8 = 0x0D,
    TBF_U2U10U10U10 = 0x0E, TBF_U16U16 = 0x0F, TBF_S16S16 = 0x10, TBF_F16F16 = 0x11, TBF_F32 = 0x12, TBF_F32M = 0x13,
    TBF_X8S8S8U8 = 0x14, TBF_X8U24 = 0x15, TBF_U32 = 0x17, TBF_S32 = 0x18, TBF_SE5M9M9M9 = 0x19, TBF_F11F11F10 = 0x1A,
    TBF_F16F16F16F16 = 0x1B, TBF_U16U16U16U16 = 0x1C, TBF_S16S16S16S16 = 0x1D, TBF_F32F32 = 0x1E, TBF_U32U32 = 0x1F,
    /* format0 set (bit31 of texFormat): base_format field values 0x00.. map to these */
    TBF_PVRT2BPP = 0x20, TBF_PVRT4BPP = 0x21, TBF_PVRTII2BPP = 0x22, TBF_PVRTII4BPP = 0x23, TBF_UBC1 = 0x25, TBF_UBC2 = 0x26, TBF_UBC3 = 0x27,
    TBF_UBC4 = 0x28, TBF_SBC4 = 0x29, TBF_UBC5 = 0x2A, TBF_SBC5 = 0x2B, TBF_YUV420P2 = 0x30, TBF_YUV420P3 = 0x31, TBF_YUV422 = 0x32,
    TBF_P4 = 0x34, TBF_P8 = 0x35, TBF_U8U8U8 = 0x38, TBF_S8S8S8 = 0x39, TBF_U2F10F10F10 = 0x3A,
};

/* ------------------------------------------------------------------------------------------------ */
/* guest-memory helpers (c->mem is the host base of the guest address space)                         */
/* ------------------------------------------------------------------------------------------------ */
extern uint8_t *g_gmem;   /* == c->mem; set at sceGxmInitialize (and by the test harness) */
static inline uint8_t *H(uint32_t a) { return g_gmem + a; }
static inline float F32(uint32_t bits) { float f; memcpy(&f, &bits, 4); return f; }

/* ------------------------------------------------------------------------------------------------ */
/* GXP program parsing                                                                               */
/* ------------------------------------------------------------------------------------------------ */
#pragma pack(push, 1)
struct GxpHeader {
    uint32_t magic; uint8_t major, minor; uint16_t sdk; uint32_t size, binary_guid, source_guid, program_flags, buffer_flags;
    uint32_t texunit_flags[2]; uint32_t parameter_count, parameters_offset, varyings_offset;
    uint16_t primary_reg_count, secondary_reg_count; uint32_t temp_reg_count1; uint16_t temp_reg_count2, primary_program_phase_count;
    uint32_t primary_program_instr_count, primary_program_offset, secondary_program_instr_count, secondary_program_offset,
        secondary_program_offset_end, scratch_buffer_count, thread_buffer_count, literal_buffer_count, data_buffer_count,
        texture_buffer_count, default_uniform_buffer_count, literal_buffer_data_offset, compiler_version, literals_count,
        literals_offset, uniform_buffer_count, uniform_buffer_offset, dependent_sampler_count, dependent_sampler_offset,
        texture_buffer_dependent_sampler_count, texture_buffer_dependent_sampler_offset, container_count, container_offset,
        sampler_query_info_offset;
};
struct GxpParam {            /* 16 bytes */
    int32_t name_offset; uint8_t cat_type, comp_cont, semantic, semantic_index; uint32_t array_size, resource_index;
    int category() const { return cat_type & 15; }
    int type() const { return cat_type >> 4; }
    int comps() const { return comp_cont & 15; }
    int container() const { return comp_cont >> 4; }
    const char *name() const { return (const char *)this + name_offset; }
};
struct GxpVaryings {         /* 32 bytes */
    uint64_t attrib_pa_regs, untyped_pa_regs; uint32_t vertex_outputs1, vertex_outputs2, texcoord_pack, pad;
};
struct GxpContainer { uint16_t container_index, unk, base_sa_offset, size_in_f32; };
#pragma pack(pop)

struct AttrInfo { uint32_t resource_index, location, comps, ptype, semantic, sem_index, array_size; std::string name; };

struct Program {
    uint32_t guest = 0; const GxpHeader *hdr = nullptr; bool fragment = false; uint64_t hash = 0; uint32_t size = 0;
    uint32_t id = 0;
    std::vector<AttrInfo> attrs;                 /* ATTRIBUTE parameters in ascending resource_index order == location order */
    uint32_t default_words = 0;                  /* default uniform buffer size in 32-bit words */
    uint32_t ub_mem_words[16] = {0};            /* memory-read buffers: exact word count from the shader JSON (0 = unknown) */
    uint32_t ub_words[16] = {0};                 /* per buffer index, words (from containers), 0 = unknown */
    uint32_t ub_listed = 0; bool ub_json = false;   /* bitmask of buffer indices the shader JSON lists (= the only ones the SPIR-V can read); ub_json: sidecar parsed */
    uint32_t ub_used[16] = {0};                  /* per buffer index: highest constant-indexed word the SPIR-V reads (JSON used_words, shadertool/ubextent.py); 0 = unknown/dynamic -> full size */
    uint32_t tex_used = 0;                       /* bitmask of sampler units used */
    uint32_t cube_mask = 0;                      /* bitmask of cube samplers */
    VkShaderModule module = VK_NULL_HANDLE;
    VkShaderModule dsb_module = VK_NULL_HANDLE;
    bool fallback = false;                       /* missing spv -> fallback module */
    bool fb_fetch = false;                       /* fragment program reads the destination colour (subpassInput at set 1 binding 32) */
};

bool gxp_valid(const uint8_t *p);
uint64_t gxp_hash(const uint8_t *p, uint32_t size);
Program *gxp_register(uint32_t guest_addr);      /* parse + load spirv module; cached by guest address+hash */
const GxpParam *gxp_param(const GxpHeader *h, uint32_t i);

/* ------------------------------------------------------------------------------------------------ */
/* textures                                                                                          */
/* ------------------------------------------------------------------------------------------------ */
struct TexInfo {
    uint32_t cw[4];
    uint32_t type;            /* GXM_TT_* */
    uint32_t base;            /* TBF_* (format0 folded in: +0x20 for the 0x80000000 family) */
    uint32_t swz;             /* swizzle_format field (0..7) */
    uint32_t width, height, mips, data, palette, stride;
    uint32_t minf, magf, mipf, u, v, gamma; float lod_bias; float lod_min;
    bool cube;
};
bool tex_parse(const uint32_t cw[4], TexInfo &t);
VkComponentMapping tex_map1(uint32_t swz);

struct TexImage {
    VkFormat fmt = VK_FORMAT_UNDEFINED; VkComponentMapping map{};
    uint32_t w = 0, h = 0, levels = 1, layers = 1;
    std::vector<uint8_t> bytes; std::vector<uint64_t> offs;   /* offs[layer*levels+level] */
    std::vector<uint32_t> lw, lh;                            /* per-level dims */
    bool linear_ok = true;                                    /* filtering supported */
    bool srgb = false;
};
bool tex_decode(const TexInfo &t, TexImage &out, bool srgb_ok);
uint32_t tex_bytes_estimate(const TexInfo &t);               /* bytes of guest memory covered (first level only) */
uint64_t tex_hash_guest(const TexInfo &t);                   /* cheap content hash of the guest data */
extern "C" void gxm_pvrtc_decode(const uint8_t *src, int width, int height, int is_2bpp, uint8_t *dst_rgba);
extern "C" void gxm_pvrtc_decode2(const uint8_t *src, int width, int height, int is_2bpp, int is_ii, uint8_t *dst_rgba);
extern "C" int gxm_pvrtc_size(int width, int height, int is_2bpp);

/* ------------------------------------------------------------------------------------------------ */
/* API-level objects                                                                                 */
/* ------------------------------------------------------------------------------------------------ */
struct SyncObj {
    std::mutex mu; std::condition_variable cv;
    bool released = true;           /* true = free to be rendered to again (display flip done) */
    bool linked = false;            /* has been passed to the display queue (only then do scenes wait on it) */
    uint64_t gpu_serial = 0;        /* submit serial of the scene that last rendered with it as fragment sync */
};

struct BlendInfo { bool valid = false; uint8_t color_mask = 0xF, color_func = 0, alpha_func = 0, color_src = 1, color_dst = 0, alpha_src = 1, alpha_dst = 0; };

struct VertexProgram {
    uint32_t id = 0; Program *prog = nullptr;
    std::vector<VkVertexInputBindingDescription> binds;
    std::vector<VkVertexInputAttributeDescription> attrs;
    uint32_t stream_count = 0;
    uint16_t stream_stride[GXM_MAX_STREAMS] = {0};
};
struct FragmentProgram { uint32_t id = 0; Program *prog = nullptr; Program *vprog = nullptr; BlendInfo blend; uint32_t out_fmt = 0, msaa = 0; };
enum { GXM_MULTISAMPLE_4X = 2, GXM_COLOR_SCALE_NONE = 0 };
struct RenderTargetObj { uint32_t w = 960, h = 544, flags = 0, samples = 0; };

struct StencilState { uint32_t func = 0x0E000000u, fail = 0, zfail = 0, zpass = 0; uint8_t cmask = 0xFF, wmask = 0xFF; uint32_t ref = 0; };

struct Ctx {
    uint32_t guest = 0;
    uint32_t vtx_ring_base = 0, vtx_ring_size = 0, vtx_ring_pos = 0;
    VertexProgram *vp = nullptr; FragmentProgram *fp = nullptr;
    uint32_t streams[GXM_MAX_STREAMS] = {0};
    uint32_t ub[2][GXM_MAX_UB] = {{0}};              /* [0]=vertex [1]=fragment, guest pointers */
    uint32_t ftex[GXM_MAX_TEX][4] = {{0}}; bool ftex_set[GXM_MAX_TEX] = {false};
    uint32_t vtex[GXM_MAX_TEX][4] = {{0}}; bool vtex_set[GXM_MAX_TEX] = {false};
    /* viewport / clip */
    float vx_off = 0, vx_sc = 0, vy_off = 0, vy_sc = 0, vz_off = 0.5f, vz_sc = 0.5f; bool viewport_set = false;
    uint32_t rc_mode = 0, rc_x0 = 0, rc_y0 = 0, rc_x1 = 0, rc_y1 = 0;
    /* raster state */
    uint32_t cull = GXM_CULL_NONE, poly_front = 0, poly_back = 0;
    uint32_t depth_func = 0x01C00000u /*ALWAYS*/, depth_write = 0; int bias_factor = 0, bias_units = 0;
    StencilState stencil;
    bool fp_enable = true;
    /* visibility */
    uint32_t vis_buffer = 0, vis_stride = 0, vis_index = 0; bool vis_enable = false; uint32_t vis_op = 0;
    bool in_scene = false;
    VkPipeline a650_last_draw_pipeline = VK_NULL_HANDLE;   /* last recorded draw in this context, across passes */
    /* draw-path memo of the last texture descriptor set (vk_draw get_texture_set): valid while no texture was set (tex_gen), same programs / pass */
    uint32_t tex_gen = 1;
    struct { const void *vp = nullptr, *fp = nullptr, *col = nullptr; uint64_t gen = 0; uint32_t tgen = 0; bool fp_on = false, self = false; } smemo;   /* "draw samples the surface it renders into" result */
    struct { const void *vp = nullptr, *fp = nullptr; uint64_t pass = 0, att = 0, set = 0; uint32_t gen = 0; int fetch = 0; } tmemo;
};

/* ------------------------------------------------------------------------------------------------ */
/* Vulkan backend interface (gxm_vk.cpp)                                                             */
/* ------------------------------------------------------------------------------------------------ */
struct SurfaceDesc {                      /* decoded SceGxmColorSurface */
    uint32_t data = 0, width = 0, height = 0, stride = 0, format = 0, type = 0, gamma = 0, scale_mode = GXM_COLOR_SCALE_NONE;
    bool valid = false;
};
struct DepthDesc {
    uint32_t format = 0, type = 0, stride = 0, depth_data = 0, stencil_data = 0, flags = 0; float bg_depth = 1.0f; uint8_t bg_stencil = 0; bool valid = false;
};
struct Notif { uint32_t address = 0, value = 0; };

bool  vk_init(const SceGxmInitParamsHost &p);  /* see below */
void  vk_shutdown();
bool  vk_begin_scene(Ctx &c, const RenderTargetObj *rt, const SurfaceDesc &col, const DepthDesc &ds, SyncObj *vsync, SyncObj *fsync);
void  vk_end_scene(Ctx &c, const Notif &vn, const Notif &fn);
void  vk_midscene_flush(Ctx &c, const Notif &vn);
int   vk_draw(Ctx &c, uint32_t prim, uint32_t idxfmt, uint32_t index_data, uint32_t count);
void  vk_finish();                         /* wait until all submitted GPU work finished */
uint64_t vk_last_serial();
void  vk_wait_serial(uint64_t s);
bool  vk_serial_done(uint64_t s);
struct GpuFrameTiming;
using GpuFrameTimingRef = std::shared_ptr<GpuFrameTiming>;
GpuFrameTimingRef vk_gpu_frame_boundary();  /* seal the producer's frame before queuing its display callback */
void vk_gpu_frame_presented(GpuFrameTiming &frame);
extern "C" uint64_t gxm_gpu_timing_begin();
extern "C" void gxm_gpu_timing_end(uint64_t generation);
/* Both outputs are required and are written only when a sample is drained. */
extern "C" bool gxm_gpu_timing_take_ns(uint64_t generation, int64_t *span_ns, int64_t *covered_ns);
/* 0 = Vulkan not initialized, 1 = timestamp pool unavailable, 2 = timestamps available. */
extern "C" int gxm_gpu_timing_status();
/* Empty if unavailable. Valid until the next call on this thread or until it exits. */
extern "C" const char *gxm_gpu_driver_name();
void  vk_invalidate_range(uint32_t addr, uint32_t size);   /* guest memory unmapped/overwritten: drop cached textures */
/* display */
struct DisplayFB { uint32_t base = 0, pitch = 0, pixfmt = 0, width = 960, height = 544; };
bool  vk_present(const DisplayFB &fb);     /* true if the swapchain accepted the present (including SUBOPTIMAL) */
void  vk_set_notification(uint32_t addr, uint32_t value);
void  vk_register_visibility(uint32_t buf);
void gxm_debug_pipeline_stats(uint32_t *total, uint32_t *failed);
bool gxm_debug_fetch_stats(uint32_t *dsb, uint32_t *fetch);   /* returns whether dual-source blending is enabled */
bool gxm_debug_readback(uint32_t data_addr, std::vector<uint8_t> *rgba, uint32_t *w, uint32_t *h);   /* test/debug: read back a rendered color surface (RGBA8 only) */
VkShaderModule vk_create_shader(const uint32_t *words, size_t bytes);
extern const char *vk_shader_dir();
extern const uint32_t g_fallback_vs[], g_fallback_fs[]; extern const size_t g_fallback_vs_size, g_fallback_fs_size;


/* ------------------------------------------------------------------------------------------------ */
/* global state                                                                                      */
/* ------------------------------------------------------------------------------------------------ */
struct GxmGlobals {
    bool initialized = false;
    SceGxmInitParamsHost init;
    float scale = 2.0f;                        /* render target scale factor (env GXM_SCALE / GR_SCALE) */
    std::recursive_mutex mu;                   /* API lock */
    uint32_t notif_region = 0;
    GuestCtx *display_ctx = nullptr;           /* ctx used by the display worker */
};
extern GxmGlobals G;

/* display worker (gxm_display.cpp) */
void display_init();
void display_shutdown();
void display_add_entry(SyncObj *old_buf, SyncObj *new_buf, uint32_t cb_data_guest);
void display_queue_finish();
void display_set_framebuf(GuestCtx *c, uint32_t fb_guest, uint32_t sync);
void display_wait_vblank(uint32_t n_after_set);
void display_wait_displayed();
extern std::atomic<uint64_t> g_present_us, g_vblank_wait_us, g_cb_us, g_gpuwait_us, g_idle_us;
uint32_t display_vcount();

#define GXM_LOGI(...) rt_log(RT_LOG_INFO, "GXM: " __VA_ARGS__)
#define GXM_LOGW(...) rt_log(RT_LOG_WARN, "GXM: " __VA_ARGS__)
#define GXM_LOGE(...) rt_log(RT_LOG_ERROR, "GXM: " __VA_ARGS__)
#define GXM_LOGD(...) rt_log(RT_LOG_DEBUG, "GXM: " __VA_ARGS__)
