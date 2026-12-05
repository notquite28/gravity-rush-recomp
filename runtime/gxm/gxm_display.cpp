/* gxm_display.cpp - display queue worker (guest callback), sceDisplay frame buffer/vblank emulation (60 Hz virtual vblank). */
#include "gxm_internal.h"
#include <utility>

extern "C" {
int32_t kthread_create(const char *name, uint32_t entry, int prio, uint32_t stack, uint32_t attr, uint32_t affinity);
int kthread_start(int32_t uid, uint32_t arglen, uint32_t argp);
}

namespace {
struct DQEntry { SyncObj *old = nullptr, *nw = nullptr; uint32_t data = 0; GpuFrameTimingRef gpu_frame; };
thread_local GpuFrameTimingRef callback_gpu_frame;
std::mutex dq_mu; std::condition_variable dq_cv; std::deque<DQEntry> dq;
std::atomic<bool> s_quit{ false }; bool s_running = false;
uint32_t cb_bufs[8] = { 0 }; uint32_t cb_next = 0;
uint64_t t0_us = 0;
std::atomic<uint64_t> s_last_set_vc{ 0 }, s_prev_flip{ 0 };
std::atomic<uint64_t> s_last_set_us{ 0 }, s_prev_flip_us{ 0 };   /* free-running (>60 Hz) pacing: wall time of the last SetFrameBuf / of the previous frame boundary */
bool g_free = false;   /* >60 Hz: no vblank grid (a frame that misses its 8.3 ms slot is shown when ready instead of waiting for the next grid line: 60/40 fps quantisation); GXM_VBLANK_GRID=1 = old behaviour */
uint64_t g_vhz = 60;   /* virtual vblank rate: 60 (Vita), 120 when GR_FRAMERATE >= 90 (the 120 fps patch set) */
}
std::atomic<uint64_t> g_present_us{ 0 }, g_vblank_wait_us{ 0 }, g_cb_us{ 0 }, g_gpuwait_us{ 0 }, g_idle_us{ 0 };

uint32_t display_vcount() { return (uint32_t)(((rt_time_us() - t0_us) * g_vhz) / 1000000ull); }

#ifdef _WIN32
#include <windows.h>
/* std::this_thread::sleep_for has ~15.6 ms granularity on Windows: overshoots whole vblanks. Use a high-resolution waitable timer (Win10 1803+), fallback to timeBeginPeriod. */
static void sleep_coarse_us(uint64_t us) {
    static thread_local HANDLE h = nullptr; static thread_local bool tried = false;
    if (!tried) { tried = true; h = CreateWaitableTimerExW(nullptr, nullptr, 0x2 /*CREATE_WAITABLE_TIMER_HIGH_RESOLUTION*/, TIMER_ALL_ACCESS); }
    if (h) { LARGE_INTEGER due; due.QuadPart = -(LONGLONG)(us * 10); if (SetWaitableTimer(h, &due, 0, nullptr, nullptr, FALSE)) { WaitForSingleObject(h, INFINITE); return; } }
    std::this_thread::sleep_for(std::chrono::microseconds(us));
}
#else
static void sleep_coarse_us(uint64_t us) { std::this_thread::sleep_for(std::chrono::microseconds(us)); }
#endif
static void sleep_until_us(uint64_t t) {
    for (;;) {
        uint64_t now = rt_time_us(); if (now >= t) return;
        uint64_t rem = t - now;
        if (rem > 1500) sleep_coarse_us(rem - 1000); else std::this_thread::yield();
    }
}

static void *c_dbg = nullptr;
/* sceDisplayWaitSetFrameBuf(): return when the most recently set frame buffer is on screen (next vblank after the set); no extra frame pacing.
 * (The game calls Multi(2) from the display callback and this one right after; treating it as another 1-vblank wait gave 3 vblanks/frame = 20 fps.) */
