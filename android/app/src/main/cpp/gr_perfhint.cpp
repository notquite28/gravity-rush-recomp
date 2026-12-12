/* gr_perfhint.cpp - Android Dynamic Performance Framework (ADPF) for the hot game threads, thread placement log,
 * and GPU counters for the PERF log line.
 *
 * APerformanceHint (libandroid, API 33) is resolved with dlsym so the app still loads on API 29-32.
 * One hint session covers the hot threads (GraviteMain, DrawThread, Havok workers, SceGxmDisplayQueue, ...); its target work
 * duration is the frame time (GR_FRAMERATE, 30/60) and every vkQueuePresentKHR reports the present-to-present interval as the
 * actual duration (gr_hint_frame(), called from the present wrapper in platform_android.cpp). When the game misses its frame
 * time the power HAL raises the CPU clocks for those threads; when it is on time the clocks may come down again.
 *
 * Env: GR_HINT=0 disables everything here, GR_HINT_LOG=1 logs every session (re)creation. Threads are found by name in
 * /proc/self/task (the guest kernel layer names every host thread), re-scanned every 2 s because guest threads appear late.
 */
#include "gr_log.h"

#include <atomic>
#include <string>
#include <utility>
#include <vector>
#include <dirent.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

namespace {

struct APerformanceHintManager; struct APerformanceHintSession;
typedef APerformanceHintManager *(*PFN_getManager)(void);
typedef APerformanceHintSession *(*PFN_createSession)(APerformanceHintManager *, const int32_t *, size_t, int64_t);
typedef int (*PFN_report)(APerformanceHintSession *, int64_t);
typedef int (*PFN_updateTarget)(APerformanceHintSession *, int64_t);
typedef void (*PFN_close)(APerformanceHintSession *);
typedef int64_t (*PFN_minInterval)(APerformanceHintManager *);

PFN_getManager p_get; PFN_createSession p_create; PFN_report p_report; PFN_updateTarget p_update; PFN_close p_close;
APerformanceHintManager *g_mgr;
APerformanceHintSession *g_sess;
pthread_mutex_t g_sess_lock = PTHREAD_MUTEX_INITIALIZER;
std::atomic<int64_t> g_target_ns{33333333};
std::atomic<uint64_t> g_last_present_ns{0};
std::atomic<bool> g_enabled{false};
std::vector<int32_t> g_session_tids;
std::atomic<int> g_reports{0};
bool g_mali_diag = false;

uint64_t mono_ns() { timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }

bool is_hot(const char *n) {
    return !strcmp(n, "GraviteMain") || !strcmp(n, "DrawThread") || !strcmp(n, "HavokWorkerThread") ||
           !strcmp(n, "SceGxmDisplayQueue") || !strncmp(n, "Gfx::Render", 11) || !strcmp(n, "Gfx::VisibilityTestThread") ||
           !strncmp(n, "GRAVITEANIM", 11) || !strncmp(n, "gxm", 3);
}

struct Tk { int tid; char name[20]; };
std::vector<Tk> scan_threads() {
    std::vector<Tk> v;
    if (DIR *d = opendir("/proc/self/task")) {
        while (dirent *e = readdir(d)) {
            int tid = atoi(e->d_name);
            if (tid <= 0) continue;
            char p[64]; snprintf(p, sizeof p, "/proc/self/task/%d/comm", tid);
            FILE *f = fopen(p, "r"); if (!f) continue;
            Tk t{}; t.tid = tid;
            if (fgets(t.name, sizeof t.name, f)) { char *nl = strpbrk(t.name, "\r\n"); if (nl) *nl = 0; v.push_back(t); }
            fclose(f);
        }
        closedir(d);
    }
    return v;
}

/* "Cpus_allowed_list" and the CPU the thread last ran on (field 39 of stat) */
void placement(int tid, int *last_cpu, char *allowed, size_t alen) {
    *last_cpu = -1; allowed[0] = 0;
    char p[64]; snprintf(p, sizeof p, "/proc/self/task/%d/stat", tid);
    if (FILE *f = fopen(p, "r")) {
        char buf[1024]; size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[n] = 0;
        if (char *rp = strrchr(buf, ')')) {
            char *s = rp + 2; int field = 3;   /* field 3 = state */
            while (*s && field < 39) { s = strchr(s, ' '); if (!s) break; s++; field++; }
            if (s && field == 39) *last_cpu = atoi(s);
        }
    }
    snprintf(p, sizeof p, "/proc/self/task/%d/status", tid);
    if (FILE *f = fopen(p, "r")) {
        char ln[256];
        while (fgets(ln, sizeof ln, f)) if (!strncmp(ln, "Cpus_allowed_list:", 18)) {
            char *v = ln + 18; while (*v == ' ' || *v == '\t') v++;
            char *nl = strpbrk(v, "\r\n"); if (nl) *nl = 0;
            snprintf(allowed, alen, "%s", v); break;
        }
        fclose(f);
    }
}

void log_placement(const std::vector<Tk> &ts) {
    for (auto &t : ts) {
        if (!is_hot(t.name) && strncmp(t.name, "sndx", 4)) continue;
        int cpu; char al[64]; placement(t.tid, &cpu, al, sizeof al);
        gr_log(GR_LOG_INFO, "PERF placement: %s[%d] last cpu %d, allowed %s", t.name, t.tid, cpu, al);
    }
}

void rebuild_session(const std::vector<Tk> &ts) {
    std::vector<int32_t> tids;
    for (auto &t : ts) if (is_hot(t.name)) tids.push_back(t.tid);
    if (tids == g_session_tids || tids.empty()) return;
    const size_t count = tids.size();
    APerformanceHintSession *ns = p_create(g_mgr, tids.data(), count, g_target_ns.load());
    if (!ns) {
        static bool logged_candidates = false;
        if (g_mali_diag && !logged_candidates) {
            logged_candidates = true;
            for (const auto &t : ts) {
                if (!is_hot(t.name)) continue;
                char path[64];
                snprintf(path, sizeof path, "/proc/self/task/%d", t.tid);
                gr_log(GR_LOG_WARN, "ADPF: candidate %s tid=%d in_task_dir=%s", t.name, t.tid,
                    access(path, F_OK) == 0 ? "yes" : "no");
            }
        }
        gr_log(GR_LOG_WARN, "ADPF: APerformanceHint_createSession failed for %zu threads", count);
        g_session_tids = std::move(tids);
        return;
    }
    pthread_mutex_lock(&g_sess_lock);
    APerformanceHintSession *old = g_sess; g_sess = ns;
    pthread_mutex_unlock(&g_sess_lock);
    if (old) p_close(old);
    g_session_tids = std::move(tids);
    std::string names;
    for (auto &t : ts) if (is_hot(t.name)) { char b[48]; snprintf(b, sizeof b, " %s[%d]", t.name, t.tid); names += b; }
    gr_log(GR_LOG_INFO, "ADPF: hint session over %zu threads, target %.2f ms:%s", count, g_target_ns.load() / 1e6, names.c_str());
}

/* ---- GPU counters (Adreno kgsl sysfs, then generic devfreq) ---- */
long rd_long(const char *p) { FILE *f = fopen(p, "r"); if (!f) return -1; long v = -1; if (fscanf(f, "%ld", &v) != 1) v = -1; fclose(f); return v; }

void *hint_thread(void *) {
    uint64_t last_place = 0;
    for (;;) {
        std::vector<Tk> ts = scan_threads();
        if (g_enabled.load()) rebuild_session(ts);
        uint64_t t = mono_ns();
        if (t - last_place > 15000000000ull) { last_place = t; log_placement(ts); }
        sleep(2);
    }
    return nullptr;
}

} // namespace

