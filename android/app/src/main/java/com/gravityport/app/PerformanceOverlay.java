package com.gravityport.app;

import android.app.AlertDialog;
import android.content.Context;
import android.content.SharedPreferences;

import java.util.function.Consumer;

enum PerformanceOverlay {
    OFF(R.string.performance_overlay_off),
    MINIMAL(R.string.performance_overlay_minimal),
    MEDIUM(R.string.performance_overlay_medium),
    FULL(R.string.performance_overlay_full);

    private static final String KEY = "performance_overlay_mode";
    private static final String LEGACY_KEY = "fps_overlay";
    private static final PerformanceOverlay[] OPTIONS = values();
    private final int label;

    PerformanceOverlay(int label) {
        this.label = label;
    }

    static PerformanceOverlay read(SharedPreferences prefs) {
        String saved = prefs.getString(KEY, null);
        if (saved == null) return prefs.getBoolean(LEGACY_KEY, false) ? FULL : OFF;
        for (PerformanceOverlay mode : OPTIONS) {
            if (mode.name().equals(saved)) return mode;
        }
        return OFF;
    }

    String label(Context context) {
        return context.getString(label);
    }

    static AlertDialog choose(Context context, SharedPreferences prefs, Consumer<PerformanceOverlay> onSelected) {
        String[] labels = new String[OPTIONS.length];
        for (PerformanceOverlay mode : OPTIONS) labels[mode.ordinal()] = mode.label(context);
        return new AlertDialog.Builder(context)
                .setTitle(R.string.performance_overlay)
                .setSingleChoiceItems(labels, read(prefs).ordinal(), (dialog, which) -> {
                    PerformanceOverlay mode = OPTIONS[which];
                    prefs.edit().putString(KEY, mode.name()).remove(LEGACY_KEY).apply();
                    onSelected.accept(mode);
                    dialog.dismiss();
                })
                .setNegativeButton(R.string.menu_cancel, null)
                .show();
    }
}
