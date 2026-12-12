#pragma once

#include <algorithm>
#include <cstdint>

// Single producer and consumer, both under the Android pacing lock.
struct GrPacingWindow {
    static constexpr unsigned CAPACITY = 1024; // Matches FramePacing.SAMPLE_CAPACITY.
    static constexpr int OVERFLOW = -2; // Distinct from a stale capture token (-1).

    void reset() {
        next = count = 0;
        last_us = 0;
        overflow = false;
    }

    void note(uint64_t now_us) {
        if (last_us && now_us > last_us) {
            intervals[next] = now_us - last_us;
            next = (next + 1) % CAPACITY;
            if (count < CAPACITY) ++count;
            else overflow = true;
        }
        last_us = now_us;
    }

    // Report overflow rather than a biased 1% low for a truncated window.
    // Legacy callers can still request the most recent tail as before.
    template<class Interval>
    int drain(Interval *out, unsigned capacity, bool reject_partial) {
        const unsigned n = std::min(count, capacity);
        const bool partial = overflow || n != count;
        overflow = false;
        count = 0;
        if (reject_partial && partial) return OVERFLOW;
        const unsigned first = (next + CAPACITY - n) % CAPACITY;
        const unsigned head = std::min(n, CAPACITY - first);
        std::copy_n(intervals + first, head, out);
        std::copy_n(intervals, n - head, out + head);
        return static_cast<int>(n);
    }

private:
    int64_t intervals[CAPACITY];
    uint64_t last_us = 0;
    unsigned next = 0, count = 0;
    bool overflow = false;
};
