#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>

struct GpuFrameTiming {
    GpuFrameTiming(uint64_t id, uint64_t mask, double period_ns)
        : generation(id), mask(mask), period_ns(period_ns) {}

    const uint64_t generation;

    // Only the completion thread adds timestamps. Use signed offsets from the first
    // timestamp so overlapping intervals and one counter wrap can share a span.
    bool add_interval(uint64_t begin, uint64_t end) {
        const uint64_t sign = (mask >> 1) + 1;
        const uint64_t length = (end - begin) & mask;
        if (length >= sign) return false;
        if (!has_ticks) origin = begin;
        const uint64_t offset = (begin - origin) & mask;
        const int64_t start = offset < sign ? int64_t(offset) : -1 - int64_t(mask - offset);
        if (start > INT64_MAX - int64_t(length)) return false;
        first = std::min(first, start);
        last = std::max(last, start + int64_t(length));
        has_ticks = true;
        return true;
    }

private:
    friend class GpuTiming;

    const uint64_t mask;
    const double period_ns;
    unsigned pending = 0;
    bool presented = false;
    bool valid = true, has_ticks = false;
    uint64_t origin = 0;
    int64_t first = 0, last = 0;
};

class GpuTiming {
public:
    uint64_t generation() const { return active.load(std::memory_order_acquire); }

    uint64_t begin() {
        std::lock_guard<std::mutex> lk(mu);
        reset();
        active.store(++next_generation, std::memory_order_release);
        return next_generation;
    }

    void end(uint64_t generation) {
        std::lock_guard<std::mutex> lk(mu);
        if (active.load(std::memory_order_relaxed) != generation) return;
        active.store(0, std::memory_order_release);
        reset();
    }

    int64_t take_ns(uint64_t generation) {
        std::lock_guard<std::mutex> lk(mu);
        if (active.load(std::memory_order_relaxed) != generation || !sample_frames) return -1;
        const auto mean = int64_t(sample_ns / sample_frames);
        sample_ns = 0;
        sample_frames = 0;
        return mean;
    }

    std::shared_ptr<GpuFrameTiming> boundary(uint64_t mask, double period_ns) {
        if (!generation()) return {};
        std::lock_guard<std::mutex> lk(mu);
        const auto id = active.load(std::memory_order_relaxed);
        if (!id) return {};
        // The first boundary after enabling starts collection. Its preceding frame was partial.
        return std::exchange(open, std::make_shared<GpuFrameTiming>(id, mask, period_ns));
    }

    std::shared_ptr<GpuFrameTiming> attach_submit() {
        if (!generation()) return {};
        std::lock_guard<std::mutex> lk(mu);
        if (open) ++open->pending;
        return open;
    }

    template<typename ReadQueries>
    void complete_submit(GpuFrameTiming &frame, ReadQueries read) {
        // Read before releasing this submission's pending count, without holding the mutex.
        if (frame.valid && frame.generation == generation()) frame.valid = read(frame);
        std::lock_guard<std::mutex> lk(mu);
        --frame.pending;
        finish(frame);
    }

    void presented(GpuFrameTiming &frame) {
        std::lock_guard<std::mutex> lk(mu);
        frame.presented = true;
        finish(frame);
    }

private:
    void reset() {
        open.reset();
        sample_frames = 0;
        sample_ns = 0;
    }

    // mu held. A presented frame is already sealed. If GPU work remains, its last
    // completion will call this again and publish the sample.
    void finish(const GpuFrameTiming &frame) {
        if (!frame.presented || frame.pending || frame.generation != active.load(std::memory_order_relaxed)
                || !frame.valid || !frame.has_ticks) return;
        const uint64_t span = uint64_t(frame.last) - uint64_t(frame.first);
        if (span > frame.mask / 2) return; // ambiguous across timestamp wrap
        const double ns = span * frame.period_ns;
        if (ns >= double(INT64_MAX)) return;
        sample_ns += ns;
        ++sample_frames;
    }

    std::mutex mu;
    std::atomic<uint64_t> active{0};
    std::shared_ptr<GpuFrameTiming> open;
    uint64_t next_generation = 0, sample_frames = 0;
    double sample_ns = 0;
};
