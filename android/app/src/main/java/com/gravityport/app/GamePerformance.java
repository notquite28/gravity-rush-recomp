package com.gravityport.app;

import android.app.ActivityManager;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.os.BatteryManager;
import android.os.Debug;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.PowerManager;
import android.os.Process;
import android.os.SystemClock;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.text.DecimalFormat;
import java.text.DecimalFormatSymbols;
import java.util.Locale;
import java.util.function.Consumer;
import java.util.function.LongSupplier;

/** Samples the game process and keeps one CSV in the performance cache directory. */
final class GamePerformance {
    private static final long SAMPLE_MS = 5_000;
    private static final long MAX_CSV_BYTES = 1024 * 1024;
    private static final String CSV_HEADER = "elapsed_ms,presented_fps,mean_frame_interval_ms,"
            + "process_cpu_percent_one_core,game_pss_mib,system_available_ram_mib,battery_temp_c,android_thermal_status\n";

    private final Context context;
    private final Handler main;
    private final LongSupplier presentCount;
    private HandlerThread thread;
    private Handler worker;
    private volatile SamplingRun active;
    private volatile int shareRequest;

    // Worker-thread state. It survives pauses and overlay toggles, unlike the sample deltas.
    private long sessionStartMs = -1;
    private File csvFile;
    private boolean csvStarted;

    GamePerformance(Context context, Handler main, LongSupplier presentCount) {
        this.context = context.getApplicationContext();
        this.main = main;
        this.presentCount = presentCount;
    }

    void start(Consumer<String> display) {
        active = new SamplingRun(display);
        worker().post(active);
    }

    void stop() {
        SamplingRun previous = active;
        active = null;
        if (previous != null) worker.removeCallbacks(previous);
    }

    void shareCsv(Consumer<File> share) {
        int request = ++shareRequest;
        worker().post(() -> {
            if (request != shareRequest) return;
            // The worker has closed any CSV write queued ahead of this request.
            File csv = csvFile();
            File ready = (sessionStartMs < 0 || csvStarted) && csv.isFile() && csv.length() > 0 ? csv : null;
            main.post(() -> {
                if (request == shareRequest) share.accept(ready);
            });
        });
    }

    void cancelShare() {
        shareRequest++;
    }

    void close() {
        stop();
        cancelShare();
        if (thread != null) thread.quitSafely();
    }

    private Handler worker() {
        if (worker == null) {
            thread = new HandlerThread("GamePerformance", Process.THREAD_PRIORITY_BACKGROUND);
            thread.start();
            worker = new Handler(thread.getLooper());
        }
        return worker;
    }

    private File csvFile() {
        if (csvFile == null) {
            csvFile = new File(context.getCacheDir(), "performance/gravity-rush-performance.csv");
        }
        return csvFile;
    }

    private void appendCsv(String row) {
        File csv = csvFile();
        long size = csv.length();
        // The row and header are ASCII. Replace atomically on first write or at the cap
        // so readers never see a truncated file or a missing header.
        boolean append = csvStarted && size > 0 && size + row.length() <= MAX_CSV_BYTES;
        File target = csv;
        if (!append) {
            File directory = csv.getParentFile();
            if (size == 0) directory.mkdirs();
            target = new File(directory, ".gravity-rush-performance.tmp");
            row = CSV_HEADER + row;
        }
        try {
            try (FileOutputStream out = new FileOutputStream(target, append)) {
                out.write(row.getBytes(StandardCharsets.UTF_8));
            }
            if (!append) {
                Files.move(target.toPath(), csv.toPath(), StandardCopyOption.ATOMIC_MOVE,
                        StandardCopyOption.REPLACE_EXISTING);
            }
            csvStarted = true;
        } catch (IOException ignored) {
            if (!append) target.delete();
        }
    }

    private final class SamplingRun implements Runnable {
        private final Consumer<String> display;
        private final Debug.MemoryInfo processMemory = new Debug.MemoryInfo();
        private final ActivityManager.MemoryInfo systemMemory = new ActivityManager.MemoryInfo();
        private final IntentFilter batteryFilter = new IntentFilter(Intent.ACTION_BATTERY_CHANGED);
        private final DecimalFormat decimal = new DecimalFormat("0.0", DecimalFormatSymbols.getInstance(Locale.ROOT));
        private long lastMs = -1;
        private long lastPresentCount = -1;
        private long lastCpuMs = -1;

