package com.gravityport.app;

import java.util.Arrays;

/** Intervals between accepted presents, in microseconds. */
final class FramePacing {
    static final int SAMPLE_CAPACITY = 1024; // Matches kPacingSamples in platform_android.cpp.
    private static final int GRAPH_COLUMNS = 28;
    private static final String BARS = "▁▂▃▄▅▆▇█";

    private FramePacing() {}

    /** One FPS popup run. Returns a new display value in tenths of an FPS, or -1 to leave it alone. */
    static final class PresentRate {
        private long lastCount = -1, lastMs, shownTenths = -1;

        long sampleTenths(long count, long nowMs) {
            long elapsed = nowMs - lastMs;
            long frames = count - lastCount;
            boolean hasDelta = lastCount >= 0 && frames >= 0 && elapsed > 0;
            lastMs = nowMs;
            lastCount = count;
            if (!hasDelta) return -1;
            long tenths = Math.round(frames * 10_000.0 / elapsed);
            if (tenths == shownTenths) return -1;
            shownTenths = tenths;
            return tenths;
        }
    }

    static String graph(long[] intervals, int count) {
        int columns = Math.min(count, GRAPH_COLUMNS);
        StringBuilder graph = new StringBuilder(columns);
        for (int i = 0; i < columns; i++) {
            long peak = 0;
            for (int j = i * count / columns; j < (i + 1) * count / columns; j++) {
                peak = Math.max(peak, intervals[j]);
            }
            // 6.25 ms per level, with intervals of 50 ms or more at full height.
            graph.append(BARS.charAt((int) Math.min(7, Math.max(0, (peak - 1) / 6250))));
        }
        return graph.toString();
    }

    /** Sorts the used prefix. Call graph first to preserve the time order. */
    static double lowFps(long[] intervals, int count) {
        if (count < 100) return Double.NaN;
        Arrays.sort(intervals, 0, count);
        int slowest = (count + 99) / 100;
        double totalUs = 0;
        for (int i = count - slowest; i < count; i++) totalUs += intervals[i];
        return 1_000_000.0 * slowest / totalUs;
    }
}
