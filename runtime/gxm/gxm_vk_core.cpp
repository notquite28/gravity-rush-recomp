/* gxm_vk_core.cpp - Vulkan instance/device, GPU memory, ring arenas, command slots, submission + completion thread, swapchain/present. */
#define VK_ENABLE_BETA_EXTENSIONS   /* VK_KHR_portability_subset */
#include "gxm_vk_internal.h"
#include "gxm_gpu_timing.h"

VkS &V = *new VkS();
float g_wide_aspect = 0.0f;   /* see gxm_vk_internal.h */
uint32_t vkc_wide_full_w() { uint32_t H = (uint32_t)ceilf(408.0f * V.scale); uint32_t W = (uint32_t)(H * g_wide_aspect * 0.5f + 0.5f) * 2u; return W < 64 ? 64 : W; }
/* fraction of the screen width covered by the centred 16:9 HUD region (1 = no widescreen); used by the touch mapping in runtime/input */
std::atomic<int> g_wide_ui_full{0};   /* 1 while the last displayed frame was a 3D screen (touches map over the whole widened image), 0 for 16:9 UI screens */
extern "C" float gxm_hud_fraction(void) { if (g_wide_aspect <= 0.0f || g_wide_ui_full.load() || vkc_aspect_narrow()) return 1.0f; return (float)ceilf(720.0f * V.scale) / (float)vkc_wide_full_w(); }
/* fraction of the screen height covered by the vertically centred HUD band (narrow aspects only: the 16:9 HUD is scaled to the width, so it is shorter than the 3D image) */
extern "C" float gxm_hud_fraction_y(void) { if (!vkc_aspect_narrow() || g_wide_ui_full.load()) return 1.0f; return std::min(1.0f, (float)vkc_wide_full_w() / (float)ceilf(720.0f * V.scale)); }
/* where the last presented image sits in the window, normalised 0..1 (for the platform's touch mapping); returns 0 until the first present */
static std::atomic<float> g_pres_rect[4]; static std::atomic<int> g_pres_valid{0};
extern "C" int gxm_present_rect(float *x0, float *y0, float *x1, float *y1) { if (!g_pres_valid.load()) return 0; *x0 = g_pres_rect[0]; *y0 = g_pres_rect[1]; *x1 = g_pres_rect[2]; *y1 = g_pres_rect[3]; return 1; }
   // leaked on purpose (threads outlive static destruction)
GxmGlobals G;
uint8_t *g_gmem = nullptr;
thread_local int g_cur_slot = -1;
std::recursive_mutex g_be_mu;
GxmProf g_prof;

namespace {
GpuTiming &timing = *new GpuTiming();
std::mutex gpu_info_mu;
int gpu_status = 0;
char gpu_driver[VK_MAX_DRIVER_NAME_SIZE]{};

bool read_gpu_interval(GpuFrameTiming &frame, uint32_t query) {
    uint64_t t[2];
    return vkGetQueryPoolResults(V.dev, V.timing_pool, query, 2, sizeof(t), t, sizeof(t[0]),
                                 VK_QUERY_RESULT_64_BIT) == VK_SUCCESS
        && frame.add_interval(t[0], t[1]);
}

bool collect_gpu_rec(GpuFrameTiming &frame, const SubmitRec &rec) {
    for (const auto &sub : rec.subs) if (!collect_gpu_rec(frame, sub)) return false;
    if (rec.slot < 0) return true;
    if (rec.timing_generation != frame.generation) return false;  // this scene started in another generation
    const uint32_t first = uint32_t(rec.slot) * 4;
    return (!rec.timing_upload || read_gpu_interval(frame, first + 2)) && read_gpu_interval(frame, first);
}

void begin_gpu_interval(VkCommandBuffer cb, uint32_t query) {
    vkCmdResetQueryPool(cb, V.timing_pool, query, 2);
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, V.timing_pool, query);
}
}

GpuFrameTimingRef vk_gpu_frame_boundary() {
    return V.timing_pool ? timing.boundary(V.timing_mask, V.props.limits.timestampPeriod) : nullptr;
}

void vk_gpu_frame_presented(GpuFrameTiming &frame) { timing.presented(frame); }

extern "C" uint64_t gxm_gpu_timing_begin() { return timing.begin(); }
extern "C" void gxm_gpu_timing_end(uint64_t generation) { timing.end(generation); }
extern "C" bool gxm_gpu_timing_take_ns(uint64_t generation, int64_t *span_ns, int64_t *covered_ns) {
    return timing.take_ns(generation, *span_ns, *covered_ns);
}

extern "C" int gxm_gpu_timing_status() {
    std::lock_guard<std::mutex> lk(gpu_info_mu);
    return gpu_status;
}

extern "C" const char *gxm_gpu_driver_name() {
    thread_local char name[VK_MAX_DRIVER_NAME_SIZE];
    std::lock_guard<std::mutex> lk(gpu_info_mu);
    strcpy(name, gpu_driver);
    return name;
}

/* ================================================================================================ */
/* GPU memory sub-allocator                                                                          */
/* ================================================================================================ */
struct MemBlock {
    VkDeviceMemory mem = VK_NULL_HANDLE; uint32_t type = 0; uint64_t size = 0; uint8_t *mapped = nullptr;
    std::vector<std::pair<uint64_t, uint64_t>> freel;   /* sorted (offset,size) */
    bool dedicated = false;
};
static std::vector<MemBlock *> s_blocks; static std::mutex s_mem_mu;

uint32_t gpu_find_type(uint32_t bits, VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred) {
    uint32_t best = ~0u;
    for (uint32_t i = 0; i < V.mem.memoryTypeCount; i++) {
        if (!(bits & (1u << i))) continue;
        VkMemoryPropertyFlags f = V.mem.memoryTypes[i].propertyFlags;
        if ((f & required) != required) continue;
        if ((f & preferred) == preferred) return i;
        if (best == ~0u) best = i;
    }
    /* second pass: any type satisfying 'required' with the most 'preferred' bits */
    return best;
}

Alloc gpu_alloc(const VkMemoryRequirements &req, VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred, bool want_map) {
    Alloc a;
    uint32_t type = gpu_find_type(req.memoryTypeBits, required | preferred, 0);
    if (type == ~0u) type = gpu_find_type(req.memoryTypeBits, required, preferred);
    if (type == ~0u) { GXM_LOGE("no memory type for req bits 0x%x flags 0x%x", req.memoryTypeBits, required); return a; }
    uint64_t gran = V.props.limits.bufferImageGranularity ? V.props.limits.bufferImageGranularity : 1;
    uint64_t al = std::max<uint64_t>(req.alignment, gran);
    uint64_t sz = (req.size + gran - 1) / gran * gran;
    std::lock_guard<std::mutex> lk(s_mem_mu);
    for (MemBlock *b : s_blocks) {
        if (b->type != type || b->dedicated) continue;
        for (size_t i = 0; i < b->freel.size(); i++) {
            uint64_t o = b->freel[i].first, s = b->freel[i].second, ao = (o + al - 1) / al * al;
            if (ao + sz > o + s) continue;
            /* split */
            std::pair<uint64_t, uint64_t> pre = { o, ao - o }, post = { ao + sz, o + s - (ao + sz) };
            b->freel.erase(b->freel.begin() + i);
            if (post.second) b->freel.insert(b->freel.begin() + i, post);
            if (pre.second) b->freel.insert(b->freel.begin() + i, pre);
            a.mem = b->mem; a.off = ao; a.size = sz; a.blk = b; a.mapped = b->mapped ? b->mapped + ao : nullptr;
            return a;
        }
    }
    MemBlock *b = new MemBlock(); b->type = type;
    const uint64_t BLOCK = 128ull << 20;
    b->dedicated = sz >= (48ull << 20);
    b->size = b->dedicated ? sz : std::max(BLOCK, sz);
    VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO }; ai.allocationSize = b->size; ai.memoryTypeIndex = type;
    VkResult r = vkAllocateMemory(V.dev, &ai, nullptr, &b->mem);
    if (r != VK_SUCCESS && !b->dedicated && sz < BLOCK) { /* try a smaller block */
        b->size = std::max<uint64_t>(sz, 16ull << 20); ai.allocationSize = b->size; r = vkAllocateMemory(V.dev, &ai, nullptr, &b->mem);
    }
    if (r != VK_SUCCESS) { GXM_LOGE("vkAllocateMemory(%llu) failed %d", (unsigned long long)b->size, (int)r); delete b; return a; }
    if (want_map || (V.mem.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
        if (V.mem.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
            vkMapMemory(V.dev, b->mem, 0, VK_WHOLE_SIZE, 0, (void **)&b->mapped);
    }
    b->freel.push_back({ 0, b->size });
    s_blocks.push_back(b);
    uint64_t o = 0; b->freel.clear();
    if (b->size > sz) b->freel.push_back({ sz, b->size - sz });
    a.mem = b->mem; a.off = o; a.size = sz; a.blk = b; a.mapped = b->mapped;
    return a;
}

void gpu_free(const Alloc &a) {
    if (!a.blk) return;
    MemBlock *b = a.blk;
    std::lock_guard<std::mutex> lk(s_mem_mu);
    if (b->dedicated) {
        vkFreeMemory(V.dev, b->mem, nullptr);
        s_blocks.erase(std::remove(s_blocks.begin(), s_blocks.end(), b), s_blocks.end());
        delete b; return;
    }
    auto &fl = b->freel; std::pair<uint64_t, uint64_t> n = { a.off, a.size };
    auto it = std::lower_bound(fl.begin(), fl.end(), n);
    it = fl.insert(it, n);
    size_t i = it - fl.begin();
    if (i + 1 < fl.size() && fl[i].first + fl[i].second == fl[i + 1].first) { fl[i].second += fl[i + 1].second; fl.erase(fl.begin() + i + 1); }
    if (i > 0 && fl[i - 1].first + fl[i - 1].second == fl[i].first) { fl[i - 1].second += fl[i].second; fl.erase(fl.begin() + i); }
}

/* ================================================================================================ */
/* helpers                                                                                           */
/* ================================================================================================ */
bool vkc_format_ok(VkFormat f, VkFormatFeatureFlags need) {
    VkFormatProperties p; vkGetPhysicalDeviceFormatProperties(V.phys, f, &p);
    return (p.optimalTilingFeatures & need) == need;
}

void vkc_fill_image_barrier(VkImageMemoryBarrier &b, VkImage img, VkImageAspectFlags asp, VkImageLayout o, VkImageLayout n, VkAccessFlags sa, VkAccessFlags da, uint32_t layers, uint32_t levels) {
    b = VkImageMemoryBarrier{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = sa; b.dstAccessMask = da; b.oldLayout = o; b.newLayout = n; b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img; b.subresourceRange = { asp, 0, levels, 0, layers };
}

VkImageView vkc_make_view(VkImage img, VkFormat fmt, VkImageViewType type, VkImageAspectFlags asp, uint32_t levels, uint32_t layers, VkComponentMapping map) {
    VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO }; vi.image = img; vi.viewType = type; vi.format = fmt; vi.components = map;
    vi.subresourceRange = { asp, 0, levels, 0, layers };
    VkImageView v = VK_NULL_HANDLE; VKCHK(vkCreateImageView(V.dev, &vi, nullptr, &v)); return v;
}

VkShaderModule vk_create_shader(const uint32_t *words, size_t bytes) {
    if (!V.dev) return VK_NULL_HANDLE;
    VkShaderModuleCreateInfo ci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO }; ci.codeSize = bytes; ci.pCode = words;
    VkShaderModule m = VK_NULL_HANDLE;
    VkResult r = vkCreateShaderModule(V.dev, &ci, nullptr, &m);
    if (r != VK_SUCCESS) { GXM_LOGE("vkCreateShaderModule failed %d (size %u)", (int)r, (unsigned)bytes); return VK_NULL_HANDLE; }
    return m;
}

