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
    auto no_sample = [&](uint64_t generation, const char *what) {
        int64_t span_ns = -1, covered_ns = -2;
        require(!timing.take_ns(generation, span_ns, covered_ns) && span_ns == -1 && covered_ns == -2, what);
    };
    auto sample = [&](uint64_t generation, int64_t span, int64_t covered, const char *what) {
        int64_t span_ns = -1, covered_ns = -2;
        require(timing.take_ns(generation, span_ns, covered_ns) && span_ns == span && covered_ns == covered, what);
    };

    const auto first = timing.begin();
    require(!timing.attach_submit() && !boundary(), "the enable boundary drops the partial frame");

    auto unpresented = timing.attach_submit();
    complete(*unpresented, 10, 100);
    boundary();
    // The callback's present did not succeed, so it cannot mark the frame presented.
    no_sample(first, "completed GPU work without an accepted present is not sampled");

    auto failed = timing.attach_submit();
    auto failed_tail = timing.attach_submit();
    complete(*failed, 20, 80);
    timing.complete_submit(*failed_tail, [](GpuFrameTiming &) { return false; });
    timing.presented(*boundary());
    no_sample(first, "an accepted present cannot make a partial GPU measurement valid");

    auto invalid_wrap = timing.attach_submit();
    auto invalid_tail = timing.attach_submit();
    complete(*invalid_wrap, 0, 1);
    complete(*invalid_tail, 127, 128);
    timing.presented(*boundary());
    no_sample(first, "a frame spanning half the timestamp range is ambiguous");

    auto early = timing.attach_submit();
    auto early_tail = timing.attach_submit();
    complete(*early, 250, 254);
    timing.presented(*boundary());
    no_sample(first, "present acceptance alone cannot publish before the last fence");
    complete(*early_tail, 2, 10);
    sample(first, 16, 12, "the final fence publishes the wrapped span and excludes the gap");

    auto late = timing.attach_submit();
    auto late_tail = timing.attach_submit();
    auto late_gap = timing.attach_submit();
    auto late_right = timing.attach_submit();
    auto late_bridge = timing.attach_submit();
    auto late_duplicate = timing.attach_submit();
    auto late_disjoint = timing.attach_submit();
    complete(*late, 48, 60);
    complete(*late_tail, 40, 56);
    complete(*late_right, 70, 80);
    complete(*late_gap, 62, 66);
    complete(*late_bridge, 58, 72);
    complete(*late_duplicate, 50, 57);
    complete(*late_disjoint, 85, 90);
    auto sealed = boundary();
    no_sample(first, "completed and sealed frames still need present acceptance");
    timing.presented(*sealed);
    sample(first, 50, 45, "out-of-order intervals can bridge multiple gaps without counting overlap twice");

    timing.boundary(UINT64_MAX, 1.0);
    auto wrapped = timing.attach_submit();
    auto wrapped_earlier = timing.attach_submit();
    auto wrapped_gap = timing.attach_submit();
    complete(*wrapped, 1, 6);
    complete(*wrapped_earlier, UINT64_MAX - 4, 2);
    complete(*wrapped_gap, 10, 12);
    timing.presented(*boundary());
    sample(first, 17, 13, "a 64-bit interval can start before wrap and overlap a previously added interval");

    timing.boundary(0xff, 2.5);
    auto scaled = timing.attach_submit();
    auto scaled_tail = timing.attach_submit();
    complete(*scaled, 100, 104);
    complete(*scaled_tail, 108, 110);
    timing.presented(*timing.boundary(0xff, 2.5));
    auto second_scaled = timing.attach_submit();
    complete(*second_scaled, 0, 4);
    timing.presented(*boundary());
    sample(first, 17, 12, "the drain reports separate means after converting ticks to nanoseconds");

    auto zero = timing.attach_submit();
    complete(*zero, 20, 20);
    timing.presented(*boundary());
    sample(first, 0, 0, "equal timestamps produce a valid zero-duration sample");

    auto stale = timing.attach_submit();
    auto stale_tail = timing.attach_submit();
    complete(*stale, 100, 180);
    auto stale_present = boundary();
    timing.end(first);
    const auto second = timing.begin();
    timing.end(first);
    require(!boundary(), "a restart drops its own partial frame");
    timing.presented(*stale_present);
    timing.complete_submit(*stale_tail, [](GpuFrameTiming &) {
        require(false, "queries from a stopped generation must not be read");
        return false;
    });
    auto current = timing.attach_submit();
    complete(*current, 0, 30);
    timing.presented(*boundary());
    no_sample(first, "a stopped sampler cannot drain the restarted run");
    sample(second, 30, 30, "only samples from the restarted run reach its sampler");
    no_sample(second, "a successful drain consumes both samples exactly once");
}
