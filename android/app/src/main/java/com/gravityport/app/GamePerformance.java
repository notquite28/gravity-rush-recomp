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
import java.util.function.Supplier;

/** Samples the game process and keeps one CSV in the performance cache directory. */
final class GamePerformance {
    private static final long SAMPLE_MS = 5_000;
    private static final long MAX_CSV_BYTES = 1024 * 1024;
    private static final String CSV_HEADER = "elapsed_ms,presented_fps,mean_frame_interval_ms,"
            + "process_cpu_percent_one_core,game_pss_mib,system_available_ram_mib,battery_temp_c,android_thermal_status,"
            + "system_used_ram_mib,system_total_ram_mib,soc_temp_c,gpu_busy_percent,gpu_clock_mhz,"
            + "gpu_max_clock_mhz,game_kgsl_kernel_mib,gpu_queue_elapsed_ms_per_frame,"
            + "gpu_timestamp_coverage_ms_per_frame,one_percent_low_fps,vulkan_driver\n";
    private static final double MIB = 1024.0 * 1024;
    private static final double GIB = MIB * 1024;

    private final Context context;
    private final Handler main;
    private final LongSupplier presentCount;
    private final GraphicsSampler graphicsSampler;
    private final Supplier<String> graphicsDriver;

    interface GraphicsSampler {
        int read(long generation, long[] gpu, long[] intervals);
    }
    private HandlerThread thread;
    private Handler worker;
    private volatile SamplingRun active;
    private volatile int shareRequest;

    // Worker-thread state. It survives pauses and overlay toggles, unlike the sample deltas.
    private long sessionStartMs = -1;
    private File csvFile;
    private boolean csvStarted;

    GamePerformance(Context context, Handler main, LongSupplier presentCount,
                    GraphicsSampler graphicsSampler, Supplier<String> graphicsDriver) {
        this.context = context.getApplicationContext();
        this.main = main;
        this.presentCount = presentCount;
        this.graphicsSampler = graphicsSampler;
        this.graphicsDriver = graphicsDriver;
    }

    void start(Consumer<String> display, long gpuTimingGeneration, PerformanceOverlay mode) {
        active = new SamplingRun(display, gpuTimingGeneration, mode);
        worker().post(active);
    }

