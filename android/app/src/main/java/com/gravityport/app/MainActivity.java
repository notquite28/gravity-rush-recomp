package com.gravityport.app;

import android.app.NativeActivity;
import android.content.ActivityNotFoundException;
import android.content.ClipData;
import android.content.Context;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.drawable.ColorDrawable;
import android.graphics.drawable.GradientDrawable;
import android.hardware.display.DisplayManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.Process;
import android.util.TypedValue;
import android.view.Display;
import android.view.Gravity;
import android.view.Surface;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.PopupWindow;
import android.widget.TextView;
import android.widget.Toast;
import android.app.AlertDialog;

import androidx.core.content.FileProvider;

import java.io.File;

/** Base game activity. The concrete subclasses (Game30Activity / Game60Activity) load the matching native library
 *  (they differ only in the generated game code: stock 30 fps or the 60 fps patch set); the JNI methods below are
 *  bound to this class. Runs in the ":game" process. */
public class MainActivity extends NativeActivity {

    private static final String LOG_FILE_NAME = "gravityport.log";
    static final String EXTRA_GPU_DRIVER_ID = "gpu_driver_id";
    static final String EXTRA_PREPARED_FPS = "prepared_fps";

    private String[] preparedGameSpec() {
        if (!BuildConfig.GR_BOOTSTRAP) return null;
        int fps = getIntent().getIntExtra(EXTRA_PREPARED_FPS, 0);
        return fps == 30 || fps == 60 ? GameBuild.find(this, fps) : null;
    }

    // Called by the native game thread, not by the launcher.
    private String[] gpuDriverLoadSpec() {
        String id = getIntent().getStringExtra(EXTRA_GPU_DRIVER_ID);
        if (id == null || id.isEmpty()) {
            return null;
        }
        GpuDrivers.Driver driver = GpuDrivers.supportsCustomDrivers(this) ? GpuDrivers.find(this, id) : null;
        if (driver == null) {
            return new String[] {id};
        }
        String directory = GpuDrivers.directory(this, driver.id).getAbsolutePath() + File.separator;
        return new String[] {driver.id, getApplicationInfo().nativeLibraryDir, directory, driver.libraryName};
    }

    private PopupWindow shareOverlayPopup;
    private PopupWindow performancePopup;
    private final Handler performanceHandler = new Handler(Looper.getMainLooper());
    private final Runnable showPerformancePopup = this::updatePerformanceOverlay;
    private GamePerformance performance;
    private boolean resumed;
    private AlertDialog menuDialog;
    private DisplayManager displayManager;
    private DisplayManager.DisplayListener displayListener;

    /** Called from native code (any thread): short on-screen message, e.g. missing game data. */
    public void showToast(final String msg) {
        runOnUiThread(() -> Toast.makeText(this, msg, Toast.LENGTH_LONG).show());
    }

    private native void nativeFlushLog();
    private native String nativeGetLogPath();
    private native void nativeSetDisplayRotation(int rotation);
    private native void nativeRecenterMotion();
    private native boolean nativeShouldShowRecenterButton();
    private native long nativeGetPresentCount();
    private native long nativeBeginGpuTiming();
    private native void nativeEndGpuTiming(long generation);
    private native long nativeTakeGpuFrameNsForGeneration(long generation);
    private long gpuTimingGeneration;
    private native void nativeTouchButton(int id, boolean down);
    private native void nativeTouchStick(int which, float x, float y, boolean active);

    // ---- on-screen touch controls + overlay button visibility (settings: LauncherActivity.P_TOUCH / P_HIDE_OVERLAY) ----
    private TouchControls touchControls;
    private android.hardware.input.InputManager.InputDeviceListener padListener;

    /** "auto" (on when no gamepad is connected), "on" or "off". gr_env.txt GR_TOUCH_CONTROLS wins over the saved setting. */
    private String touchMode() {
        String m = envString("GR_TOUCH_CONTROLS", null);
        if (m == null) m = getSharedPreferences(LauncherActivity.PREFS, MODE_PRIVATE).getString(LauncherActivity.P_TOUCH, "auto");
        m = m.trim().toLowerCase(java.util.Locale.ROOT);
        if (m.equals("1") || m.equals("on")) return "on";
        if (m.equals("0") || m.equals("off")) return "off";
        return "auto";
    }