extern "C" {

/* cumulative GPU state for the PERF line; returns -1 when unreadable */
long gr_gpu_clock_mhz(void) {
    static const char *const hz[] = {"/sys/class/kgsl/kgsl-3d0/gpuclk", "/sys/class/kgsl/kgsl-3d0/devfreq/cur_freq",
                                     "/sys/class/devfreq/3d00000.qcom,kgsl-3d0/cur_freq", nullptr};
    for (int i = 0; hz[i]; i++) { long v = rd_long(hz[i]); if (v > 1000000) return v / 1000000; if (v > 0) return v; }
    long v = rd_long("/sys/class/kgsl/kgsl-3d0/clock_mhz"); return v > 0 ? v : -1;
}

long gr_gpu_busy_pct(void) {
    long v = rd_long("/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage");
    if (v >= 0) return v;
    /* "gpubusy": "<busy> <total>" since the previous read */
    if (FILE *f = fopen("/sys/class/kgsl/kgsl-3d0/gpubusy", "r")) {
        long b = 0, t = 0; int n = fscanf(f, "%ld %ld", &b, &t); fclose(f);
        if (n == 2 && t > 0) return b * 100 / t;
    }
    return -1;
}

void gr_hint_start(void) {
    const char *off = getenv("GR_HINT");
    if (off && !atoi(off)) { gr_log(GR_LOG_INFO, "ADPF: disabled (GR_HINT=0)"); return; }
    const char *diag = getenv("GXM_MALI_DIAG");
    g_mali_diag = diag && !strcmp(diag, "1");
    int fps = getenv("GR_FRAMERATE") ? atoi(getenv("GR_FRAMERATE")) : 30;
    if (fps < 20 || fps > 240) fps = 30;
    g_target_ns = 1000000000ll / fps;
    /* the reported "work duration" is the present-to-present interval, which the frame pacing sleep pins at the frame time itself: a target equal to the frame time reads as "exactly on time" and the
     * governor never raises clocks. At >= 90 fps use a tighter target (GR_HINT_TARGET_PCT, default 80 %) so the interval of a paced frame reads as late and the clocks stay up. */
    if (fps >= 90) { int pct = getenv("GR_HINT_TARGET_PCT") ? atoi(getenv("GR_HINT_TARGET_PCT")) : 80; if (pct >= 40 && pct <= 100) g_target_ns = g_target_ns.load() * pct / 100; }
    void *h = dlopen("libandroid.so", RTLD_NOW);
    if (h) {
        p_get = (PFN_getManager)dlsym(h, "APerformanceHint_getManager");
        p_create = (PFN_createSession)dlsym(h, "APerformanceHint_createSession");
        p_report = (PFN_report)dlsym(h, "APerformanceHint_reportActualWorkDuration");
        p_update = (PFN_updateTarget)dlsym(h, "APerformanceHint_updateTargetWorkDuration");
        p_close = (PFN_close)dlsym(h, "APerformanceHint_closeSession");
    }
    if (p_get && p_create && p_report && p_close) g_mgr = p_get();
    if (g_mgr) {
        g_enabled = true;
        gr_log(GR_LOG_INFO, "ADPF: APerformanceHint available, frame target %.2f ms (%d fps)", g_target_ns.load() / 1e6, fps);
    } else {
        gr_log(GR_LOG_INFO, "ADPF: APerformanceHint not available on this device (needs Android 13+)");
    }
    pthread_t th;
    if (pthread_create(&th, nullptr, hint_thread, nullptr) == 0) pthread_detach(th);
}

/* called once per presented frame (any thread, in practice the display/present thread) */
void gr_hint_frame(void) {
    if (!g_enabled.load(std::memory_order_relaxed)) return;
    uint64_t now = mono_ns();
    uint64_t prev = g_last_present_ns.exchange(now);
    if (!prev) return;
    int64_t dt = (int64_t)(now - prev);
    if (dt > 100000000) dt = 100000000;   /* a stall (loading, pause) is not a work duration */
    if (pthread_mutex_trylock(&g_sess_lock) == 0) {
        if (g_sess) { p_report(g_sess, dt); g_reports.fetch_add(1, std::memory_order_relaxed); }
        pthread_mutex_unlock(&g_sess_lock);
    }
}

int gr_hint_reports(void) { return g_reports.load(); }

}