RImg *vkc_create_rimg(uint32_t key, uint32_t w, uint32_t h, VkFormat fmt, bool depth, bool stencil, bool srgb_view) {
    RImg *r = new RImg(); r->key = key; r->w = w; r->h = h; r->fmt = fmt; r->depth = depth; r->stencil = stencil;
    VkImageCreateInfo ci{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO }; ci.imageType = VK_IMAGE_TYPE_2D; ci.format = fmt; ci.extent = { w, h, 1 }; ci.mipLevels = 1; ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (srgb_view) ci.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    VkFormat fl[2] = { fmt, VK_FORMAT_R8G8B8A8_SRGB }; VkImageFormatListCreateInfoKHR fli{ VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO_KHR }; fli.viewFormatCount = 2; fli.pViewFormats = fl;
    if (srgb_view && V.have_fmt_list) ci.pNext = &fli;
    ci.usage = depth ? (VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
                     : (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT);
    if (vkCreateImage(V.dev, &ci, nullptr, &r->img) != VK_SUCCESS) { delete r; return nullptr; }
    VkMemoryRequirements rq; vkGetImageMemoryRequirements(V.dev, r->img, &rq);
    r->mem = gpu_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false);
    if (!r->mem.mem) { vkDestroyImage(V.dev, r->img, nullptr); delete r; return nullptr; }
    vkBindImageMemory(V.dev, r->img, r->mem.mem, r->mem.off);
    VkImageAspectFlags asp = depth ? (VK_IMAGE_ASPECT_DEPTH_BIT | (stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0)) : VK_IMAGE_ASPECT_COLOR_BIT;
    r->view = vkc_make_view(r->img, fmt, VK_IMAGE_VIEW_TYPE_2D, asp, 1, 1, VkComponentMapping{});
    if (srgb_view) r->view_srgb = vkc_make_view(r->img, VK_FORMAT_R8G8B8A8_SRGB, VK_IMAGE_VIEW_TYPE_2D, asp, 1, 1, VkComponentMapping{});
    if (depth) r->view2 = vkc_make_view(r->img, fmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_DEPTH_BIT, 1, 1, VkComponentMapping{});
    return r;
}
void vkc_destroy_rimg_now(RImg *r) {
    if (!r) return;
    vkDestroyImageView(V.dev, r->view, nullptr); if (r->view2) vkDestroyImageView(V.dev, r->view2, nullptr); if (r->view_srgb) vkDestroyImageView(V.dev, r->view_srgb, nullptr); vkDestroyImage(V.dev, r->img, nullptr); gpu_free(r->mem); delete r;
}

void vkc_retire_image(VkImage img, VkImageView v0, VkImageView v1, const Alloc &mem, VkBuffer buf, VkFramebuffer fb) {
    /* attach to the currently recording slot (freed when that slot is recycled) -> see vkc_acquire_slot */
    extern void vkd_retire_to_slot(int slot, VkImage, VkImageView, VkImageView, const Alloc &, VkBuffer, VkFramebuffer);
    if (g_cur_slot < 0) vkc_acquire_slot();
    vkd_retire_to_slot(g_cur_slot, img, v0, v1, mem, buf, fb);
}

/* ================================================================================================ */
/* completion thread                                                                                 */
/* ================================================================================================ */
extern void vkd_complete_rec(SubmitRec &rec);   /* gxm_vk_draw.cpp: visibility readback etc. */

static void comp_main() {
    for (;;) {
        SubmitRec rec;
        {
            std::unique_lock<std::mutex> lk(V.sub_mu);
            V.sub_cv.wait(lk, [] { return V.quit || !V.inflight.empty(); });
            if (V.inflight.empty()) { if (V.quit) return; continue; }
            rec = V.inflight.front();
        }
        const uint64_t fence_start = V.mali_diag ? rt_time_us() : 0;
        bool fence_ok = false;
        for (;;) {
            VkResult r = vkWaitForFences(V.dev, 1, &rec.fence, VK_TRUE, 1000000000ull);
            if (r == VK_SUCCESS) { fence_ok = true; break; }
            if (r != VK_TIMEOUT) { GXM_LOGE("vkWaitForFences failed %d", (int)r); break; }
            if (V.quit) return;
        }
        if (V.mali_diag) g_prof.mali.fence_wait_us.fetch_add(rt_time_us() - fence_start, std::memory_order_relaxed);
        /* Read these queries after the fence and before done_serial allows slot reuse. */
        if (rec.timing_frame) timing.complete_submit(*rec.timing_frame, [&](GpuFrameTiming &frame) {
            if (!fence_ok) return false;
            const uint64_t start = V.mali_diag ? rt_time_us() : 0;
            const bool ok = collect_gpu_rec(frame, rec);
            if (V.mali_diag) g_prof.mali.timestamp_read_us.fetch_add(rt_time_us() - start, std::memory_order_relaxed);
            return ok;
        });
        vkd_complete_rec(rec);
        for (auto &n : rec.notifs) { if (n.addr) { std::atomic_thread_fence(std::memory_order_release); memcpy(g_gmem + n.addr, &n.value, 4); } }
        vkResetFences(V.dev, 1, &rec.fence);
        {
            std::lock_guard<std::mutex> lk(V.sub_mu);
            V.fence_pool.push_back(rec.fence);
            V.inflight.pop_front();
            V.done_serial.store(rec.serial);
        }
        V.done_cv.notify_all();
    }
}

void vk_wait_serial(uint64_t s) {
    if (s == 0) return;
    std::unique_lock<std::mutex> lk(V.sub_mu);
    V.done_cv.wait(lk, [&] { return V.done_serial.load() >= s || V.quit; });
}
bool vk_serial_done(uint64_t s) { return V.done_serial.load() >= s; }
uint64_t vk_last_serial() { std::lock_guard<std::mutex> lk(V.sub_mu); return V.next_serial - 1; }

/* Submit batching: the command buffers of mid-scene splits (no notification / sync object attached, nobody waits for them) are not submitted at once but queued and go out in the
 * same vkQueueSubmit as the next submit of the scene (the scene's final submit, a midscene flush ...): ~13 -> ~6 submits per frame. Guarded by V.queue_mu; slot state is only touched
 * under g_be_mu (a pending slot stays `recording` so it is neither reused nor lets the ring tail move). GXM_BATCH_SUBMIT=0 disables. */
struct PendSub { VkCommandBuffer cbs[2]; uint32_t ncb; SubmitRec rec; int slot; uint64_t re; };
static std::vector<PendSub> g_pend;
static bool g_batch = true;