        SamplingRun(Consumer<String> display) {
            this.display = display;
        }

        @Override
        public void run() {
            if (active != this) return;
            long now = SystemClock.elapsedRealtime();
            long count = presentCount.getAsLong();
            long cpuMs = Process.getElapsedCpuTime();
            long elapsed = now - lastMs;
            long frames = count - lastPresentCount;
            boolean hasFrameDelta = lastMs >= 0 && elapsed > 0 && lastPresentCount >= 0 && frames >= 0;
            String fps = hasFrameDelta ? decimal.format(frames * 1000.0 / elapsed) : "";
            String interval = hasFrameDelta && frames > 0 ? decimal.format((double) elapsed / frames) : "";
            String cpu = lastCpuMs >= 0 && cpuMs >= lastCpuMs && elapsed > 0
                    ? decimal.format((cpuMs - lastCpuMs) * 100.0 / elapsed) : "";
            lastMs = now;
            lastPresentCount = count;
            lastCpuMs = cpuMs;

            Debug.getMemoryInfo(processMemory);
            int pssKb = processMemory.getTotalPss();
            String pss = pssKb > 0 ? decimal.format(pssKb / 1024.0) : "";
            ActivityManager manager = context.getSystemService(ActivityManager.class);
            if (manager != null) manager.getMemoryInfo(systemMemory);
            String ram = systemMemory.totalMem > 0 ? decimal.format(systemMemory.availMem / (1024.0 * 1024)) : "";

            Intent battery = context.registerReceiver(null, batteryFilter);
            int temperature = battery != null && battery.getBooleanExtra(BatteryManager.EXTRA_PRESENT, false)
                    ? battery.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, Integer.MIN_VALUE) : Integer.MIN_VALUE;
            String temp = temperature != Integer.MIN_VALUE ? decimal.format(temperature / 10.0) : "";
            Thermal thermal = Thermal.read(context.getSystemService(PowerManager.class));

            if (active != this) return;
            if (sessionStartMs < 0) sessionStartMs = now;
            appendCsv((now - sessionStartMs) + "," + fps + "," + interval + "," + cpu + "," + pss + ","
                    + ram + "," + temp + "," + (thermal == null ? "" : thermal.name()) + "\n");
            String text = context.getString(R.string.performance_readout,
                    measurement(fps, 0), measurement(interval, R.string.performance_ms),
                    measurement(cpu, R.string.performance_percent), measurement(pss, R.string.performance_mib),
                    measurement(ram, R.string.performance_mib), measurement(temp, R.string.performance_celsius),
                    context.getString(thermal == null ? R.string.performance_unavailable : thermal.label));
            main.post(() -> {
                if (active != this) return;
                display.accept(text);
                worker.postDelayed(this, SAMPLE_MS);
            });
        }
    }

    private String measurement(String value, int format) {
        if (value.isEmpty()) return context.getString(R.string.performance_unavailable);
        return format == 0 ? value : context.getString(format, value);
    }

    private enum Thermal {
        NONE(R.string.performance_thermal_none), LIGHT(R.string.performance_thermal_light),
        MODERATE(R.string.performance_thermal_moderate), SEVERE(R.string.performance_thermal_severe),
        CRITICAL(R.string.performance_thermal_critical), EMERGENCY(R.string.performance_thermal_emergency),
        SHUTDOWN(R.string.performance_thermal_shutdown);

        final int label;

        Thermal(int label) {
            this.label = label;
        }

        static Thermal read(PowerManager power) {
            if (power == null) return null;
            return switch (power.getCurrentThermalStatus()) {
                case PowerManager.THERMAL_STATUS_NONE -> NONE;
                case PowerManager.THERMAL_STATUS_LIGHT -> LIGHT;
                case PowerManager.THERMAL_STATUS_MODERATE -> MODERATE;
                case PowerManager.THERMAL_STATUS_SEVERE -> SEVERE;
                case PowerManager.THERMAL_STATUS_CRITICAL -> CRITICAL;
                case PowerManager.THERMAL_STATUS_EMERGENCY -> EMERGENCY;
                case PowerManager.THERMAL_STATUS_SHUTDOWN -> SHUTDOWN;
                default -> null;
            };
        }
    }
}