    private boolean hideOverlayButtons() {
        return getSharedPreferences(LauncherActivity.PREFS, MODE_PRIVATE).getBoolean(LauncherActivity.P_HIDE_OVERLAY, false)
                || envFlag("GR_HIDE_OVERLAY", false);
    }

    /** value of KEY=... in gr_settings.txt / gr_env.txt (gr_env.txt wins), else def */
    private String envString(String key, String def) {
        String v = def;
        File dir = getExternalFilesDir(null);
        if (dir == null) return v;
        for (String fn : new String[] {"gr_settings.txt", "gr_env.txt"}) {
            try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader(new File(dir, fn)))) {
                String ln;
                while ((ln = r.readLine()) != null) {
                    ln = ln.trim();
                    if (ln.startsWith(key + "=")) v = ln.substring(key.length() + 1).trim();
                }
            } catch (java.io.IOException ignored) {
            }
        }
        return v;
    }

    private void updateTouchControls() {
        if (isFinishing() || isDestroyed()) return;
        String mode = touchMode();
        boolean want = mode.equals("on") || (mode.equals("auto") && !TouchControls.gamepadConnected());
        if (touchControls == null) {
            touchControls = new TouchControls(this, new TouchControls.Sink() {
                @Override public void button(int id, boolean down) {
                    try { nativeTouchButton(id, down); } catch (UnsatisfiedLinkError ignored) { }
                }
                @Override public void stick(int which, float x, float y, boolean active) {
                    try { nativeTouchStick(which, x, y, active); } catch (UnsatisfiedLinkError ignored) { }
                }
            });
        }
        if (want) {
            if (!touchControls.isShown()) touchControls.show();
        } else {
            touchControls.hide();
        }
        if (padListener == null) {
            padListener = TouchControls.listen(this, () -> getWindow().getDecorView().post(this::updateTouchControls));
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        if (!BuildConfig.GR_BOOTSTRAP) extractShaders();
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        applyPerformanceHints();
        applyImmersiveMode();
        registerDisplayRotationListener();
        pushDisplayRotation();
        scheduleOverlayControls();
    }

    /** Copies assets/shaders/* to <files>/shaders when the APK changed (stamp = package lastUpdateTime), so shader updates ship in the APK only. */
    private void extractShaders() {
        try {
            File dir = getExternalFilesDir(null);
            if (dir == null) return;
            File out = new File(dir, "shaders");
            out.mkdirs();
            String stamp = String.valueOf(getPackageManager().getPackageInfo(getPackageName(), 0).lastUpdateTime);
            File sf = new File(out, ".apkstamp");
            try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader(sf))) {
                if (stamp.equals(r.readLine())) return;
            } catch (java.io.IOException ignored) {
            }
            String[] names = getAssets().list("shaders");
            if (names == null || names.length == 0) return;
            byte[] buf = new byte[65536];
            for (String n : names) {
                try (java.io.InputStream in = getAssets().open("shaders/" + n);
                     java.io.OutputStream os = new java.io.FileOutputStream(new File(out, n))) {
                    int k;
                    while ((k = in.read(buf)) > 0) os.write(buf, 0, k);
                }
            }
            try (java.io.InputStream in = getAssets().open("meta/functions.json");
                 java.io.OutputStream os = new java.io.FileOutputStream(new File(metaDir(dir), "functions.json"))) {
                int k;
                while ((k = in.read(buf)) > 0) os.write(buf, 0, k);
            } catch (java.io.IOException ignored) {   // symbol names are optional (crash reports only)
            }
            try (java.io.FileWriter w = new java.io.FileWriter(sf)) {
                w.write(stamp);
            }
        } catch (Exception e) {
            android.util.Log.e("GravityPort", "shader extract failed: " + e);
        }
    }

    private static File metaDir(File dir) {
        File m = new File(dir, "meta");
        m.mkdirs();
        return m;
    }

    /** true if KEY=1 in gr_settings.txt / gr_env.txt (gr_env.txt wins), else def */
    private boolean envFlag(String key, boolean def) {
        boolean v = def;
        File dir = getExternalFilesDir(null);
        if (dir == null) {
            return v;
        }
        for (String fn : new String[] {"gr_settings.txt", "gr_env.txt"}) {
            try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader(new File(dir, fn)))) {
                String ln;
                while ((ln = r.readLine()) != null) {
                    ln = ln.trim();
                    if (ln.startsWith(key + "=")) {
                        v = !ln.substring(key.length() + 1).trim().equals("0");
                    }
                }
            } catch (java.io.IOException ignored) {
            }
        }
        return v;
    }

    /** Sustained performance mode (optional: GR_SUSTAINED=1) and Game Mode state (API 33+). */
    private void applyPerformanceHints() {
        try {
            if (envFlag("GR_SUSTAINED", false)) {
                getWindow().setSustainedPerformanceMode(true);
            }
        } catch (Throwable ignored) {
        }
        setGameState(true);
    }

    private void setGameState(boolean playing) {
        if (Build.VERSION.SDK_INT < 33) {
            return;
        }
        try {
            android.app.GameManager gm = getSystemService(android.app.GameManager.class);
            if (gm != null) {
                gm.setGameState(new android.app.GameState(false,
                        playing ? android.app.GameState.MODE_GAMEPLAY_UNINTERRUPTIBLE : android.app.GameState.MODE_NONE));
            }
        } catch (Throwable ignored) {
        }
    }

    @Override
    protected void onResume() {
        super.onResume();
        resumed = true;
        setGameState(true);
        applyImmersiveMode();
        pushDisplayRotation();
        scheduleOverlayControls();
        updatePerformanceOverlay();
    }

    @Override
    protected void onPause() {
        resumed = false;
        hidePerformanceOverlay();
        if (performance != null) performance.cancelShare();
        if (touchControls != null) touchControls.hide();
        setGameState(false);
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        if (touchControls != null) touchControls.hide();
        hidePerformanceOverlay();
        if (performance != null) performance.close();
        unregisterDisplayRotationListener();
        if (shareOverlayPopup != null) {
            try {
                shareOverlayPopup.dismiss();
            } catch (IllegalArgumentException ignored) {
            }
            shareOverlayPopup = null;
        }
        super.onDestroy();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            applyImmersiveMode();
            pushDisplayRotation();
        }
    }

    private void registerDisplayRotationListener() {
        displayManager = (DisplayManager) getSystemService(Context.DISPLAY_SERVICE);
        if (displayManager == null) {
            return;
        }
        displayListener = new DisplayManager.DisplayListener() {
            @Override
            public void onDisplayAdded(int displayId) {
            }

            @Override
            public void onDisplayRemoved(int displayId) {
            }

            @Override
            public void onDisplayChanged(int displayId) {
                Display d = getCurrentDisplay();
                if (d == null || d.getDisplayId() == displayId) {
                    pushDisplayRotation();
                }
            }
        };
        displayManager.registerDisplayListener(displayListener, new Handler(Looper.getMainLooper()));
    }

    private void unregisterDisplayRotationListener() {
        if (displayManager != null && displayListener != null) {
            try {
                displayManager.unregisterDisplayListener(displayListener);
            } catch (Exception ignored) {
            }
            displayListener = null;
        }
    }

    @SuppressWarnings("deprecation")
    private Display getCurrentDisplay() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            try {
                Display d = getDisplay();
                if (d != null) {
                    return d;
                }
            } catch (UnsupportedOperationException ignored) {
            }
        }
        WindowManager wm = getWindowManager();
        return wm != null ? wm.getDefaultDisplay() : null;
    }

    private void pushDisplayRotation() {
        Display d = getCurrentDisplay();
        int rot = (d != null) ? d.getRotation() : Surface.ROTATION_90;
        try {
            nativeSetDisplayRotation(rot);
        } catch (UnsatisfiedLinkError ignored) {
        }
    }

    @SuppressWarnings("deprecation")
    private void applyImmersiveMode() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            WindowInsetsController controller = getWindow().getInsetsController();
            if (controller != null) {
                controller.hide(WindowInsets.Type.statusBars() | WindowInsets.Type.navigationBars());
                controller.setSystemBarsBehavior(
                        WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            }
        } else {
            View decorView = getWindow().getDecorView();
            decorView.setSystemUiVisibility(
                    View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                            | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                            | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                            | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                            | View.SYSTEM_UI_FLAG_FULLSCREEN);
        }
    }

    private void scheduleOverlayControls() {
        final View decorView = getWindow().getDecorView();
        decorView.post(this::showOverlayControls);
        decorView.post(this::updateTouchControls);
    }

    private Button makeOverlayButton(int textResId) {
        Button btn = new Button(this);
        btn.setText(textResId);
        btn.setTextColor(Color.WHITE);
        btn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f);
        btn.setAllCaps(false);
        btn.setFocusable(false);
        btn.setFocusableInTouchMode(false);

        GradientDrawable bg = new GradientDrawable();
        bg.setColor(0xCC182436);
        bg.setCornerRadius(dpToPx(8));
        bg.setStroke(dpToPx(1), 0xE656B6F7);
        btn.setBackground(bg);

        int padH = dpToPx(12);
        int padV = dpToPx(6);
        btn.setPadding(padH, padV, padH, padV);
        btn.setMinimumHeight(0);
        btn.setMinimumWidth(0);
        return btn;
    }

    private void showOverlayControls() {
        if (isFinishing() || isDestroyed()) {
            return;
        }
        View decorView = getWindow().getDecorView();
        if (decorView.getWindowToken() == null) {
            decorView.post(this::showOverlayControls);
            return;
        }
        if (shareOverlayPopup != null && shareOverlayPopup.isShowing()) {
            return;
        }
        if (hideOverlayButtons()) {
            return;   // Share Log / Recenter stay available in the Back-hold menu
        }

        // NativeActivity calls getWindow().takeSurface(this), so Views inside DecorView
        // are not drawn; a non-focusable PopupWindow renders reliably on top.
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);

        boolean showRecenter = true;
        try {
            showRecenter = nativeShouldShowRecenterButton();
        } catch (UnsatisfiedLinkError ignored) {
        }

        if (showRecenter) {
            Button recenterButton = makeOverlayButton(R.string.recenter_gyro);
            recenterButton.setOnClickListener(v -> recenterGyro());
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT);
            lp.setMarginEnd(dpToPx(8));
            row.addView(recenterButton, lp);
        }

        Button shareButton = makeOverlayButton(R.string.share_log);
        shareButton.setOnClickListener(v -> shareLogFile());
        shareButton.setOnLongClickListener(v -> {
            recenterGyro();
            return true;
        });
        row.addView(shareButton);

        PopupWindow popup = new PopupWindow(
                row,
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
                false);
        popup.setTouchable(true);
        popup.setOutsideTouchable(false);
        popup.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
        popup.setElevation(dpToPx(4));

        int margin = dpToPx(16);
        popup.showAtLocation(decorView, Gravity.TOP | Gravity.END, margin, margin);
        shareOverlayPopup = popup;
    }

    private void recenterGyro() {
        try {
            nativeRecenterMotion();
        } catch (UnsatisfiedLinkError ignored) {
        }
        Toast.makeText(this, "Gyro recentered", Toast.LENGTH_SHORT).show();
    }

    private void shareLogFile() {
        try {
            nativeFlushLog();
        } catch (UnsatisfiedLinkError ignored) {
        }

        File logFile = null;
        try {
            String nativePath = nativeGetLogPath();
            if (nativePath != null && !nativePath.isEmpty()) {
                logFile = new File(nativePath);
            }
        } catch (UnsatisfiedLinkError ignored) {
        }

        if (logFile == null) {
            File extDir = getExternalFilesDir(null);
            if (extDir != null) {
                logFile = new File(extDir, LOG_FILE_NAME);
            }
        }

        if (logFile == null || !logFile.exists() || logFile.length() == 0) {
            Toast.makeText(this, "Log file not available yet", Toast.LENGTH_SHORT).show();
            return;
        }

        try {
            Uri uri = FileProvider.getUriForFile(
                    this, getPackageName() + ".fileprovider", logFile);
            Intent sendIntent = new Intent(Intent.ACTION_SEND);
            sendIntent.setType("text/plain");
            sendIntent.putExtra(Intent.EXTRA_STREAM, uri);
            sendIntent.putExtra(Intent.EXTRA_SUBJECT, "Gravity Rush Log");
            sendIntent.putExtra(Intent.EXTRA_TEXT, "Gravity Rush diagnostic log");
            sendIntent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
            startActivity(Intent.createChooser(sendIntent, getString(R.string.share_log)));
        } catch (IllegalArgumentException | ActivityNotFoundException e) {
            Toast.makeText(this, "Unable to share log: " + e.getMessage(), Toast.LENGTH_LONG).show();
        }
    }

    private boolean performanceOverlayWanted() {
        return getSharedPreferences(LauncherActivity.PREFS, MODE_PRIVATE).getBoolean(LauncherActivity.P_FPS, false);
    }

    private void setPerformanceOverlayWanted(boolean on) {
        getSharedPreferences(LauncherActivity.PREFS, MODE_PRIVATE).edit().putBoolean(LauncherActivity.P_FPS, on).apply();
        updatePerformanceOverlay();
    }

    private GamePerformance gamePerformance() {
        if (performance == null) {
            performance = new GamePerformance(this, performanceHandler, this::safePresentCount,
                    this::nativeTakeGpuFrameNsForGeneration);
        }
        return performance;
    }

    private void updatePerformanceOverlay() {
        if (!resumed || isFinishing() || isDestroyed() || !performanceOverlayWanted()) {
            hidePerformanceOverlay();
            return;
        }
        if (performancePopup != null) return;
        View decorView = getWindow().getDecorView();
        if (decorView.getWindowToken() == null) {
            performanceHandler.postDelayed(showPerformancePopup, 200);
            return;
        }
        TextView readout = new TextView(this);
        readout.setTextColor(Color.WHITE);
        readout.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f);
        readout.setTypeface(android.graphics.Typeface.MONOSPACE);
        readout.setBackgroundColor(0x99000000);
        readout.setPadding(dpToPx(8), dpToPx(2), dpToPx(8), dpToPx(2));
        readout.setText(R.string.performance_waiting);
        performancePopup = new PopupWindow(readout, ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT, false);
        performancePopup.setTouchable(false);
        performancePopup.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
        performancePopup.showAtLocation(decorView, Gravity.TOP | Gravity.START, dpToPx(16), dpToPx(16));
        gpuTimingGeneration = beginGpuTiming();
        gamePerformance().start(readout::setText, gpuTimingGeneration);
    }

    private void hidePerformanceOverlay() {
        performanceHandler.removeCallbacks(showPerformancePopup);
        if (performance != null) performance.stop();
        if (performancePopup != null) {
            if (gpuTimingGeneration != 0) {
                nativeEndGpuTiming(gpuTimingGeneration);
                gpuTimingGeneration = 0;
            }
            try { performancePopup.dismiss(); } catch (IllegalArgumentException ignored) { }
            performancePopup = null;
        }
    }

    private long safePresentCount() {
        try {
            return nativeGetPresentCount();
        } catch (UnsatisfiedLinkError e) {
            return -1;
        }
    }

    private long beginGpuTiming() {
        try {
            return nativeBeginGpuTiming();
        } catch (UnsatisfiedLinkError ignored) {
            return 0;  // Private standard prebuilts may lack generation-aware GPU timing.
        }
    }

    private void sharePerformanceCsv() {
        if (!resumed) return;
        gamePerformance().shareCsv(csv -> {
            if (isFinishing() || isDestroyed()) return;
            if (csv == null) {
                Toast.makeText(this, R.string.performance_csv_unavailable, Toast.LENGTH_SHORT).show();
                return;
            }
            try {
                Uri uri = FileProvider.getUriForFile(this, getPackageName() + ".fileprovider", csv);
                Intent send = new Intent(Intent.ACTION_SEND);
                send.setType("text/csv");
                send.putExtra(Intent.EXTRA_STREAM, uri);
                send.setClipData(ClipData.newRawUri(getString(R.string.share_performance_csv), uri));
                send.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                startActivity(Intent.createChooser(send, getString(R.string.share_performance_csv)));
            } catch (IllegalArgumentException | ActivityNotFoundException e) {
                Toast.makeText(this, R.string.performance_csv_share_failed, Toast.LENGTH_LONG).show();
            }
        });
    }

    // ---------------------------------------------------------------- game menu (back long-press) and exit
    /** Called from native code (any thread) when Back is held. */
    public void showGameMenu() {
        runOnUiThread(this::showGameMenuUi);
    }

    private void showGameMenuUi() {
        if (isFinishing() || isDestroyed() || (menuDialog != null && menuDialog.isShowing())) {
            return;
        }
        final boolean showPerformance = performanceOverlayWanted();
        String[] items = {
                getString(R.string.menu_resume),
                getString(showPerformance ? R.string.menu_performance_off : R.string.menu_performance_on),
                getString(R.string.recenter_gyro),
                getString(R.string.share_log),
                getString(R.string.share_performance_csv),
                "Touch controls: " + touchMode() + "  (tap to change)",
                hideOverlayButtons() ? "Show overlay buttons (Share Log / Recenter)" : "Hide overlay buttons (Share Log / Recenter)",
                getString(R.string.menu_settings),
                getString(R.string.menu_quit)
        };
        menuDialog = new AlertDialog.Builder(this)
                .setTitle(R.string.app_name)
                .setItems(items, (d, which) -> {
                    switch (which) {
                        case 1: setPerformanceOverlayWanted(!showPerformance); break;
                        case 2: recenterGyro(); break;
                        case 3: shareLogFile(); break;
                        case 4: sharePerformanceCsv(); break;
                        case 5: cycleTouchMode(); break;
                        case 6: toggleHideOverlay(); break;
                        case 7: openSettings(); break;
                        case 8: confirmQuit(); break;
                        default: break;
                    }
                })
                .setOnDismissListener(d -> applyImmersiveMode())
                .create();
        menuDialog.show();
    }

    private void cycleTouchMode() {
        String m = touchMode();
        String next = m.equals("auto") ? "on" : (m.equals("on") ? "off" : "auto");
        getSharedPreferences(LauncherActivity.PREFS, MODE_PRIVATE).edit().putString(LauncherActivity.P_TOUCH, next).apply();
        updateTouchControls();
        Toast.makeText(this, "Touch controls: " + next, Toast.LENGTH_SHORT).show();
    }

    private void toggleHideOverlay() {
        boolean hide = !hideOverlayButtons();
        getSharedPreferences(LauncherActivity.PREFS, MODE_PRIVATE).edit().putBoolean(LauncherActivity.P_HIDE_OVERLAY, hide).apply();
        if (hide) {
            if (shareOverlayPopup != null) {
                try { shareOverlayPopup.dismiss(); } catch (IllegalArgumentException ignored) { }
                shareOverlayPopup = null;
            }
        } else {
            showOverlayControls();
        }
    }

    private void confirmQuit() {
        new AlertDialog.Builder(this)
                .setTitle(R.string.menu_quit)
                .setMessage(R.string.menu_quit_confirm)
                .setPositiveButton(R.string.menu_quit, (d, w) -> quitGame(false))
                .setNegativeButton(R.string.menu_cancel, null)
                .setOnDismissListener(d -> applyImmersiveMode())
                .show();
    }

    private void openSettings() {
        new AlertDialog.Builder(this)
                .setTitle(R.string.menu_settings)
                .setMessage(R.string.menu_settings_confirm)
                .setPositiveButton(R.string.menu_settings, (d, w) -> quitGame(true))
                .setNegativeButton(R.string.menu_cancel, null)
                .setOnDismissListener(d -> applyImmersiveMode())
                .show();
    }

    /** Ends the game process (the guest threads cannot be unwound). Optionally returns to the settings screen. */
    private void quitGame(boolean toSettings) {
        try {
            nativeFlushLog();
        } catch (UnsatisfiedLinkError ignored) {
        }
        if (toSettings) {
            Intent i = new Intent(this, LauncherActivity.class);
            i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
            i.putExtra(LauncherActivity.EXTRA_SHOW_SETTINGS, true);
            startActivity(i);
        } else {
            finishAndRemoveTask();
        }
        new Handler(Looper.getMainLooper()).postDelayed(() -> Process.killProcess(Process.myPid()), 350);
    }

    private int dpToPx(int dp) {
        return Math.round(TypedValue.applyDimension(
                TypedValue.COMPLEX_UNIT_DIP, dp, getResources().getDisplayMetrics()));
    }
}