/* queue_mu held. take_pending: the queued pieces go first in the same submit (their SubmitRec parts ride along in rec.subs). */
static uint64_t submit_locked(const VkCommandBuffer *cbs, uint32_t ncb, VkSemaphore wait, VkPipelineStageFlags wstage, VkSemaphore signal, SubmitRec &rec, bool take_pending) {
    { std::lock_guard<std::mutex> lk(V.sub_mu); if (!V.fence_pool.empty()) { rec.fence = V.fence_pool.back(); V.fence_pool.pop_back(); } }
    if (!rec.fence) {
        VkFenceCreateInfo fi{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        VkResult r = vkCreateFence(V.dev, &fi, nullptr, &rec.fence);
        if (r != VK_SUCCESS) {
            if (wait) rt_fatal("present: vkCreateFence failed after acquire: %d", (int)r);
            GXM_LOGE("vkCreateFence failed: %d", (int)r);
        }
    }
    std::vector<VkCommandBuffer> all; std::vector<int> pslots; std::vector<uint64_t> pre;
    if (take_pending) for (auto &p : g_pend) { for (uint32_t i = 0; i < p.ncb; i++) all.push_back(p.cbs[i]); pslots.push_back(p.slot); pre.push_back(p.re); rec.subs.push_back(std::move(p.rec)); }
    if (take_pending) g_pend.clear();
    for (uint32_t i = 0; i < ncb; i++) all.push_back(cbs[i]);
    VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO }; si.commandBufferCount = (uint32_t)all.size(); si.pCommandBuffers = all.data();
    if (wait) { si.waitSemaphoreCount = 1; si.pWaitSemaphores = &wait; si.pWaitDstStageMask = &wstage; }
    if (signal) { si.signalSemaphoreCount = 1; si.pSignalSemaphores = &signal; }
    {
        std::lock_guard<std::mutex> lk(V.sub_mu);
        rec.serial = V.next_serial++;
    }
    g_prof.submits++;
    if (V.timing_pool && (rec.slot >= 0 || !rec.subs.empty())) rec.timing_frame = timing.attach_submit();
    VkResult r = vkQueueSubmit(V.queue, 1, &si, rec.fence);
    if (r != VK_SUCCESS) {
        /* A failed present submit has not consumed the acquire semaphore. Do not retry it. */
        if (wait) rt_fatal("present: vkQueueSubmit failed after acquire: %d", (int)r);
        GXM_LOGE("vkQueueSubmit failed: %d", (int)r);
    }
    for (size_t i = 0; i < pslots.size(); i++) { Slot &ps = V.slots[pslots[i]]; ps.re = pre[i]; ps.serial = rec.serial; ps.pending = false; ps.recording = false; }
    {
        std::lock_guard<std::mutex> lk(V.sub_mu);
        V.inflight.push_back(rec);
    }
    V.sub_cv.notify_all();
    return rec.serial;
}
static uint64_t submit_raw(const VkCommandBuffer *cbs, uint32_t ncb, VkSemaphore wait, VkPipelineStageFlags wstage, VkSemaphore signal, SubmitRec &rec) {
    std::lock_guard<std::mutex> qk(V.queue_mu);
    return submit_locked(cbs, ncb, wait, wstage, signal, rec, false);   /* present submits leave other threads' pending scene pieces alone (they are not part of any presented frame yet) */
}
/* submit everything queued as one batch (caller holds g_be_mu, or is at shutdown) */
static void flush_pending() {
    std::lock_guard<std::mutex> qk(V.queue_mu);
    if (g_pend.empty()) return;
    SubmitRec rec; rec.slot = -1;
    submit_locked(nullptr, 0, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, rec, true);
}

/* ================================================================================================ */
/* slots                                                                                             */
/* ================================================================================================ */
extern void vkd_slot_reset(int slot);   /* gxm_vk_draw.cpp: clears per-slot caches, frees retired items */

VkCommandBuffer vkc_ucb() {
    Slot &sl = V.slots[g_cur_slot];
    if (!sl.ucb_open) {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VKCHK(vkBeginCommandBuffer(sl.ucb, &bi));
        sl.ucb_open = true;
        if (sl.timing_generation) begin_gpu_interval(sl.ucb, uint32_t(g_cur_slot) * 4 + 2);
    }
    return sl.ucb;
}

bool vkc_acquire_slot() {
    int s = V.next_slot; for (int k = 0; k < NUM_SLOTS && V.slots[s].recording; k++) s = (s + 1) % NUM_SLOTS;
    V.next_slot = (s + 1) % NUM_SLOTS;
    Slot &sl = V.slots[s];
    if (sl.serial) {
        if (!vk_serial_done(sl.serial)) { /* stall: GPU is more than NUM_SLOTS scenes behind */ uint64_t t0 = rt_time_us(); vk_wait_serial(sl.serial); g_prof.slot_us += rt_time_us() - t0; }
    }
    vkd_slot_reset(s);
    VKCHK(vkResetCommandPool(V.dev, sl.pool, 0));
    VKCHK(vkResetDescriptorPool(V.dev, sl.dpool, 0));
    sl.rb = V.ring_head; sl.re = V.ring_head; sl.desc_sets_used = 0; sl.qused = 0;
    VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }; bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKCHK(vkBeginCommandBuffer(sl.cb, &bi)); sl.ucb_open = false;
    sl.timing_generation = V.timing_pool ? timing.generation() : 0;
    if (sl.timing_generation) begin_gpu_interval(sl.cb, uint32_t(s) * 4);
    sl.recording = true; sl.serial = 0;
    g_cur_slot = s;
    return true;
}

static uint64_t ring_tail() {
    uint64_t t = V.ring_head;
    for (int i = 0; i < NUM_SLOTS; i++) {
        const Slot &s = V.slots[i];
        if ((s.recording || (s.serial && !vk_serial_done(s.serial))) && s.rb < t) t = s.rb;
    }
    return t;
}

uint8_t *vkc_ring_alloc(uint64_t bytes, uint64_t align, uint64_t *out_off) {
    const uint64_t R = RING_BYTES;
    if (bytes > R / 2) return nullptr;
    uint64_t p = (V.ring_head + align - 1) / align * align, phys = p % R;
    if (phys + bytes > R) { p += R - phys; phys = 0; }
    for (;;) {
        uint64_t tail = ring_tail();
        if (p + bytes - tail <= R) break;
        /* wait for the oldest in-flight slot (other than the one being recorded) */
        int oldest = -1; uint64_t ob = ~0ull;
        for (int i = 0; i < NUM_SLOTS; i++) {
            const Slot &s = V.slots[i];
            if (!s.recording && s.serial && !vk_serial_done(s.serial) && s.rb < ob) { ob = s.rb; oldest = i; }
        }
        if (oldest < 0) { bool had; { std::lock_guard<std::mutex> qk(V.queue_mu); had = !g_pend.empty(); } if (had) { flush_pending(); continue; } return nullptr; }
        { uint64_t t0 = rt_time_us(); vk_wait_serial(V.slots[oldest].serial); g_prof.ring_us += rt_time_us() - t0; }
    }
    V.ring_head = p + bytes; *out_off = phys;
    return V.ring_ptr + phys;
}

uint64_t vkc_submit_slot(std::vector<Notification> &&notifs, std::vector<SyncObj *> &&syncs, bool keep_open_next) {
    (void)keep_open_next;
    Slot &sl = V.slots[g_cur_slot];
    if (sl.timing_generation) {
        const uint32_t first = uint32_t(g_cur_slot) * 4;
        vkCmdWriteTimestamp(sl.cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, V.timing_pool, first + 1);
        if (sl.ucb_open) vkCmdWriteTimestamp(sl.ucb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, V.timing_pool, first + 3);
    }
    const bool timing_upload = sl.ucb_open;
    VKCHK(vkEndCommandBuffer(sl.cb));
    VkCommandBuffer cbs[2] = { sl.ucb, sl.cb }; uint32_t ncb = 1;
    if (sl.ucb_open) { VKCHK(vkEndCommandBuffer(sl.ucb)); ncb = 2; } else cbs[0] = sl.cb;
    sl.ucb_open = false;
    SubmitRec rec; rec.slot = g_cur_slot; rec.notifs = std::move(notifs); rec.syncs = std::move(syncs);
    rec.timing_generation = sl.timing_generation;
    rec.timing_upload = timing_upload;
    extern void vkd_prepare_rec(SubmitRec &rec);
    vkd_prepare_rec(rec);
    if (g_batch && keep_open_next && rec.notifs.empty() && rec.syncs.empty()) {   /* mid-scene split: nobody waits for it, goes out with the next submit of the scene */
        std::lock_guard<std::mutex> qk(V.queue_mu);
        if (g_pend.size() < 6) {
            PendSub p; p.cbs[0] = cbs[0]; p.cbs[1] = cbs[1]; p.ncb = ncb; p.slot = g_cur_slot; p.re = V.ring_head; p.rec = std::move(rec);
            if (ncb == 1) p.cbs[0] = cbs[0];
            g_pend.push_back(std::move(p)); sl.pending = true; sl.re = V.ring_head; g_cur_slot = -1; g_prof.merged++;
            return 0;
        }
    }
    uint64_t s;
    { std::lock_guard<std::mutex> qk(V.queue_mu); s = submit_locked(cbs, ncb, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, rec, true); }
    sl.re = V.ring_head; sl.serial = s; sl.recording = false; g_cur_slot = -1;
    return s;
}

void vk_finish() {
    if (!V.dev) return;
    flush_pending();
    if (g_cur_slot >= 0) { /* flush what is recorded so far (outside of a render pass only) */ }
    uint64_t s = vk_last_serial();
    vk_wait_serial(s);
}

/* ================================================================================================ */
/* init                                                                                              */
/* ================================================================================================ */
static bool create_instance() {
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)plat_vk_get_instance_proc_addr();
    if (gipa && !getenv("GXM_OWN_LOADER")) volkInitializeCustom(gipa); else if (volkInitialize() != VK_SUCCESS) { GXM_LOGE("no Vulkan loader"); return false; }
    uint32_t ext_n = 0; const char *const *plat_ext = plat_vk_instance_extensions(&ext_n);
    const bool validation = getenv("GXM_VALIDATION") != nullptr;
    const char *layer = "VK_LAYER_KHRONOS_validation";
    VkApplicationInfo ai{ VK_STRUCTURE_TYPE_APPLICATION_INFO }; ai.pApplicationName = "GravityRushPort"; ai.apiVersion = VK_API_VERSION_1_1;
    uint32_t inst_ver = VK_API_VERSION_1_0; if (vkEnumerateInstanceVersion) vkEnumerateInstanceVersion(&inst_ver);
    if (inst_ver < VK_API_VERSION_1_1) ai.apiVersion = VK_API_VERSION_1_0;
    VkInstanceCreateInfo ci{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO }; ci.pApplicationInfo = &ai;
    std::vector<const char *> exts;
    if (ext_n) exts.assign(plat_ext, plat_ext + ext_n);
    const char *portability = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
    bool enumerate_portability = std::any_of(exts.begin(), exts.end(), [portability](const char *ext) {
        return !strcmp(ext, portability);
    });
    if (!enumerate_portability) {
        uint32_t n = 0;
        if (vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr) == VK_SUCCESS && n) {
            std::vector<VkExtensionProperties> available(n);
            VkResult result = vkEnumerateInstanceExtensionProperties(nullptr, &n, available.data());
            if (result == VK_SUCCESS || result == VK_INCOMPLETE) {
                enumerate_portability = std::any_of(available.begin(), available.begin() + n, [portability](const auto &ext) {
                    return !strcmp(ext.extensionName, portability);
                });
                if (enumerate_portability) exts.push_back(portability);
            }
        }
    }
    if (enumerate_portability) ci.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    ci.enabledExtensionCount = (uint32_t)exts.size(); ci.ppEnabledExtensionNames = exts.data();
    ci.enabledLayerCount = validation ? 1 : 0; ci.ppEnabledLayerNames = validation ? &layer : nullptr;
    VkResult r = vkCreateInstance(&ci, nullptr, &V.inst);
    if (validation) {
        if (r == VK_SUCCESS) GXM_LOGI("Vulkan validation: enabled");
        else {
            GXM_LOGW("Vulkan validation: unavailable (%d)", (int)r);
            ci.enabledLayerCount = 0;
            ci.ppEnabledLayerNames = nullptr;
            r = vkCreateInstance(&ci, nullptr, &V.inst);
        }
    }
    if (r != VK_SUCCESS) { GXM_LOGE("vkCreateInstance failed %d", (int)r); return false; }
    volkLoadInstance(V.inst);
    return true;
}

