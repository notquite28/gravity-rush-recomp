#include "../gxm_gpu_timing.h"

#include <cstdio>
#include <cstdlib>

static void require(bool success, const char *what) {
    if (success) return;
    std::fprintf(stderr, "%s\n", what);
    std::exit(1);
}

int main() {
    GpuTiming timing;
    auto boundary = [&] { return timing.boundary(0xff, 1.0); };
    auto complete = [&](GpuFrameTiming &frame, uint64_t start, uint64_t stop) {
        timing.complete_submit(frame, [&](GpuFrameTiming &f) { return f.add_interval(start, stop); });
    };

    const auto first = timing.begin();
    require(!timing.attach_submit() && !boundary(), "the enable boundary drops the partial frame");

    auto unpresented = timing.attach_submit();
    complete(*unpresented, 10, 100);
    boundary();
    // The callback's present did not succeed, so it cannot mark the frame presented.
    require(timing.take_ns(first) == -1, "completed GPU work without an accepted present is not sampled");

    auto failed = timing.attach_submit();
    auto failed_tail = timing.attach_submit();
    complete(*failed, 20, 80);
    timing.complete_submit(*failed_tail, [](GpuFrameTiming &) { return false; });
    timing.presented(*boundary());
    require(timing.take_ns(first) == -1, "an accepted present cannot make a partial GPU measurement valid");

    auto early = timing.attach_submit();
    auto early_tail = timing.attach_submit();
    complete(*early, 250, 254);
    timing.presented(*boundary());
    require(timing.take_ns(first) == -1, "present acceptance alone cannot publish before the last fence");
    complete(*early_tail, 2, 10);
    require(timing.take_ns(first) == 16, "the final fence publishes the elapsed span across wrap, with no next scene");

    auto late = timing.attach_submit();
    auto late_tail = timing.attach_submit();
    complete(*late, 48, 60);
    complete(*late_tail, 40, 56);
    auto sealed = boundary();
    require(timing.take_ns(first) == -1, "completed and sealed frames still need present acceptance");
    timing.presented(*sealed);
    require(timing.take_ns(first) == 20, "the final present publishes the elapsed span with overlap counted once");

    auto stale = timing.attach_submit();
    complete(*stale, 100, 180);
    auto stale_present = boundary();
    timing.end(first);
    const auto second = timing.begin();
    timing.end(first);
    require(!boundary(), "a restart drops its own partial frame");
    timing.presented(*stale_present);
    auto current = timing.attach_submit();
    complete(*current, 0, 30);
    timing.presented(*boundary());
    require(timing.take_ns(first) == -1, "a stopped sampler cannot drain the restarted run");
    require(timing.take_ns(second) == 30, "only samples from the restarted run reach its sampler");
    require(timing.take_ns(second) == -1, "a successful drain consumes the samples exactly once");
}
