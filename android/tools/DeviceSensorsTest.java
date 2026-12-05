package com.gravityport.app;

import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Comparator;

public final class DeviceSensorsTest {
    private static void put(Path dir, String file, String value) throws IOException {
        Files.createDirectories(dir);
        Files.writeString(dir.resolve(file), value + "\n");
    }

    public static void main(String[] args) throws IOException {
        Path sys = Files.createTempDirectory("gr-device-sensors-test");
        try {
            Path proc = sys.resolve("class/kgsl/kgsl/proc/42");
            put(proc, "kernel", "3145728");
            put(proc, "gpumem_mapped", "1234567");
            put(proc, "gpumem_unmapped", "2345678");
            put(proc, "ion", "6291456");
            var sensors = new DeviceSensors(sys, 42);
            if (sensors.kgslKernelBytes() != 3145728) throw new AssertionError("Expected KGSL kernel subset");
            Files.delete(proc.resolve("kernel"));
            if (sensors.kgslKernelBytes() >= 0) throw new AssertionError("Missing KGSL counter must stay unavailable");

            Path thermal = sys.resolve("class/thermal");
            Path cpu = thermal.resolve("thermal_zone0");
            put(cpu, "type", "cpu0");
            put(cpu, "mode", "disabled");
            put(cpu, "temp", "58000");
            Path gpu = thermal.resolve("thermal_zone1");
            put(gpu, "type", "gpu0");
            put(gpu, "temp", "48000");
            Path bad = thermal.resolve("thermal_zone2");
            put(bad, "type", "cpu1");
            put(bad, "temp", "900000");
            Path trip = thermal.resolve("thermal_zone3");
            put(trip, "type", "gpu-trip");
            put(trip, "temp", "98000");
            if (sensors.socCelsius() != 58) throw new AssertionError("Expected hottest valid sensor, including disabled mode");
            put(cpu, "temp", "unavailable");
            if (sensors.socCelsius() != 48) throw new AssertionError("Malformed temperatures must be ignored");
        } finally {
            Path[] entries;
            try (var walk = Files.walk(sys)) {
                entries = walk.sorted(Comparator.reverseOrder()).toArray(Path[]::new);
            }
            for (Path entry : entries) Files.delete(entry);
        }
    }
}