static bool create_device(VkPhysicalDeviceDriverProperties &driver) {
    uint64_t surf = 0;
    if (plat_vk_create_surface(V.inst, &surf) != 0) { GXM_LOGE("plat_vk_create_surface failed"); return false; }
    V.surf = (VkSurfaceKHR)surf;
    uint32_t n = 0; vkEnumeratePhysicalDevices(V.inst, &n, nullptr);
    std::vector<VkPhysicalDevice> devs(n); vkEnumeratePhysicalDevices(V.inst, &n, devs.data());
    GXM_LOGI("enumerated %u physical devices, first=%p inst=%p", n, n ? (void *)devs[0] : nullptr, (void *)V.inst);
    { PFN_vkGetPhysicalDeviceProperties f2 = (PFN_vkGetPhysicalDeviceProperties)vkGetInstanceProcAddr(V.inst, "vkGetPhysicalDeviceProperties"); GXM_LOGI("pfn volk=%p gipa=%p", (void *)vkGetPhysicalDeviceProperties, (void *)f2); }
    int want = getenv("GXM_GPU") ? atoi(getenv("GXM_GPU")) : -1;
    int best = -1, best_score = -1; uint32_t best_q = 0, timestamp_bits = 0;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(devs[i], &p);
        uint32_t qn = 0; vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qs(qn); vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qn, qs.data());
        int qf = -1;
        for (uint32_t q = 0; q < qn; q++) {
            VkBool32 pres = VK_FALSE; vkGetPhysicalDeviceSurfaceSupportKHR(devs[i], q, V.surf, &pres);
            if ((qs[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) && pres) { qf = (int)q; break; }
        }
        GXM_LOGI("GPU %u: %s (api %u.%u.%u, type %d) %s", i, p.deviceName, VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion), VK_VERSION_PATCH(p.apiVersion), (int)p.deviceType, qf >= 0 ? "" : "[no graphics+present queue]");
        if (qf < 0) continue;
        int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 1000 : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 500 : 100;
        if (want == (int)i) score = 100000;
        if (score > best_score) {
            best_score = score; best = (int)i; best_q = (uint32_t)qf;
            timestamp_bits = qs[qf].timestampValidBits;
        }
    }
    if (best < 0) { GXM_LOGE("no suitable Vulkan device"); return false; }
    V.phys = devs[best]; V.qfam = best_q;
    vkGetPhysicalDeviceProperties(V.phys, &V.props); vkGetPhysicalDeviceMemoryProperties(V.phys, &V.mem); vkGetPhysicalDeviceFeatures(V.phys, &V.feats);
    V.timing_mask = timestamp_bits == 64 ? UINT64_MAX : (uint64_t{1} << timestamp_bits) - 1;
    GXM_LOGI("using GPU: %s", V.props.deviceName);
    VkPhysicalDeviceFeatures f{};
    f.fillModeNonSolid = V.feats.fillModeNonSolid; f.shaderClipDistance = V.feats.shaderClipDistance; f.samplerAnisotropy = V.feats.samplerAnisotropy;
    f.depthClamp = V.feats.depthClamp; f.occlusionQueryPrecise = V.feats.occlusionQueryPrecise; f.wideLines = V.feats.wideLines; f.largePoints = V.feats.largePoints;
    f.shaderStorageImageExtendedFormats = VK_FALSE;
    V.have_clip_distance = f.shaderClipDistance; V.have_fill_nonsolid = f.fillModeNonSolid;
    uint32_t en = 0; vkEnumerateDeviceExtensionProperties(V.phys, nullptr, &en, nullptr);
    std::vector<VkExtensionProperties> exts(en); vkEnumerateDeviceExtensionProperties(V.phys, nullptr, &en, exts.data());
    if (vkGetPhysicalDeviceProperties2 &&
        (V.props.apiVersion >= VK_API_VERSION_1_2 || std::any_of(exts.begin(), exts.end(), [](const auto &ext) {
            return !strcmp(ext.extensionName, VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME);
        }))) {
        VkPhysicalDeviceProperties2 props{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver };
        vkGetPhysicalDeviceProperties2(V.phys, &props);
        GXM_LOGI("Vulkan driver: %s (id=%d), %s", driver.driverName, (int)driver.driverID, driver.driverInfo);
    }
    std::vector<const char *> dev_exts = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    const bool have_portability = std::any_of(exts.begin(), exts.end(), [](const auto &ext) {
        return !strcmp(ext.extensionName, VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME);
    });
    if (have_portability) dev_exts.push_back(VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME);
    for (auto &x : exts) if (!strcmp(x.extensionName, "VK_KHR_sampler_mirror_clamp_to_edge")) { dev_exts.push_back("VK_KHR_sampler_mirror_clamp_to_edge"); V.have_mirror_clamp = true; }
    for (auto &x : exts) if (!strcmp(x.extensionName, "VK_KHR_image_format_list")) { dev_exts.push_back("VK_KHR_image_format_list"); V.have_fmt_list = true; }   /* lets tilers keep compression for the sRGB-view (mutable) targets */
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO }; qci.queueFamilyIndex = V.qfam; qci.queueCount = 1; qci.pQueuePriorities = &prio;
    /* framebuffer fetch: prefer VK_EXT/ARM_rasterization_order_attachment_access (Adreno, Mali), else self-dependency + barrier */
    bool have_roaa = false; const char *roaa_name = nullptr;
    for (auto &x : exts) { if (!strcmp(x.extensionName, "VK_EXT_rasterization_order_attachment_access")) { roaa_name = "VK_EXT_rasterization_order_attachment_access"; break; } }
    if (!roaa_name) for (auto &x : exts) if (!strcmp(x.extensionName, "VK_ARM_rasterization_order_attachment_access")) roaa_name = "VK_ARM_rasterization_order_attachment_access";
    VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT roaa{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_FEATURES_EXT };
    VkPhysicalDevicePortabilitySubsetFeaturesKHR portability{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR };
    VkPhysicalDeviceFeatures2 f2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    if (roaa_name) f2.pNext = &roaa;
    if (have_portability) { portability.pNext = f2.pNext; f2.pNext = &portability; }
    if (f2.pNext && vkGetPhysicalDeviceFeatures2) vkGetPhysicalDeviceFeatures2(V.phys, &f2);
    V.have_triangle_fans = !have_portability || portability.triangleFans;
    have_roaa = roaa.rasterizationOrderColorAttachmentAccess == VK_TRUE;
    const char *force = getenv("GXM_FBFETCH");   /* A = raster order, B = barriers, C = both */
    const bool combined_requested = force && (force[0] == 'C' || force[0] == 'c');
    if (force && (force[0] == 'B' || force[0] == 'b')) have_roaa = false;
    const bool combined = combined_requested && have_roaa;
    V.fbf_mode = (have_roaa ? FBF_RASTER_ORDER : 0) | ((!have_roaa || combined) ? FBF_DRAW_BARRIER : 0);
    if (have_roaa) dev_exts.push_back(roaa_name);
    GXM_LOGI("device caps: api %u.%u.%u driver 0x%x mirrorClampToEdge=%d imageFormatList=%d fillModeNonSolid=%d clipDistance=%d maxStorageBufferRange=%u maxPushConstants=%u maxImageDim2D=%u", VK_VERSION_MAJOR(V.props.apiVersion), VK_VERSION_MINOR(V.props.apiVersion), VK_VERSION_PATCH(V.props.apiVersion), V.props.driverVersion, (int)V.have_mirror_clamp, (int)V.have_fmt_list, (int)V.have_fill_nonsolid, (int)V.have_clip_distance, V.props.limits.maxStorageBufferRange, V.props.limits.maxPushConstantsSize, V.props.limits.maxImageDimension2D);
    if (combined_requested && !combined)
        GXM_LOGI("framebuffer fetch: path C needs rasterization-order color attachment access; using path B");
    GXM_LOGI("framebuffer fetch path: %s", combined ? "C (rasterization-order attachment access + by-region barrier before each fb_fetch draw)"
             : have_roaa ? "A (rasterization-order attachment access, no barriers)"
                         : "B (self-dependency + by-region barrier before each fb_fetch draw)");
    V.dual_source_requested = vkc_dsb_requested(getenv("GXM_FBF_DSB"));
    const uint32_t dual_src_attachments = V.props.limits.maxFragmentDualSrcAttachments;
    const bool hdr_blend = vkc_format_ok(VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT);
    V.dual_source_blend = vkc_dsb_enabled(V.dual_source_requested, V.feats.dualSrcBlend, dual_src_attachments, hdr_blend);
    f.dualSrcBlend = V.dual_source_blend;
    GXM_LOGI("dual-source framebuffer blending: requested=%d enabled=%d capability=%d attachments=%u hdr_blend=%d",
             (int)V.dual_source_requested, (int)V.dual_source_blend, (int)V.feats.dualSrcBlend, dual_src_attachments, (int)hdr_blend);
    VkPhysicalDeviceFeatures2 f2en{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 }; f2en.features = f;
    VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT roaa_en{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_FEATURES_EXT };
    roaa_en.rasterizationOrderColorAttachmentAccess = VK_TRUE;
    if (have_roaa) f2en.pNext = &roaa_en;
    VkPhysicalDevicePortabilitySubsetFeaturesKHR portability_en{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR };
    if (have_portability && V.have_triangle_fans) {
        portability_en.triangleFans = VK_TRUE;
        portability_en.pNext = f2en.pNext;
        f2en.pNext = &portability_en;
    }
    VkDeviceCreateInfo dci{ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO }; dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci; dci.pNext = &f2en; dci.pEnabledFeatures = nullptr;
    dci.enabledExtensionCount = (uint32_t)dev_exts.size(); dci.ppEnabledExtensionNames = dev_exts.data();
    VkResult r = vkCreateDevice(V.phys, &dci, nullptr, &V.dev);
    if (r != VK_SUCCESS) { GXM_LOGE("vkCreateDevice failed %d", (int)r); return false; }
    volkLoadDevice(V.dev);
    vkGetDeviceQueue(V.dev, V.qfam, 0, &V.queue);
    return true;
}

