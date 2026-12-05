package com.gravityport.app;

import java.util.Arrays;

public final class FramePacingTest {
    public static void main(String[] args) {
        long[] intervals = new long[FramePacing.SAMPLE_CAPACITY];
        Arrays.fill(intervals, 0, 200, 16_000);
        intervals[0] = 100_000;
        intervals[199] = 50_000;
        intervals[200] = Long.MAX_VALUE; // Outside the sampled prefix.
        String graph = FramePacing.graph(intervals, 200);
        if (!graph.equals("█" + "▃".repeat(26) + "█")) throw new AssertionError(graph);
        if (!FramePacing.graph(intervals, 0).isEmpty()) throw new AssertionError("Empty window plotted");
        if (!Double.isNaN(FramePacing.lowFps(intervals, 99))) throw new AssertionError("Too few intervals");
        if (Math.abs(FramePacing.lowFps(intervals, 200) - 1_000_000.0 / 75_000) > 0.00001) {
            throw new AssertionError("1% low did not average the two slowest intervals");
        }
        Arrays.fill(intervals, 0, 100, 20_000);
        if (FramePacing.lowFps(intervals, 100) != 50.0) throw new AssertionError("Steady 50 fps");

        // A five-second 120 fps window must keep a stall at the front of the sample.
        Arrays.fill(intervals, 0, 600, 8_333);
        intervals[0] = 60_000;
        graph = FramePacing.graph(intervals, 600);
        if (!graph.equals("█" + "▂".repeat(27))) throw new AssertionError(graph);
        double expected = 6_000_000.0 / (60_000 + 5 * 8_333);
        if (Math.abs(FramePacing.lowFps(intervals, 600) - expected) > 0.00001) {
            throw new AssertionError("1% low missed the early stall at 120 fps");
        }
    }
}