void display_wait_displayed() {
    if (g_free) return;   /* MAILBOX shows the frame immediately; the per-frame pacing is display_wait_vblank */
    uint64_t t0 = rt_time_us(), now_vc = display_vcount(), set_vc = s_last_set_vc.load();
    if (!set_vc || set_vc > now_vc) return;
    uint64_t eff = set_vc + 1;
    if (now_vc < eff) sleep_until_us(t0_us + eff * 1000000ull / g_vhz);
    g_vblank_wait_us += rt_time_us() - t0;
}
void display_wait_vblank(uint32_t n) {
    /* Hardware model: sceDisplaySetFrameBuf at time t takes effect at the next vblank eff = floor(vc(t)) + 1; the Multi(n) call returns once at least n vblanks have
     * passed since the previous frame buffer flip. So the frame period is ceil(render/16.7ms) vblanks, at least n (30 fps cap for n = 2). */
    if (n == 0) n = 1;
    uint64_t t0 = rt_time_us();
    if (g_free) {   /* frame boundary = previous boundary + n periods; late -> resync to now (no catch-up, no waiting for a grid line) */
        const uint64_t per = 1000000ull / g_vhz, prev = s_prev_flip_us.load();
        uint64_t target = prev ? prev + n * per : t0;
        if (t0 < target) sleep_until_us(target); else target = t0;
        s_prev_flip_us.store(target);
        g_vblank_wait_us += rt_time_us() - t0;
        return;
    }
    uint64_t now_vc = display_vcount(), set_vc = s_last_set_vc.load(), prev = s_prev_flip.load();
    if (!set_vc || set_vc > now_vc) set_vc = now_vc;
    uint64_t eff = set_vc + 1;
    if (prev + 8 * g_vhz / 60 < eff) prev = eff - n;                              /* far behind (or first frame): do not try to catch up */
    uint64_t target_vc = std::max<uint64_t>(prev + n, eff);
    if (now_vc < target_vc) sleep_until_us(t0_us + target_vc * 1000000ull / g_vhz);
    { static uint64_t nw = 0, sum = 0; static uint64_t lastt = 0; nw++; sum += target_vc - lastt; lastt = target_vc; if (getenv("GXM_PROFILE") && nw % 300 == 0) GXM_LOGI("vblank: %llu waits, n=%u, avg interval %.2f vblanks (set_vc %llu now_vc %llu prev %llu eff %llu)", (unsigned long long)nw, n, (double)sum / 300.0, (unsigned long long)set_vc, (unsigned long long)now_vc, (unsigned long long)prev, (unsigned long long)eff); if (nw % 300 == 0) sum = 0; }
    { static int dbg = 0; if (getenv("GXM_PROFILE") && dbg < 60 && now_vc > 900) { dbg++; GXM_LOGI("wait n=%u thread=%p set_vc=%llu now_vc=%llu prev=%llu eff=%llu -> target %llu (t=%llu us)", n, (void *)c_dbg, (unsigned long long)set_vc, (unsigned long long)now_vc, (unsigned long long)prev, (unsigned long long)eff, (unsigned long long)target_vc, (unsigned long long)(rt_time_us() - t0_us)); } }
    s_prev_flip.store(target_vc);
    g_vblank_wait_us += rt_time_us() - t0;
}

void display_set_framebuf(GuestCtx *c, uint32_t fb_guest, uint32_t sync) {
    (void)sync;
    if (!fb_guest) return;           /* NULL = blank display */
    DisplayFB fb; fb.base = R32(c, fb_guest + 4); fb.pitch = R32(c, fb_guest + 8); fb.pixfmt = R32(c, fb_guest + 12); fb.width = R32(c, fb_guest + 16); fb.height = R32(c, fb_guest + 20);
    if (!fb.base) return;
    uint64_t t0 = rt_time_us();
    s_last_set_vc.store(display_vcount());       /* time of the call, before the (possibly slow) present */
    if (vk_present(fb) && callback_gpu_frame) {
        vk_gpu_frame_presented(*callback_gpu_frame);
        callback_gpu_frame.reset();
    }
    g_present_us += rt_time_us() - t0;
}