static bool compatible_pipeline_cache(const std::vector<uint8_t> &blob, const VkPhysicalDeviceProperties &props) {
    VkPipelineCacheHeaderVersionOne header;
    if (blob.size() < sizeof(header)) return false;
    memcpy(&header, blob.data(), sizeof(header));
    return header.headerSize == sizeof(header) &&
           header.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
           header.vendorID == props.vendorID && header.deviceID == props.deviceID &&
           memcmp(header.pipelineCacheUUID, props.pipelineCacheUUID, VK_UUID_SIZE) == 0;
}

static void create_layouts_and_ring() {
    /* ring buffer */
    VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO }; bi.size = RING_BYTES;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VKCHK(vkCreateBuffer(V.dev, &bi, nullptr, &V.ring));
    VkMemoryRequirements rq; vkGetBufferMemoryRequirements(V.dev, V.ring, &rq);
    V.ring_mem = gpu_alloc(rq, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, true);
    vkBindBufferMemory(V.dev, V.ring, V.ring_mem.mem, V.ring_mem.off);
    V.ring_ptr = V.ring_mem.mapped;
    /* set 0: ring SSBO */
    VkDescriptorSetLayoutBinding b0{ 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };
    VkDescriptorSetLayoutCreateInfo l0{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO }; l0.bindingCount = 1; l0.pBindings = &b0;
    VKCHK(vkCreateDescriptorSetLayout(V.dev, &l0, nullptr, &V.dsl0));
    /* set 1: 16 fragment + 16 vertex samplers */
    VkDescriptorSetLayoutBinding b1[33];
    for (int i = 0; i < 32; i++) b1[i] = { (uint32_t)i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, i < 16 ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT, nullptr };
    b1[32] = { 32, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };   /* framebuffer fetch (fb_in) */
    VkDescriptorSetLayoutCreateInfo l1{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO }; l1.bindingCount = 33; l1.pBindings = b1;
    VKCHK(vkCreateDescriptorSetLayout(V.dev, &l1, nullptr, &V.dsl1));
    VkPushConstantRange pcr{ VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, MAX_PUSH };
    VkDescriptorSetLayout dsls[2] = { V.dsl0, V.dsl1 };
    VkPipelineLayoutCreateInfo pli{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO }; pli.setLayoutCount = 2; pli.pSetLayouts = dsls; pli.pushConstantRangeCount = 1; pli.pPushConstantRanges = &pcr;
    VKCHK(vkCreatePipelineLayout(V.dev, &pli, nullptr, &V.pl));
    /* static set 0 */
    VkDescriptorPoolSize ps{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 };
    VkDescriptorPoolCreateInfo dpi{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO }; dpi.maxSets = 1; dpi.poolSizeCount = 1; dpi.pPoolSizes = &ps;
    VKCHK(vkCreateDescriptorPool(V.dev, &dpi, nullptr, &V.dpool0));
    VkDescriptorSetAllocateInfo dai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO }; dai.descriptorPool = V.dpool0; dai.descriptorSetCount = 1; dai.pSetLayouts = &V.dsl0;
    VKCHK(vkAllocateDescriptorSets(V.dev, &dai, &V.dset0));
    VkDescriptorBufferInfo dbi{ V.ring, 0, VK_WHOLE_SIZE };
    VkWriteDescriptorSet w{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET }; w.dstSet = V.dset0; w.dstBinding = 0; w.descriptorCount = 1; w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w.pBufferInfo = &dbi;
    vkUpdateDescriptorSets(V.dev, 1, &w, 0, nullptr);
    /* pipeline cache */
    std::vector<uint8_t> blob;
    const char *dr = plat_data_root();
    if (dr) {
        V.pcache_path = std::string(dr) + "/pipeline_cache.bin";
        FILE *f = fopen(V.pcache_path.c_str(), "rb");
        if (f) { fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET); if (sz > 0) { blob.resize((size_t)sz); if (fread(blob.data(), 1, blob.size(), f) != blob.size()) blob.clear(); } fclose(f); }
    }
    if (!blob.empty() && !compatible_pipeline_cache(blob, V.props)) {
        GXM_LOGI("Ignoring pipeline cache for an incompatible Vulkan driver");
        blob.clear();
    }
    VkPipelineCacheCreateInfo pci{ VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO }; pci.initialDataSize = blob.size(); pci.pInitialData = blob.empty() ? nullptr : blob.data();
    if (vkCreatePipelineCache(V.dev, &pci, nullptr, &V.pcache) != VK_SUCCESS) { pci.initialDataSize = 0; pci.pInitialData = nullptr; vkCreatePipelineCache(V.dev, &pci, nullptr, &V.pcache); }
    /* slots */
    for (int i = 0; i < NUM_SLOTS; i++) {
        Slot &s = V.slots[i];
        VkCommandPoolCreateInfo cpi{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO }; cpi.queueFamilyIndex = V.qfam;
        VKCHK(vkCreateCommandPool(V.dev, &cpi, nullptr, &s.pool));
        VkCommandBufferAllocateInfo cai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO }; cai.commandPool = s.pool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount = 1;
        VKCHK(vkAllocateCommandBuffers(V.dev, &cai, &s.cb)); VKCHK(vkAllocateCommandBuffers(V.dev, &cai, &s.ucb));
        VkDescriptorPoolSize sz[2] = { { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 32 * 1024 }, { VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1024 } };
        VkDescriptorPoolCreateInfo dp{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO }; dp.maxSets = 1024; dp.poolSizeCount = 2; dp.pPoolSizes = sz;
        VKCHK(vkCreateDescriptorPool(V.dev, &dp, nullptr, &s.dpool));
        VkQueryPoolCreateInfo qi{ VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO }; qi.queryType = VK_QUERY_TYPE_OCCLUSION; qi.queryCount = QUERY_MAX;
        VKCHK(vkCreateQueryPool(V.dev, &qi, nullptr, &s.qpool));
    }
    if (V.timing_mask && V.props.limits.timestampPeriod > 0) {
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = 4 * NUM_SLOTS;
        if (vkCreateQueryPool(V.dev, &qi, nullptr, &V.timing_pool) != VK_SUCCESS)
            V.timing_pool = VK_NULL_HANDLE;
    }
    /* present command buffers */
    VkCommandPoolCreateInfo cpi{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO }; cpi.queueFamilyIndex = V.qfam; cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VKCHK(vkCreateCommandPool(V.dev, &cpi, nullptr, &V.pres_pool));
    VkCommandBufferAllocateInfo cai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO }; cai.commandPool = V.pres_pool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount = PRESENT_CB_COUNT;
    VKCHK(vkAllocateCommandBuffers(V.dev, &cai, V.pres_cb));
}

static void create_dummies() {
    VkSamplerCreateInfo si{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO }; si.magFilter = si.minFilter = VK_FILTER_NEAREST; si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = 0.25f; VKCHK(vkCreateSampler(V.dev, &si, nullptr, &V.dummy_samp));
    /* 1x1 white 2D (index 0) and cube (index 1): upload through a one-shot command buffer */
    VkBuffer stg; VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO }; bi.size = 6 * 4; bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    vkCreateBuffer(V.dev, &bi, nullptr, &stg); VkMemoryRequirements rq; vkGetBufferMemoryRequirements(V.dev, stg, &rq);
    Alloc sm = gpu_alloc(rq, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0, true);
    vkBindBufferMemory(V.dev, stg, sm.mem, sm.off); memset(sm.mapped, 0xFF, 24);
    VkCommandBuffer cb = V.slots[0].cb; vkResetCommandPool(V.dev, V.slots[0].pool, 0);
    VkCommandBufferBeginInfo cbi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }; cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT; vkBeginCommandBuffer(cb, &cbi);
    for (int k = 0; k < 2; k++) {
        uint32_t layers = k ? 6 : 1;
        VkImageCreateInfo ci{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO }; ci.flags = k ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0; ci.imageType = VK_IMAGE_TYPE_2D; ci.format = VK_FORMAT_R8G8B8A8_UNORM;
        ci.extent = { 1, 1, 1 }; ci.mipLevels = 1; ci.arrayLayers = layers; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VKCHK(vkCreateImage(V.dev, &ci, nullptr, &V.dummy_img[k])); vkGetImageMemoryRequirements(V.dev, V.dummy_img[k], &rq);
        V.dummy_mem[k] = gpu_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false); vkBindImageMemory(V.dev, V.dummy_img[k], V.dummy_mem[k].mem, V.dummy_mem[k].off);
        VkImageMemoryBarrier b; vkc_fill_image_barrier(b, V.dummy_img[k], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, layers);
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        VkBufferImageCopy rg{}; rg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, layers }; rg.imageExtent = { 1, 1, 1 };
        vkCmdCopyBufferToImage(cb, stg, V.dummy_img[k], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
        vkc_fill_image_barrier(b, V.dummy_img[k], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, layers);
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        V.dummy_view[k] = vkc_make_view(V.dummy_img[k], VK_FORMAT_R8G8B8A8_UNORM, k ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 1, layers, VkComponentMapping{});
    }
    vkEndCommandBuffer(cb);
    VkSubmitInfo su{ VK_STRUCTURE_TYPE_SUBMIT_INFO }; su.commandBufferCount = 1; su.pCommandBuffers = &cb;
    vkQueueSubmit(V.queue, 1, &su, VK_NULL_HANDLE); vkQueueWaitIdle(V.queue);
    vkDestroyBuffer(V.dev, stg, nullptr); gpu_free(sm);
}

