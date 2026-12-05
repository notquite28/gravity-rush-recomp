package com.gravityport.app;

import java.util.Arrays;

/** Intervals between accepted presents, in microseconds. */
final class FramePacing {
    static final int SAMPLE_CAPACITY = 1024; // Matches kPacingSamples in platform_android.cpp.
    private static final int GRAPH_COLUMNS = 28;
    private static final String BARS = "▁▂▃▄▅▆▇█";

    private FramePacing() {}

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