static void display_thread(GuestCtx *c) {
    GXM_LOGI("display queue thread started");
    for (;;) {
        DQEntry e;
        {
            std::unique_lock<std::mutex> lk(dq_mu);
            { uint64_t i0 = rt_time_us(); dq_cv.wait(lk, [] { return s_quit.load() || !dq.empty(); }); g_idle_us += rt_time_us() - i0; }
            if (s_quit && dq.empty()) break;
            e = std::move(dq.front());  /* retain its queue slot until the callback returns */
        }
        if (e.nw) { uint64_t s; { std::lock_guard<std::mutex> lk(e.nw->mu); s = e.nw->gpu_serial; } if (s) { uint64_t g0 = rt_time_us(); vk_wait_serial(s); g_gpuwait_us += rt_time_us() - g0; } }
        {
            uint64_t t0 = rt_time_us();
            /* Only SetFrameBuf on this callback thread can consume this entry's frame. */
            callback_gpu_frame = std::move(e.gpu_frame);
            if (G.init.callback) rt_call_guest(c, G.init.callback, 1, e.data);
            callback_gpu_frame.reset();
            g_cb_us += rt_time_us() - t0;
        }
        if (e.old) { { std::lock_guard<std::mutex> lk(e.old->mu); e.old->released = true; } e.old->cv.notify_all(); }
        { std::lock_guard<std::mutex> lk(dq_mu); dq.pop_front(); }
        dq_cv.notify_all();
    }
    GXM_LOGI("display queue thread exit");
}

void display_init() {
    t0_us = rt_time_us();
    { const char *fr = getenv("GR_FRAMERATE"); int f = fr ? atoi(fr) : 0; g_vhz = f >= 90 ? 120 : 60; { const char *gr = getenv("GXM_VBLANK_GRID"); g_free = g_vhz > 60 && !(gr && atoi(gr)); } if (g_free) GXM_LOGI("120 Hz pacing: free-running (no vblank grid)"); if (g_vhz != 60) GXM_LOGI("virtual vblank: %u Hz", (unsigned)g_vhz); }
    uint32_t sz = std::max<uint32_t>(G.init.cb_data_size, 16);
    for (int i = 0; i < 8; i++) { cb_bufs[i] = rt_galloc(sz, 16); memset(H(cb_bufs[i]), 0, sz); }
    s_quit = false;
    uint32_t thunk = rt_make_thunk(display_thread, "SceGxmDisplayQueueThread");
    int32_t uid = kthread_create("SceGxmDisplayQueue", thunk, 0x10000100, 0x10000, 0, 0);
    if (uid < 0) { GXM_LOGE("cannot create display thread (%d)", uid); return; }
    kthread_start(uid, 0, 0);
    s_running = true;
}

void display_shutdown() {
    s_quit = true; dq_cv.notify_all();
}

void display_add_entry(SyncObj *old_buf, SyncObj *new_buf, uint32_t data_guest) {
    uint32_t maxp = std::min<uint32_t>(std::max<uint32_t>(G.init.max_pending, 1), 7);
    std::unique_lock<std::mutex> lk(dq_mu);
    dq_cv.wait(lk, [&] { return dq.size() < maxp || s_quit; });
    DQEntry e; e.old = old_buf; e.nw = new_buf;
    uint32_t buf = cb_bufs[cb_next++ & 7];
    if (data_guest && G.init.cb_data_size) memcpy(H(buf), H(data_guest), G.init.cb_data_size);
    e.data = buf;
    if (old_buf) { std::lock_guard<std::mutex> l2(old_buf->mu); old_buf->linked = true; }
    if (new_buf) { std::lock_guard<std::mutex> l2(new_buf->mu); new_buf->linked = true; new_buf->released = false; }
    e.gpu_frame = vk_gpu_frame_boundary();
    dq.push_back(std::move(e));
    lk.unlock(); dq_cv.notify_all();
}

void display_queue_finish() {
    std::unique_lock<std::mutex> lk(dq_mu);
    if (!dq_cv.wait_for(lk, std::chrono::seconds(5), [] { return dq.empty(); })) GXM_LOGW("DisplayQueueFinish timed out");
}