    void setMode(PerformanceOverlay mode) {
        SamplingRun run = active;
        if (run != null) run.setMode(mode);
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
        byte[] bytes = row.getBytes(StandardCharsets.UTF_8);
        // Replace atomically on first write or at the cap, including the header.
        boolean append = csvStarted && size > 0 && size + bytes.length <= MAX_CSV_BYTES;
        File target = csv;
        if (!append) {
            File directory = csv.getParentFile();
            if (size == 0) directory.mkdirs();
            target = new File(directory, ".gravity-rush-performance.tmp");
        }
        try {
            try (FileOutputStream out = new FileOutputStream(target, append)) {
                if (!append) out.write(CSV_HEADER.getBytes(StandardCharsets.UTF_8));
                out.write(bytes);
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

    private record Readout(boolean first, String fps, String interval, String cpu, String pss,
                           String ram, String temp, String soc, Thermal thermal, String busy,
                           String clock, String maxClock, String kgslMemory, String queue,
                           String coverage, String low, String graph, String driver, int missingGpu) {}

    private final class SamplingRun implements Runnable {
        private final Consumer<String> display;
        private final long gpuTimingGeneration;
        private final Debug.MemoryInfo processMemory = new Debug.MemoryInfo();
        private final ActivityManager.MemoryInfo systemMemory = new ActivityManager.MemoryInfo();
        private final IntentFilter batteryFilter = new IntentFilter(Intent.ACTION_BATTERY_CHANGED);
        private final DeviceSensors sensors = new DeviceSensors(new File("/sys").toPath(), Process.myPid());
        private final DecimalFormat decimal = new DecimalFormat("0.0", DecimalFormatSymbols.getInstance(Locale.ROOT));
        private final long[] gpu = new long[3]; // status, queue span ns, timestamp coverage ns
        private final long[] intervals = new long[FramePacing.SAMPLE_CAPACITY];
        private boolean graphicsAvailable;
        private String driver;
        private long lastMs = -1;
        private long lastPresentCount = -1;
        private long lastCpuMs = -1;
        // Read and written only on the main thread.
        private PerformanceOverlay mode;
        private Readout latest;

        SamplingRun(Consumer<String> display, long gpuTimingGeneration, PerformanceOverlay mode) {
            this.display = display;
            this.gpuTimingGeneration = gpuTimingGeneration;
            this.mode = mode;
            graphicsAvailable = gpuTimingGeneration != 0;
        }

        void setMode(PerformanceOverlay next) {
            if (mode == next) return;
            mode = next;
            if (latest != null) display.accept(format(latest, mode));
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
            boolean first = lastMs < 0;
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
            long total = systemMemory.totalMem;
            long available = systemMemory.availMem;
            boolean hasRam = total > 0 && available >= 0 && available <= total;
            long used = total - available;
            String ram = hasRam ? context.getString(R.string.performance_gib_pair,
                    decimal.format(used / GIB), decimal.format(total / GIB)) : "";

            Intent battery = context.registerReceiver(null, batteryFilter);
            int temperature = battery != null && battery.getBooleanExtra(BatteryManager.EXTRA_PRESENT, false)
                    ? battery.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, Integer.MIN_VALUE) : Integer.MIN_VALUE;
            String temp = temperature != Integer.MIN_VALUE ? decimal.format(temperature / 10.0) : "";
            Thermal thermal = Thermal.read(context.getSystemService(PowerManager.class));
            double socCelsius = sensors.socCelsius();
            String soc = Double.isNaN(socCelsius) ? "" : decimal.format(socCelsius);
            String busy = counter(sensors.gpuBusyPercent());
            String clock = counter(sensors.gpuClockMhz());
            String maxClock = counter(sensors.gpuMaxClockMhz());
            long kgslBytes = sensors.kgslKernelBytes();
            String kgslMemory = kgslBytes < 0 ? "" : decimal.format(kgslBytes / MIB);

            if (active != this) return;
            int intervalCount = 0;
            if (graphicsAvailable) {
                try {
                    intervalCount = graphicsSampler.read(gpuTimingGeneration, gpu, intervals);
                    if (driver == null) driver = graphicsDriver.get();
                } catch (UnsatisfiedLinkError e) {
                    graphicsAvailable = false; // Old private prebuilts can still report FPS and sensors.
                }
            }
            if (active != this) return;
            String queue = graphicsAvailable && gpu[1] >= 0 ? decimal.format(gpu[1] / 1_000_000.0) : "";
            String coverage = graphicsAvailable && gpu[2] >= 0 ? decimal.format(gpu[2] / 1_000_000.0) : "";
            String graph = FramePacing.graph(intervals, intervalCount);
            double lowFps = FramePacing.lowFps(intervals, intervalCount);
            String low = Double.isNaN(lowFps) ? "" : decimal.format(lowFps);
            int missingGpu = !graphicsAvailable || gpu[0] == 1 ? R.string.performance_unsupported
                    : first || gpu[0] == 0 ? R.string.performance_waiting : R.string.performance_no_sample;
            if (sessionStartMs < 0) sessionStartMs = now;
            appendCsv((now - sessionStartMs) + "," + fps + "," + interval + "," + cpu + "," + pss + ","
                    + (hasRam ? decimal.format(available / MIB) : "") + "," + temp + ","
                    + (thermal == null ? "" : thermal.name()) + ","
                    + (hasRam ? decimal.format(used / MIB) + "," + decimal.format(total / MIB) : ",") + ","
                    + soc + "," + busy + "," + clock + "," + maxClock + "," + kgslMemory + "," + queue
                    + "," + coverage + "," + low + "," + (driver == null ? "" : "\"" + driver.replace("\"", "\"\"") + "\"") + "\n");
            Readout sample = new Readout(first, fps, interval, cpu, pss, ram, temp, soc, thermal,
                    busy, clock, maxClock, kgslMemory, queue, coverage, low, graph, driver, missingGpu);
            main.post(() -> {
                if (active != this) return;
                latest = sample;
                display.accept(format(sample, mode));
                worker.postDelayed(this, first ? 1_000 : SAMPLE_MS);
            });
        }
    }

    private String format(Readout sample, PerformanceOverlay mode) {
        String fps = sample.first ? context.getString(R.string.performance_waiting) : measurement(sample.fps, 0);
        if (mode == PerformanceOverlay.MINIMAL) {
            return context.getString(R.string.performance_readout_minimal, fps);
        }
        String low = measurement(sample.low, 0);
        String graph = measurement(sample.graph, 0);
        String thermal = context.getString(sample.thermal == null ? R.string.performance_unavailable : sample.thermal.label);
        if (mode == PerformanceOverlay.MEDIUM) {
            return context.getString(R.string.performance_readout_medium, fps, low, graph, thermal);
        }
        String missingGpu = context.getString(sample.missingGpu);
        return context.getString(R.string.performance_readout,
                fps, measurement(sample.interval, R.string.performance_ms),
                measurement(sample.cpu, R.string.performance_percent), measurement(sample.pss, R.string.performance_mib),
                measurement(sample.ram, 0), measurement(sample.temp, R.string.performance_celsius),
                measurement(sample.soc, R.string.performance_celsius), thermal,
                measurement(sample.busy, R.string.performance_percent),
                sample.clock.isEmpty() || sample.maxClock.isEmpty() ? measurement(sample.clock, R.string.performance_mhz)
                        : context.getString(R.string.performance_mhz_pair, sample.clock, sample.maxClock),
                measurement(sample.kgslMemory, R.string.performance_mib),
                sample.queue.isEmpty() ? missingGpu : measurement(sample.queue, R.string.performance_ms),
                sample.coverage.isEmpty() ? missingGpu : measurement(sample.coverage, R.string.performance_ms),
                low, graph, sample.driver == null ? context.getString(R.string.performance_unavailable) : sample.driver);
    }

    private String measurement(String value, int format) {
        if (value.isEmpty()) return context.getString(R.string.performance_unavailable);
        return format == 0 ? value : context.getString(format, value);
    }

    private static String counter(long value) {
        return value < 0 ? "" : Long.toString(value);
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
