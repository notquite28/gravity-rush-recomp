package com.gravityport.app;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/** Optional kernel readings. Devices can expose these to ADB but not to the app. */
final class DeviceSensors {
    private final File thermal;
    private final Path busy, clock, devfreqClock, maxClock, kernelMemory;
    private List<Path> socZones;

    DeviceSensors(Path sys, int pid) {
        thermal = sys.resolve("class/thermal").toFile();
        Path adreno = sys.resolve("class/kgsl/kgsl-3d0");
        busy = adreno.resolve("gpu_busy_percentage");
        clock = adreno.resolve("gpuclk");
        devfreqClock = adreno.resolve("devfreq/cur_freq");
        maxClock = adreno.resolve("max_gpuclk");
        kernelMemory = sys.resolve("class/kgsl/kgsl/proc").resolve(Integer.toString(pid)).resolve("kernel");
    }

    int gpuBusyPercent() {
        String raw = read(busy);
        if (raw.endsWith("%")) raw = raw.substring(0, raw.length() - 1).trim();
        long n = number(raw);
        return n >= 0 && n <= 100 ? (int) n : -1;
    }

    long gpuClockMhz() {
        long hz = number(read(clock));
        return mhz(hz > 0 ? hz : number(read(devfreqClock)));
    }

    long gpuMaxClockMhz() { return mhz(number(read(maxClock))); }

    long kgslKernelBytes() { return number(read(kernelMemory)); }

    double socCelsius() {
        if (socZones == null) socZones = discoverSocZones();
        double hottest = Double.NEGATIVE_INFINITY;
        for (Path sensor : socZones) {
            long raw = number(read(sensor));
            if (raw == Long.MIN_VALUE) continue;
            double celsius = raw >= 1000 || raw <= -1000 ? raw / 1000.0 : raw;
            if (celsius >= -40 && celsius <= 150) hottest = Math.max(hottest, celsius);
        }
        return hottest == Double.NEGATIVE_INFINITY ? Double.NaN : hottest;
    }

    private List<Path> discoverSocZones() {
        List<Path> sensors = new ArrayList<>();
        File[] zones = thermal.listFiles((dir, name) -> name.startsWith("thermal_zone"));
        if (zones == null) return sensors;
        for (File zone : zones) {
            Path path = zone.toPath();
            String type = read(path.resolve("type")).toLowerCase(Locale.ROOT);
            if ((type.startsWith("cpu") || type.startsWith("gpu")) && !type.contains("trip")) {
                sensors.add(path.resolve("temp"));
            }
        }
        return sensors;
    }

    private static long mhz(long hz) { return hz >= 1_000_000L ? hz / 1_000_000L : -1; }

    private static long number(String text) {
        try { return Long.parseLong(text); }
        catch (NumberFormatException e) { return Long.MIN_VALUE; }
    }

    private static String read(Path path) {
        try (var in = Files.newBufferedReader(path, StandardCharsets.US_ASCII)) {
            String line = in.readLine();
            return line == null ? "" : line.trim();
        } catch (IOException | SecurityException e) {
            return "";
        }
    }
}
