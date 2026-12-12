package com.gravityport.app;

import android.app.AlertDialog;
import android.content.Context;
import android.content.SharedPreferences;

import java.util.function.Consumer;

enum PerformanceCapture {
    DEFAULT("default", R.string.mali_capture_default, true, true),
    OFF("off", R.string.mali_capture_off, false, false),
    PACING("pacing", R.string.mali_capture_pacing, false, false),
    SENSORS("sensors", R.string.mali_capture_sensors, true, false),
    TIMESTAMPS("timestamps", R.string.mali_capture_timestamps, false, true),
    ALL("all", R.string.mali_capture_all, true, true);

    private static final String KEY = "mali_performance_capture";
    private static final PerformanceCapture[] OPTIONS = values();
    final String id;
    private final int label;
    final boolean sensors;
    final boolean gpuTimestamps;

    PerformanceCapture(String id, int label, boolean sensors, boolean gpuTimestamps) {
        this.id = id;
        this.label = label;
        this.sensors = sensors;
        this.gpuTimestamps = gpuTimestamps;
    }

    static PerformanceCapture read(SharedPreferences prefs) {
        return fromId(prefs.getString(KEY, null));
    }

    static PerformanceCapture fromId(String saved) {
        for (PerformanceCapture capture : OPTIONS) {
            if (capture.id.equals(saved)) return capture;
        }
        return DEFAULT;
    }

    boolean enabledFor(PerformanceOverlay overlay) {
        return switch (this) {
            case DEFAULT -> overlay == PerformanceOverlay.MEDIUM || overlay == PerformanceOverlay.FULL;
            case OFF -> false;
            default -> true;
        };
    }

    String label(Context context) {
        return context.getString(label);
    }

    static AlertDialog choose(Context context, SharedPreferences prefs, Consumer<PerformanceCapture> onSelected) {
        String[] labels = new String[OPTIONS.length];
        for (PerformanceCapture capture : OPTIONS) labels[capture.ordinal()] = capture.label(context);
        return new AlertDialog.Builder(context)
                .setTitle(R.string.mali_capture_title)
                .setSingleChoiceItems(labels, read(prefs).ordinal(), (dialog, which) -> {
                    PerformanceCapture capture = OPTIONS[which];
                    prefs.edit().putString(KEY, capture.id).apply();
                    onSelected.accept(capture);
                    dialog.dismiss();
                })
                .setNegativeButton(R.string.menu_cancel, null)
                .show();
    }
}