bool vk_init(const SceGxmInitParamsHost &p) {
    (void)p;
    if (V.dev) return true;
    const char *batch = getenv("GXM_BATCH_SUBMIT");
    g_batch = !batch || atoi(batch) != 0;
    const char *diag = getenv("GXM_MALI_DIAG");
    V.mali_diag = diag && !strcmp(diag, "1");
    GXM_LOGI("renderer boot options: GXM_BATCH_SUBMIT=%d GXM_MALI_DIAG=%d", (int)g_batch, (int)V.mali_diag);
    const char *sc = getenv("GXM_SCALE"); if (!sc) sc = getenv("GR_SCALE");
    V.scale = sc ? (float)atof(sc) : G.scale; if (V.scale < 0.5f || V.scale > 4.0f) V.scale = 2.0f;
    {   /* 120 fps mode: the GPU (Adreno, 80-98 % busy at 600-1200 MHz in the S25+ log at scale 3.0) cannot fit 2880x1632 into 8.3 ms; cap the render scale (GXM_SCALE_120=<x>, 0 = no cap; default 2.0) */
        const char *fr = getenv("GR_FRAMERATE"); const char *c120 = getenv("GXM_SCALE_120"); float cap = c120 ? (float)atof(c120) : 2.0f;
        if (fr && atoi(fr) >= 90 && cap >= 0.5f && V.scale > cap) { GXM_LOGI("120 fps: render scale %.2f capped to %.2f (GXM_SCALE_120=0 disables)", V.scale, cap); V.scale = cap; }
    }
    G.scale = V.scale;
    {   /* aspect: GR_ASPECT = native (default) | <number or w:h> (forced display aspect); GR_WIDESCREEN=0 = stock 16:9 (pillarbox).
         * > 16:9 (1.80..3.0): 3D targets widened, HUD 16:9 centred/edge-anchored. 16:9: stock. < 16:9 (< 1.74) and explicitly requested (4:3 ...): 3D targets narrowed, HUD scaled to the width.
         * Native (no number) uses the drawable's aspect but never narrows below 16:9 (a 16:10 tablet just gets bars). */
        const char *ws = getenv("GR_WIDESCREEN"), *as = getenv("GR_ASPECT");
        float ar = 0.0f; bool forced = false;
        if (as && *as) { const char *c = strchr(as, ':'); if (c) { float a = (float)atof(as), b = (float)atof(c + 1); ar = b > 0 ? a / b : 0; } else ar = (float)atof(as); forced = ar > 0.0f; }
        bool on = (ws && atoi(ws) > 0) || ar > 0.0f;
        if (ws && *ws && atoi(ws) <= 0) on = false;
        if (on && ar <= 0.0f) { int w = 0, h = 0; plat_get_drawable_size(&w, &h); if (w > 0 && h > 0) ar = (float)std::max(w, h) / (float)std::min(w, h); }
        if (on && ar > 1.80f) { g_wide_aspect = std::min(ar, 3.0f); GXM_LOGI("widescreen on: aspect %.4f (render targets %ux%u)", g_wide_aspect, vkc_wide_full_w(), (uint32_t)ceilf(408.0f * V.scale)); }
        else if (on && forced && ar >= 1.0f && ar < 1.74f) { g_wide_aspect = ar; GXM_LOGI("narrow aspect on: %.4f (render targets %ux%u, HUD scaled to the width)", g_wide_aspect, vkc_wide_full_w(), (uint32_t)ceilf(408.0f * V.scale)); }
        else if (on) GXM_LOGI("aspect %.3f: stock 16:9 (pillarbox / letterbox on the screen)", ar);
    }
    VkPhysicalDeviceDriverProperties driver{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
    if (!create_instance() || !create_device(driver)) return false;
    const char *barrier = getenv("GXM_A650_CROSS_PASS_BARRIER"), *lrz = getenv("GXM_A650_FETCH_LRZ");
    const bool barrier_requested = barrier && !strcmp(barrier, "1"), lrz_requested = lrz && !strcmp(lrz, "1");
    const bool a650_turnip = driver.driverID == VK_DRIVER_ID_MESA_TURNIP && (V.props.deviceID & 0xffffff00u) == 0x06050000u;
    V.a650_cross_pass_barrier = a650_turnip && barrier_requested;
    V.a650_fetch_lrz = a650_turnip && lrz_requested;
    if (barrier || lrz)
        GXM_LOGI("A650 diagnostic: device=0x%08x pipeline-barrier requested=%d enabled=%d; fetch-LRZ requested=%d enabled=%d",
                 V.props.deviceID, (int)barrier_requested, (int)V.a650_cross_pass_barrier, (int)lrz_requested, (int)V.a650_fetch_lrz);
    create_layouts_and_ring();
    create_dummies();
    extern void vkd_init();
    vkd_init();
    V.comp_thread = std::thread(comp_main);
    {
        std::lock_guard<std::mutex> lk(gpu_info_mu);
        strcpy(gpu_driver, driver.driverName);
        gpu_status = V.timing_pool ? 2 : 1;
    }
    GXM_LOGI("Vulkan backend ready, render scale %.2f", V.scale);
    return true;
}

/* Persist the VkPipelineCache: at shutdown and periodically (the process is usually killed, not shut down), via temp file + rename. */
static void save_pipeline_cache() {
    if (V.pcache_path.empty() || !V.pcache) return;
    size_t sz = 0; vkGetPipelineCacheData(V.dev, V.pcache, &sz, nullptr);
    std::vector<uint8_t> d(sz); if (!sz || vkGetPipelineCacheData(V.dev, V.pcache, &sz, d.data()) != VK_SUCCESS) return;
    std::string tmp = V.pcache_path + ".tmp"; FILE *f = fopen(tmp.c_str(), "wb"); if (!f) return;
    bool ok = fwrite(d.data(), 1, sz, f) == sz; fclose(f);
    if (ok) { remove(V.pcache_path.c_str()); rename(tmp.c_str(), V.pcache_path.c_str()); }
    V.pipe_saved = V.pipe_count;
}
void vk_save_pipeline_cache_if_dirty() { if (V.pipe_count != V.pipe_saved) save_pipeline_cache(); }

void vk_shutdown() {
    {
        std::lock_guard<std::mutex> lk(gpu_info_mu);
        gpu_status = 0;
        gpu_driver[0] = '\0';
    }
    if (!V.dev) return;
    vkDeviceWaitIdle(V.dev);
    { std::lock_guard<std::mutex> lk(V.sub_mu); V.quit = true; }
    V.sub_cv.notify_all(); V.done_cv.notify_all();
    if (V.comp_thread.joinable()) V.comp_thread.join();
    if (V.timing_pool) {
        vkDestroyQueryPool(V.dev, V.timing_pool, nullptr);
        V.timing_pool = VK_NULL_HANDLE;
    }
    save_pipeline_cache();
    GXM_LOGI("Vulkan backend shut down");
    V.dev = VK_NULL_HANDLE;   /* leak the rest: process exits */
}

/* ================================================================================================ */
/* swapchain + present                                                                               */
/* ================================================================================================ */
static void free_swapchain() {
    for (auto s : V.sc.render_done) if (s) vkDestroySemaphore(V.dev, s, nullptr);
    for (auto &s : V.sc.acquire_sem) {
        if (s) vkDestroySemaphore(V.dev, s, nullptr);
        s = VK_NULL_HANDLE;
    }
    V.sc.render_done.clear();
    vkDestroySwapchainKHR(V.dev, V.sc.sc, nullptr);
    V.sc.sc = VK_NULL_HANDLE;
    V.sc.imgs.clear();
}

static void destroy_swapchain() {
    if (!V.sc.sc) return;
    {
        /* Legacy WSI teardown: device idle is not a present fence. */
        std::lock_guard<std::mutex> qk(V.queue_mu);
        vkDeviceWaitIdle(V.dev);
    }
    free_swapchain();
}

static const char *present_mode_name(VkPresentModeKHR mode) {
    switch (mode) {
    case VK_PRESENT_MODE_FIFO_KHR: return "fifo";
    case VK_PRESENT_MODE_MAILBOX_KHR: return "mailbox";
    case VK_PRESENT_MODE_IMMEDIATE_KHR: return "immediate";
    default: return "unknown";
    }
}

static bool create_swapchain() {
    int gen = plat_surface_generation();
    if (V.sc.surf_gen != -1 && gen != V.sc.surf_gen) {   /* surface was lost/recreated: get a new VkSurfaceKHR */
        destroy_swapchain(); vkDestroySurfaceKHR(V.inst, V.surf, nullptr); uint64_t s = 0;
        if (plat_vk_create_surface(V.inst, &s) != 0) return false; V.surf = (VkSurfaceKHR)s;
    }
    V.sc.surf_gen = gen;
    VkSurfaceCapabilitiesKHR caps; VKCHK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(V.phys, V.surf, &caps));
    uint32_t n = 0; vkGetPhysicalDeviceSurfaceFormatsKHR(V.phys, V.surf, &n, nullptr); std::vector<VkSurfaceFormatKHR> fm(n); vkGetPhysicalDeviceSurfaceFormatsKHR(V.phys, V.surf, &n, fm.data());
    VkSurfaceFormatKHR sf = fm.empty() ? VkSurfaceFormatKHR{ VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR } : fm[0];
    for (auto &f : fm) if (f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) { sf = f; break; }
    VkExtent2D ext = caps.currentExtent;
    /* Rotation (Android): currentExtent is in the panel's native orientation. We render unrotated, so ask for IDENTITY and let the compositor rotate;
     * the swapchain extent must then be the *rotated* (display-oriented) size. Falls back to currentTransform (sideways picture) if IDENTITY is unsupported. */
    VkSurfaceTransformFlagBitsKHR pre = caps.currentTransform;
    if (caps.currentTransform != VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) {
        if (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) {
            if (caps.currentTransform & (VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR | VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR | VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_90_BIT_KHR | VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_270_BIT_KHR)) std::swap(ext.width, ext.height);
            pre = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        } else GXM_LOGW("surface rotated (transform 0x%x) and IDENTITY unsupported: picture will be rotated", (unsigned)caps.currentTransform);
    }
    V.sc.pre_identity = (pre == VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR && caps.currentTransform != pre);
    V.sc.want_ext = ext;
    if (ext.width == 0xFFFFFFFFu || ext.width == 0 || ext.height == 0) {
        int w = 0, h = 0; plat_get_drawable_size(&w, &h); ext = { (uint32_t)std::max(w, 16), (uint32_t)std::max(h, 16) };
    }
    if (ext.width == 0 || ext.height == 0) return false;
    uint32_t imgc = std::max(caps.minImageCount + 1, 3u); if (caps.maxImageCount && imgc > caps.maxImageCount) imgc = caps.maxImageCount;
    VkSwapchainKHR old = V.sc.sc;
    VkSwapchainCreateInfoKHR ci{ VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR }; ci.surface = V.surf; ci.minImageCount = imgc; ci.imageFormat = sf.format; ci.imageColorSpace = sf.colorSpace;
    ci.imageExtent = ext; ci.imageArrayLayers = 1; ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT; ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = pre; ci.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    /* The game is already paced by the virtual 60 Hz vblank (sceDisplayWaitSetFrameBuf*), so a blocking FIFO present on top of it would add up (30 fps -> 20 fps).
     * Prefer MAILBOX (latest image wins, never blocks), else IMMEDIATE, else FIFO. GXM_PRESENT_MODE=fifo|mailbox|immediate overrides. */
    const char *want = getenv("GXM_PRESENT_MODE");
    VkPresentModeKHR pm = VK_PRESENT_MODE_FIFO_KHR; { uint32_t pn = 0; vkGetPhysicalDeviceSurfacePresentModesKHR(V.phys, V.surf, &pn, nullptr); std::vector<VkPresentModeKHR> pms(pn); vkGetPhysicalDeviceSurfacePresentModesKHR(V.phys, V.surf, &pn, pms.data());
        bool mb = false, im = false; for (auto m : pms) { if (m == VK_PRESENT_MODE_MAILBOX_KHR) mb = true; if (m == VK_PRESENT_MODE_IMMEDIATE_KHR) im = true; }
        if (want && !strcmp(want, "fifo")) pm = VK_PRESENT_MODE_FIFO_KHR; else if (want && !strcmp(want, "immediate") && im) pm = VK_PRESENT_MODE_IMMEDIATE_KHR; else if (mb) pm = VK_PRESENT_MODE_MAILBOX_KHR; else if (im) pm = VK_PRESENT_MODE_IMMEDIATE_KHR; }
    GXM_LOGI("present mode %d: requested=%s selected=%s", (int)pm, want ? want : "auto", present_mode_name(pm));
    ci.presentMode = pm; ci.clipped = VK_TRUE; ci.oldSwapchain = old;
    VkSwapchainKHR nsc = VK_NULL_HANDLE;
    VkResult r = vkCreateSwapchainKHR(V.dev, &ci, nullptr, &nsc);
    /* Passing oldSwapchain retires it even when creation fails. */
    destroy_swapchain();
    if (r != VK_SUCCESS) { GXM_LOGE("vkCreateSwapchainKHR failed %d", (int)r); return false; }
    V.sc.sc = nsc; V.sc.fmt = sf.format; V.sc.ext = ext;
    n = 0;
    r = vkGetSwapchainImagesKHR(V.dev, nsc, &n, nullptr);
    if (r == VK_SUCCESS) {
        V.sc.imgs.resize(n);
        r = vkGetSwapchainImagesKHR(V.dev, nsc, &n, V.sc.imgs.data());
    }
    if (r != VK_SUCCESS) {
        GXM_LOGE("vkGetSwapchainImagesKHR failed %d", (int)r);
        free_swapchain();
        return false;
    }
    V.sc.imgs.resize(n);
    V.sc.render_done.resize(n);
    VkSemaphoreCreateInfo semi{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    auto create_semaphore = [&](VkSemaphore &out) {
        VkSemaphore s;
        VkResult result = vkCreateSemaphore(V.dev, &semi, nullptr, &s);
        if (result != VK_SUCCESS) {
            GXM_LOGE("swapchain vkCreateSemaphore failed %d", (int)result);
            free_swapchain();
            return false;
        }
        out = s;
        return true;
    };
    for (auto &s : V.sc.render_done) if (!create_semaphore(s)) return false;
    for (auto &s : V.sc.acquire_sem) if (!create_semaphore(s)) return false;
    V.sc.mode = pm;
    if (V.mali_diag) ++g_prof.mali.swapchain_creates;
    GXM_LOGI("swapchain %ux%u, %u images, format %d", ext.width, ext.height, n, (int)sf.format);
    return true;
}

/* The Android WSI wrapper calls this on the presenting thread before converting SUBOPTIMAL to SUCCESS. */
static thread_local bool present_suboptimal_suppressed;
extern "C" void gxm_mali_note_suppressed_suboptimal() { present_suboptimal_suppressed = true; }

void GxmProf::WsiResults::record(VkResult result) {
    ++attempts;
    switch (result) {
    case VK_SUCCESS: ++success; break;
    case VK_SUBOPTIMAL_KHR: ++suboptimal; break;
    case VK_TIMEOUT: ++timeout; break;
    case VK_NOT_READY: ++not_ready; break;
    case VK_ERROR_OUT_OF_DATE_KHR: ++out_of_date; break;
    case VK_ERROR_SURFACE_LOST_KHR: ++surface_lost; break;
    case VK_ERROR_DEVICE_LOST: ++device_lost; break;
    case VK_ERROR_OUT_OF_HOST_MEMORY: ++host_oom; break;
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: ++device_oom; break;
    case VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT: ++exclusive_lost; break;
    case VK_ERROR_VALIDATION_FAILED_EXT: ++validation_failed; break;
    case VK_ERROR_UNKNOWN: ++unknown; break;
    default: ++other; break;
    }
}

static void log_wsi_results(unsigned long long now, const char *operation, const GxmProf::WsiResults &counts) {
    GXM_LOGI("mali-diag mono_us=%llu %s: attempts=%llu accepted=%llu failed=%llu success=%llu suboptimal=%llu timeout=%llu not_ready=%llu out_of_date=%llu surface_lost=%llu device_lost=%llu host_oom=%llu device_oom=%llu exclusive_lost=%llu validation_failed=%llu unknown=%llu other=%llu",
        now, operation, counts.attempts, counts.accepted(), counts.attempts - counts.accepted(), counts.success, counts.suboptimal,
        counts.timeout, counts.not_ready, counts.out_of_date, counts.surface_lost, counts.device_lost, counts.host_oom,
        counts.device_oom, counts.exclusive_lost, counts.validation_failed, counts.unknown, counts.other);
}

static void log_mali_profile(unsigned long long now) {
    const auto &m = g_prof.mali;
    const auto load = [](const std::atomic<uint64_t> &counter) { return (unsigned long long)counter.load(std::memory_order_relaxed); };
    log_wsi_results(now, "acquire", m.acquire);
    log_wsi_results(now, "present", m.present);
    GXM_LOGI("mali-diag mono_us=%llu surface_gen=%d recreates=%llu mode=%s images=%zu suppressed_suboptimal=%llu; completion_us fence_wait=%llu visibility_read=%llu timestamp_read=%llu writeback=%llu; visibility_unavailable=%llu visibility_read_failures=%llu depth_copies=%llu stencil_copies=%llu splits_with_depth=%llu splits_with_depth_discard=%llu async_draws_skipped=%llu",
        now, V.sc.surf_gen, m.swapchain_creates - 1, present_mode_name(V.sc.mode), V.sc.imgs.size(), m.suppressed_suboptimal,
        load(m.fence_wait_us), load(m.vis_read_us), load(m.timestamp_read_us), load(g_prof.wb_us), load(m.vis_unavailable),
        load(m.vis_read_failures), load(m.tap_copies[0]), load(m.tap_copies[1]), load(m.split_depth), load(m.split_depth_discard), load(m.async_skipped));
}

extern RImg *vkd_find_present_image(const DisplayFB &fb);

bool vk_present(const DisplayFB &fb) {
    if (!V.dev) return false;
    RImg *src = vkd_find_present_image(fb);   /* takes g_be_mu: must happen before pres_mu (debug dumps take pres_mu while inside a scene) */
    std::lock_guard<std::mutex> pl(V.pres_mu);
    if (!src) { GXM_LOGW("present: no image for framebuffer 0x%08x", fb.base); return false; }
    if (!V.sc.sc || plat_surface_generation() != V.sc.surf_gen) { if (!create_swapchain()) return false; }
    for (int attempt = 0; attempt < 2; attempt++) {
        int ci = V.pres_cb_next;
        /* The old submit must have consumed this slot's semaphore before WSI signals it again. */
        { uint64_t pw0 = rt_time_us(); if (V.pres_cb_serial[ci]) vk_wait_serial(V.pres_cb_serial[ci]); g_prof.pcbwait_us += rt_time_us() - pw0; }
        VkSemaphore acq = V.sc.acquire_sem[ci];
        uint32_t idx = 0;
        uint64_t pa0 = rt_time_us();
        VkResult r = vkAcquireNextImageKHR(V.dev, V.sc.sc, 1000000000ull, acq, VK_NULL_HANDLE, &idx);
        const uint64_t after_acquire = rt_time_us();
        g_prof.acq_us += after_acquire - pa0;
        if (V.mali_diag) {
            g_prof.mali.acquire.record(r);
            if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
                // A stalled acquire may never reach the normal 300-present summary.
                static uint64_t next_failure_snapshot = 0; // pres_mu
                if (after_acquire >= next_failure_snapshot) {
                    next_failure_snapshot = after_acquire + 5'000'000;
                    log_mali_profile(after_acquire);
                }
            }
        }
        if (r == VK_ERROR_OUT_OF_DATE_KHR) { if (!create_swapchain()) return false; continue; }
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { GXM_LOGW("acquire failed %d", (int)r); return false; }
        VkCommandBuffer cb = V.pres_cb[ci]; vkResetCommandBuffer(cb, 0);
        VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }; bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT; vkBeginCommandBuffer(cb, &bi);
        VkImage dst = V.sc.imgs[idx];
        VkImageMemoryBarrier b[2];
        vkc_fill_image_barrier(b[0], src->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        vkc_fill_image_barrier(b[1], dst, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, b);
        VkClearColorValue cc = { { 0, 0, 0, 1 } }; VkImageSubresourceRange rng{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cc, 1, &rng);
        vkc_fill_image_barrier(b[1], dst, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b[1]);
        float sx = (float)V.sc.ext.width / (float)src->w, sy = (float)V.sc.ext.height / (float)src->h, s = std::min(sx, sy);   /* host image aspect (equals vw:vh unless widescreen widened it) */
        int dw = (int)(src->w * s), dh = (int)(src->h * s), dx = ((int)V.sc.ext.width - dw) / 2, dy = ((int)V.sc.ext.height - dh) / 2;
        { float W = (float)V.sc.ext.width, Hh = (float)V.sc.ext.height; g_pres_rect[0] = dx / W; g_pres_rect[1] = dy / Hh; g_pres_rect[2] = (dx + dw) / W; g_pres_rect[3] = (dy + dh) / Hh; g_pres_valid = 1; }
        VkImageBlit bl{}; bl.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }; bl.dstSubresource = bl.srcSubresource;
        bl.srcOffsets[1] = { (int32_t)src->w, (int32_t)src->h, 1 }; bl.dstOffsets[0] = { dx, dy, 0 }; bl.dstOffsets[1] = { dx + dw, dy + dh, 1 };
        vkCmdBlitImage(cb, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
        vkc_fill_image_barrier(b[0], src->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        vkc_fill_image_barrier(b[1], dst, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT, 0);
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 2, b);
        vkEndCommandBuffer(cb);
        SubmitRec rec; rec.present_cb = ci;
        uint64_t ser = submit_raw(&cb, 1, acq, VK_PIPELINE_STAGE_TRANSFER_BIT, V.sc.render_done[idx], rec);
        V.pres_cb_serial[ci] = ser;
        V.pres_cb_next = (ci + 1) % PRESENT_CB_COUNT;
        VkPresentInfoKHR pi{ VK_STRUCTURE_TYPE_PRESENT_INFO_KHR }; pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &V.sc.render_done[idx]; pi.swapchainCount = 1; pi.pSwapchains = &V.sc.sc; pi.pImageIndices = &idx;
        if (V.mali_diag) present_suboptimal_suppressed = false;
        {
            std::lock_guard<std::mutex> qk(V.queue_mu);
            uint64_t pq0 = rt_time_us(); r = vkQueuePresentKHR(V.queue, &pi); g_prof.presq_us += rt_time_us() - pq0;
        }
        if (V.mali_diag) {
            if (present_suboptimal_suppressed) ++g_prof.mali.suppressed_suboptimal;
            g_prof.mali.present.record(present_suboptimal_suppressed ? VK_SUBOPTIMAL_KHR : r);
        }
        V.frame++; V.epoch++;
        if (V.frame % 300 == 0) GXM_LOGI("gxm perf: vkQueueSubmit %llu (+%llu scene pieces batched into them), direct depth samples %llu, depth/stencil copies %llu, uniform bytes compared %llu MB", (unsigned long long)g_prof.submits.load(), (unsigned long long)g_prof.merged.load(), (unsigned long long)g_prof.tap_direct.load(), (unsigned long long)g_prof.tap_n.load(), (unsigned long long)g_prof.ub_bytes.load() >> 20);
        { extern void vk_save_pipeline_cache_if_dirty(); if (V.frame % 900 == 0) vk_save_pipeline_cache_if_dirty(); }   /* every ~15 s at 60 fps, only if new pipelines appeared */
        if (V.frame % 300 == 0) {
            static uint64_t last = 0;
            const uint64_t now = rt_time_us();
            if (last && now > last) GXM_LOGI("present attempts %llu, %.1f attempts/s recently", (unsigned long long)V.frame, 300e6 / (double)(now - last));
            else GXM_LOGI("present attempts %llu", (unsigned long long)V.frame);
            last = now;
            GXM_LOGI("profile (ms, cumulative): pipeline %llu (%llu), texture-create %llu (%llu), texture-hash %llu, sync-wait %llu, slot-wait %llu, ring-wait %llu, writeback-wait %llu; present internals: acquire %llu pcb-wait %llu queuePresent %llu; display: gpu-wait %llu queue-idle %llu present %llu vblank-wait %llu callback %llu; render-thread cpu (ms): draw %llu [idx-scan+vertex/index copy %llu, uniform copy %llu, descriptor-sets %llu, pipeline-lookup+state+record %llu, of which lock-free pre-pass (index scan + uniform hash) %llu] begin-scene %llu end-scene %llu; scenes %llu draws %llu splits %llu; visibility queries %llu (over-budget %llu), results %llu (zero %llu); split reasons: self-sample %llu fb-fetch-switch %llu ring/desc %llu render-area %llu (area-limited passes %llu); depth/stencil taps %llu (%llu MB), sub-rect crops %llu (%llu MB); uniform buffers re-checked %llu, changed after draw: user buffers %llu, default buffers %llu", (unsigned long long)g_prof.pipe_us / 1000, (unsigned long long)g_prof.pipes.load(), (unsigned long long)g_prof.tex_us / 1000, (unsigned long long)g_prof.texs.load(), (unsigned long long)g_prof.hash_us / 1000, (unsigned long long)g_prof.sync_us / 1000, (unsigned long long)g_prof.slot_us / 1000, (unsigned long long)g_prof.ring_us / 1000, (unsigned long long)g_prof.wb_us / 1000, (unsigned long long)g_prof.acq_us / 1000, (unsigned long long)g_prof.pcbwait_us / 1000, (unsigned long long)g_prof.presq_us / 1000, (unsigned long long)g_gpuwait_us.load() / 1000, (unsigned long long)g_idle_us.load() / 1000, (unsigned long long)g_present_us.load() / 1000, (unsigned long long)g_vblank_wait_us.load() / 1000, (unsigned long long)g_cb_us.load() / 1000, (unsigned long long)g_prof.draw_us / 1000, (unsigned long long)g_prof.s_idx / 1000, (unsigned long long)g_prof.s_ubvb / 1000, (unsigned long long)g_prof.desc_us / 1000, (unsigned long long)g_prof.s_rec / 1000, (unsigned long long)g_prof.pre_us / 1000, (unsigned long long)g_prof.begin_us / 1000, (unsigned long long)g_prof.end_us / 1000, (unsigned long long)g_prof.scenes.load(), (unsigned long long)g_prof.draws.load(), (unsigned long long)g_prof.split.load(), (unsigned long long)g_prof.vis_q.load(), (unsigned long long)g_prof.vis_over.load(), (unsigned long long)g_prof.vis_total.load(), (unsigned long long)g_prof.vis_zero.load(), (unsigned long long)g_prof.split_self.load(), (unsigned long long)g_prof.split_fbf.load(), (unsigned long long)g_prof.split_ring.load(), (unsigned long long)g_prof.split_area.load(), (unsigned long long)g_prof.area_passes.load(), (unsigned long long)g_prof.tap_n.load(), (unsigned long long)g_prof.tap_kb.load() / 1024, (unsigned long long)g_prof.crop_n.load(), (unsigned long long)g_prof.crop_kb.load() / 1024, (unsigned long long)g_prof.ub_checked.load(), (unsigned long long)g_prof.ub_late.load(), (unsigned long long)g_prof.ub_late_def.load());
            if (V.dual_source_requested) GXM_LOGI("framebuffer blend profile (cumulative): dsb_draws=%llu fetch_draws=%llu",
                (unsigned long long)g_prof.dsb_draws.load(std::memory_order_relaxed),
                (unsigned long long)g_prof.fetch_draws.load(std::memory_order_relaxed));
            if (V.mali_diag) log_mali_profile(now);
        }
        if (r == VK_ERROR_OUT_OF_DATE_KHR) create_swapchain();
        else if (r == VK_SUBOPTIMAL_KHR) {   /* only rebuild when the surface size really changed (SUBOPTIMAL is permanent when the compositor rotates for us) */
            VkSurfaceCapabilitiesKHR caps; if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(V.phys, V.surf, &caps) == VK_SUCCESS) {
                VkExtent2D e = caps.currentExtent; if (V.sc.pre_identity && (caps.currentTransform & (VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR | VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR))) std::swap(e.width, e.height);
                if (e.width != 0xFFFFFFFFu && (e.width != V.sc.ext.width || e.height != V.sc.ext.height)) create_swapchain(); } }
        return r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
    }
    return false;
}
