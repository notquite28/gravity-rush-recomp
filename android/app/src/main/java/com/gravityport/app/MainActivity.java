package com.gravityport.app;

import android.app.ActivityManager;
import android.app.NativeActivity;
import android.content.ActivityNotFoundException;
import android.content.ClipData;
import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Context;
import android.content.Intent;
import android.graphics.Color;
import android.content.res.ColorStateList;
import android.graphics.drawable.ColorDrawable;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.InsetDrawable;
import android.graphics.drawable.RippleDrawable;
import android.hardware.display.DisplayManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.os.Process;
import android.os.SystemClock;
import android.provider.MediaStore;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;
import android.util.TypedValue;
import android.view.Display;
import android.view.Gravity;
import android.view.Surface;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.ImageButton;
import android.widget.PopupWindow;
import android.widget.TextView;
import android.widget.Toast;
import android.app.AlertDialog;

import java.io.File;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;
import java.util.UUID;
import java.util.function.Consumer;

/** Base game activity. The concrete subclasses (Game30Activity / Game60Activity) load the matching native library
 *  (they differ only in the generated game code: stock 30 fps or the 60 fps patch set); the JNI methods below are
 *  bound to this class. Runs in the ":game" process. */
public class MainActivity extends NativeActivity {

    private String diagnosticRunId;

    private String diagnosticRunId() {
        return diagnosticRunId;
    }
    static final String EXTRA_GPU_DRIVER_ID = "gpu_driver_id";
    static final String EXTRA_PREPARED_FPS = "prepared_fps";
    static final String EXTRA_PERFORMANCE_CAPTURE = "performance_capture";
    static final String EXTRA_STARTUP_SAVE_SLOT = "startup_save_slot";
    static final String SELECTED_SAVE_REQUIRES_QUIT =
            "Quit the running game from its menu, then choose the save again.";
    private int startupSaveSlot = -1;

    private int startupSaveSlot() {
        return startupSaveSlot;
    }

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

    private PopupWindow menuOverlayPopup;
    private PopupWindow performancePopup;
    private final Handler performanceHandler = new Handler(Looper.getMainLooper());
    private final Runnable retryPerformanceOverlay = this::updatePerformanceOverlay;
    private final Runnable sampleMinimalFps = this::updateMinimalFps;
    private PerformanceOverlay performanceMode = PerformanceOverlay.OFF;
    private PerformanceCapture captureMode = PerformanceCapture.DEFAULT;
    private PerformanceCapture activeCapture;
    private long captureGeneration;
    private FramePacing.PresentRate minimalFpsRate;
    private GamePerformance performance;
    private boolean resumed;
    private AlertDialog menuDialog;
    private SavePicker savePicker;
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
    private native long nativeGetPresentCount();
    private native long nativeBeginGpuTiming();
    private native void nativeEndGpuTiming(long generation);
    private native int nativeTakeGraphicsSample(long generation, long[] gpu, long[] intervals);
    private native long nativeBeginPerformanceCapture(boolean gpuTimestamps);
    private native void nativeEndPerformanceCapture(long generation);
    private native int nativeTakePerformanceCapture(long generation, long[] gpu, long[] intervals);
    private native String nativeGraphicsDriver();
    private native boolean nativeBloomOptimization();
    private native void nativeSetBloomOptimization(boolean enabled);
    private native void nativeTouchButton(int id, boolean down);
    private native void nativeTouchStick(int which, float x, float y, boolean active);
    private native boolean nativeIsSavePickerPending(long request);
    native void nativeObserveSavePickerController(long request, int deviceId);
    private native void nativeSavePickerResult(long request, int slot, boolean overwriteConfirmed);

    // Native requests may have closed before the posted UI work runs.
    private void showSavePicker(long request, int mode, int focusId, int[] ids, int[] occupied, byte[][] labels) {
        runOnUiThread(() -> {
            if (!nativeIsSavePickerPending(request) || ownsSavePicker(request)) return;
            if (!resumed || isFinishing() || isDestroyed() || getWindow().getDecorView().getWindowToken() == null) {
                replyToSavePicker(request, -1, false);
                return;
            }
            boolean replacing = savePicker != null;
            clearSavePicker();
            if (ids.length == 0) {
                Toast.makeText(this, "No save slots available.", Toast.LENGTH_SHORT).show();
                replyToSavePicker(request, -1, false);
                if (replacing) restoreAfterSavePicker();
                return;
            }

            savePicker = new SavePicker(this, request, mode == 1, focusId, ids, occupied, labels,
                    (slot, overwrite) -> finishSavePicker(request, slot, overwrite));
            if (menuDialog != null) menuDialog.dismiss();
            if (touchControls != null) touchControls.hide();
            hideMenuButton();
            if (nativeIsSavePickerPending(request)) {
                savePicker.show();
            } else {
                finishSavePicker(request, -1, false);
            }
        });
    }

    private void dismissSavePicker(long request) {
        runOnUiThread(() -> {
            if (!ownsSavePicker(request)) return;
            clearSavePicker();
            restoreAfterSavePicker();
        });
    }

    private boolean ownsSavePicker(long request) {
        return savePicker != null && savePicker.request == request;
    }

    private void cancelSavePicker() {
        if (savePicker != null) finishSavePicker(savePicker.request, -1, false);
    }

    private void finishSavePicker(long request, int slot, boolean overwriteConfirmed) {
        if (!ownsSavePicker(request)) return;
        clearSavePicker();
        replyToSavePicker(request, slot, overwriteConfirmed);
        restoreAfterSavePicker();
    }

    private void replyToSavePicker(long request, int slot, boolean overwriteConfirmed) {
        if (nativeIsSavePickerPending(request)) nativeSavePickerResult(request, slot, overwriteConfirmed);
    }

    private void clearSavePicker() {
        if (savePicker == null) return;
        SavePicker picker = savePicker;
        savePicker = null;
        picker.dismiss();
    }

    private void restoreAfterSavePicker() {
        if (!resumed || isFinishing() || isDestroyed()) return;
        applyImmersiveMode();
        scheduleOverlayControls();
    }

    // ---- on-screen touch controls (setting: LauncherActivity.P_TOUCH) ----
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
        if (savePicker != null || !resumed || isFinishing() || isDestroyed()) return;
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
            showOverlayControls();
        } else {
            touchControls.hide();
            hideMenuButton();
        }
        if (padListener == null) {
            padListener = TouchControls.listen(this, () -> getWindow().getDecorView().post(this::updateTouchControls));
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        diagnosticRunId = UUID.randomUUID().toString();
        if (Build.VERSION.SDK_INT >= 30) {
            try {
                ActivityManager manager = getSystemService(ActivityManager.class);
                if (manager != null) {
                    manager.setProcessStateSummary(diagnosticRunId.getBytes(StandardCharsets.US_ASCII));
                } else {
                    Log.w("GravityPort", "ActivityManager unavailable; game exit cannot be matched");
                }
            } catch (RuntimeException e) {
                Log.w("GravityPort", "Could not register game diagnostic run", e);
            }
        }
        Intent launch = getIntent();
        if (launch != null) {
            if (savedInstanceState == null) {
                int slot = launch.getIntExtra(EXTRA_STARTUP_SAVE_SLOT, -1);
                if (slot >= 0 && slot < 20) startupSaveSlot = slot;
            }
            launch.removeExtra(EXTRA_STARTUP_SAVE_SLOT);
        }
        if (!BuildConfig.GR_BOOTSTRAP) extractShaders();
        // Set the default before NativeActivity starts the native game thread.
        Locale locale = getResources().getConfiguration().getLocales().get(0);
        try {
            Os.setenv("GR_LANG", Integer.toString(VitaLanguage.fromLocale(locale)), false);
        } catch (ErrnoException e) {
            Log.w("GravityPort", "Could not set the Vita language from the Android locale", e);
        }
        super.onCreate(savedInstanceState);
        if (BuildConfig.GR_MALI_DIAGNOSTIC) {
            captureMode = PerformanceCapture.fromId(getIntent().getStringExtra(EXTRA_PERFORMANCE_CAPTURE));
        }
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        applyPerformanceHints();
        applyImmersiveMode();
        registerDisplayRotationListener();
        pushDisplayRotation();
        scheduleOverlayControls();
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        if (intent.hasExtra(EXTRA_STARTUP_SAVE_SLOT)) {
            intent.removeExtra(EXTRA_STARTUP_SAVE_SLOT);
            showToast(SELECTED_SAVE_REQUIRES_QUIT);
        }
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
        cancelSavePicker();
        hidePerformanceOverlay();
        if (performance != null) performance.cancelShare();
        if (touchControls != null) touchControls.hide();
        hideMenuButton();
        setGameState(false);
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        resumed = false;
        cancelSavePicker();
        if (touchControls != null) touchControls.hide();
        hidePerformanceOverlay();
        if (performance != null) performance.close();
        unregisterDisplayRotationListener();
        hideMenuButton();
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
        getWindow().getDecorView().post(this::updateTouchControls);
    }

    private ImageButton makeMenuButton() {
        ImageButton button = new ImageButton(this);
        button.setImageResource(R.drawable.ic_game_menu);
        button.setContentDescription(getString(R.string.open_game_menu));
        button.setTooltipText(getString(R.string.open_game_menu));
        button.setFocusable(false);
        button.setFocusableInTouchMode(false);

        GradientDrawable background = new GradientDrawable();
        background.setColor(0x66182436);
        background.setCornerRadius(dpToPx(9));
        background.setStroke(dpToPx(1), 0x6656B6F7);
        button.setBackground(new InsetDrawable(new RippleDrawable(
                ColorStateList.valueOf(0x6656B6F7), background, null), dpToPx(7)));
        button.setImageAlpha(204);
        int padding = dpToPx(15);
        button.setPadding(padding, padding, padding, padding);
        button.setOnClickListener(v -> showGameMenuUi());
        return button;
    }

    private void showOverlayControls() {
        if (savePicker != null || !resumed || isFinishing() || isDestroyed()
                || touchControls == null || !touchControls.isShown()) {
            return;
        }
        View decorView = getWindow().getDecorView();
        if (decorView.getWindowToken() == null) {
            decorView.post(this::showOverlayControls);
            return;
        }
        if (menuOverlayPopup != null && menuOverlayPopup.isShowing()) {
            return;
        }

        // NativeActivity calls getWindow().takeSurface(this), so Views inside DecorView
        // are not drawn; a non-focusable PopupWindow renders reliably on top.
        ImageButton button = makeMenuButton();
        int size = dpToPx(48);
        PopupWindow popup = new PopupWindow(button, size, size, false);
        popup.setTouchable(true);
        popup.setOutsideTouchable(false);
        popup.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));

        int margin = dpToPx(16);
        int endInset = 0, topInset = 0;
        WindowInsets insets = decorView.getRootWindowInsets();
        if (insets != null && insets.getDisplayCutout() != null) {
            android.view.DisplayCutout cutout = insets.getDisplayCutout();
            endInset = decorView.getLayoutDirection() == View.LAYOUT_DIRECTION_RTL
                    ? cutout.getSafeInsetLeft() : cutout.getSafeInsetRight();
            topInset = cutout.getSafeInsetTop();
        }
        popup.showAtLocation(decorView, Gravity.TOP | Gravity.END,
                margin + endInset, margin + topInset);
        menuOverlayPopup = popup;
    }

    private void hideMenuButton() {
        if (menuOverlayPopup != null) {
            try {
                menuOverlayPopup.dismiss();
            } catch (IllegalArgumentException ignored) {
            }
            menuOverlayPopup = null;
        }
    }

    private void recenterGyro() {
        try {
            nativeRecenterMotion();
        } catch (UnsatisfiedLinkError ignored) {
        }
        Toast.makeText(this, "Gyro recentered", Toast.LENGTH_SHORT).show();
    }

    private void shareLogFile() {
        File logFile = null;
        try {
            nativeFlushLog();
            String nativePath = nativeGetLogPath();
            if (nativePath != null && !nativePath.isEmpty()) {
                logFile = new File(nativePath);
            }
        } catch (UnsatisfiedLinkError ignored) {
        }

        if (logFile == null || !logFile.isFile() || logFile.length() == 0) {
            Toast.makeText(this, "Log file not available yet", Toast.LENGTH_SHORT).show();
            return;
        }

        exportDiagnostic(logFile, "gravity-rush-log", ".txt", "text/plain", R.string.share_log);
    }

    private GamePerformance gamePerformance() {
        if (performance == null) {
            performance = new GamePerformance(this, performanceHandler, this::safePresentCount, this::nativeGraphicsDriver);
        }
        return performance;
    }

    private void updatePerformanceOverlay() {
        performanceHandler.removeCallbacks(retryPerformanceOverlay);
        if (!resumed || isFinishing() || isDestroyed()) {
            hidePerformanceOverlay();
            return;
        }

        PerformanceOverlay mode = PerformanceOverlay.read(getSharedPreferences(LauncherActivity.PREFS, MODE_PRIVATE));
        PerformanceCapture nextCapture = captureMode.enabledFor(mode) ? captureMode : null;
        boolean captureChanged = activeCapture != nextCapture;
        if (captureChanged) stopPerformanceCapture();

        if (mode == PerformanceOverlay.OFF) {
            dismissPerformancePopup();
        } else {
            if (captureMode == PerformanceCapture.OFF) mode = PerformanceOverlay.MINIMAL;
            if (performancePopup == null) {
                View decorView = getWindow().getDecorView();
                if (decorView.getWindowToken() == null) {
                    performanceHandler.postDelayed(retryPerformanceOverlay, 200);
                    mode = PerformanceOverlay.OFF;
                } else {
                    showPerformancePopup(decorView);
                }
            }
        }

        boolean popupChanged = mode != performanceMode;
        performanceMode = mode;
        if (popupChanged) {
            stopMinimalFps();
            if (mode != PerformanceOverlay.OFF) setPerformanceReadout(getString(R.string.performance_waiting));
        }

        if (captureChanged && nextCapture != null) {
            startPerformanceCapture(nextCapture);
        } else if (popupChanged && activeCapture != null) {
            performance.setDisplay(performanceDisplay(), performanceMode);
        }
        if (popupChanged && mode == PerformanceOverlay.MINIMAL) {
            minimalFpsRate = new FramePacing.PresentRate();
            updateMinimalFps();
        }
    }

    private Consumer<String> performanceDisplay() {
        return performanceMode == PerformanceOverlay.MEDIUM || performanceMode == PerformanceOverlay.FULL
                ? this::setPerformanceReadout : null;
    }

    private void setPerformanceReadout(String text) {
        TextView view = (TextView) performancePopup.getContentView();
        if (!text.contentEquals(view.getText())) view.setText(text);
    }

    private void showPerformancePopup(View decorView) {
        TextView readout = new TextView(this);
        readout.setTextColor(Color.WHITE);
        readout.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f);
        readout.setTypeface(android.graphics.Typeface.MONOSPACE);
        readout.setBackgroundColor(0x99000000);
        readout.setPadding(dpToPx(8), dpToPx(2), dpToPx(8), dpToPx(2));
        performancePopup = new PopupWindow(readout, ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT, false);
        performancePopup.setTouchable(false);
        performancePopup.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
        performancePopup.showAtLocation(decorView, Gravity.TOP | Gravity.START, dpToPx(16), dpToPx(16));
    }

    private void updateMinimalFps() {
        long count = safePresentCount();
        if (count < 0) {
            setPerformanceReadout(getString(R.string.performance_readout_minimal, getString(R.string.performance_unavailable)));
            return;
        }
        long tenths = minimalFpsRate.sampleTenths(count, SystemClock.elapsedRealtime());
        if (tenths >= 0) {
            String fps = String.format(Locale.ROOT, "%.1f", tenths / 10.0);
            setPerformanceReadout(getString(R.string.performance_readout_minimal, fps));
        }
        performanceHandler.postDelayed(sampleMinimalFps, 1_000);
    }

    private void stopMinimalFps() {
        performanceHandler.removeCallbacks(sampleMinimalFps);
        minimalFpsRate = null;
    }

    private void startPerformanceCapture(PerformanceCapture capture) {
        boolean legacy = capture == PerformanceCapture.DEFAULT;
        long generation = beginPerformanceCapture(capture);
        GamePerformance.GraphicsSampler sampler = generation == 0 ? null : legacy
                ? (gpu, intervals) -> nativeTakeGraphicsSample(generation, gpu, intervals)
                : (gpu, intervals) -> nativeTakePerformanceCapture(generation, gpu, intervals);
        activeCapture = capture;
        captureGeneration = generation;
        logPerformanceCapture("start");
        gamePerformance().start(capture, sampler, performanceDisplay(), performanceMode);
    }

    private void stopPerformanceCapture() {
        if (activeCapture == null) return;
        performance.stop();
        if (captureGeneration != 0) {
            try {
                if (activeCapture == PerformanceCapture.DEFAULT) nativeEndGpuTiming(captureGeneration);
                else nativeEndPerformanceCapture(captureGeneration);
            } catch (UnsatisfiedLinkError ignored) {
                // Older private prebuilts may lack timing JNI.
            }
            captureGeneration = 0;
        }
        logPerformanceCapture("end");
        activeCapture = null;
    }

    private void logPerformanceCapture(String action) {
        Log.i("GravityPort", "PERF capture " + action + " mode=" + activeCapture.id + " popup=" + performanceMode);
    }

    private void hidePerformanceOverlay() {
        performanceHandler.removeCallbacks(retryPerformanceOverlay);
        stopMinimalFps();
        stopPerformanceCapture();
        dismissPerformancePopup();
        performanceMode = PerformanceOverlay.OFF;
    }

    private void dismissPerformancePopup() {
        if (performancePopup != null) {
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

    private long beginPerformanceCapture(PerformanceCapture capture) {
        try {
            return capture == PerformanceCapture.DEFAULT
                    ? nativeBeginGpuTiming()
                    : nativeBeginPerformanceCapture(capture.gpuTimestamps);
        } catch (UnsatisfiedLinkError ignored) {
            return 0;  // Private standard prebuilts may lack generation-aware timing.
        }
    }

    private void sharePerformanceCsv() {
        if (!resumed) return;
        gamePerformance().shareCsv(csv -> {
            if (isFinishing() || isDestroyed()) return;
            if (csv == null) {
                int message = captureMode == PerformanceCapture.OFF ? R.string.performance_csv_capture_off
                        : R.string.performance_csv_unavailable;
                Toast.makeText(this, message, Toast.LENGTH_SHORT).show();
                return;
            }
            exportDiagnostic(csv, "gravity-rush-performance-" + captureMode.id,
                    ".csv", "text/csv", R.string.share_performance_csv);
        });
    }

    private void exportDiagnostic(File source, String prefix, String extension, String mimeType, int shareTitle) {
        new Thread(() -> {
            ContentResolver resolver = getContentResolver();
            String timestamp = new SimpleDateFormat("yyyyMMdd_HHmmss_SSS", Locale.US).format(new Date());
            String name = prefix + "_" + timestamp + extension;
            ContentValues values = new ContentValues();
            values.put(MediaStore.Downloads.DISPLAY_NAME, name);
            values.put(MediaStore.Downloads.MIME_TYPE, mimeType);
            values.put(MediaStore.Downloads.RELATIVE_PATH, Environment.DIRECTORY_DOWNLOADS + "/Gravity Rush Diagnostics/");
            values.put(MediaStore.Downloads.IS_PENDING, 1);
            Uri uri = null;
            try {
                uri = resolver.insert(MediaStore.Downloads.getContentUri(MediaStore.VOLUME_EXTERNAL_PRIMARY), values);
                if (uri == null) throw new IOException("Unable to create Downloads entry");
                try (OutputStream out = resolver.openOutputStream(uri)) {
                    if (out == null) throw new IOException("Unable to open Downloads entry");
                    Files.copy(source.toPath(), out);
                }
                values.clear();
                values.put(MediaStore.Downloads.IS_PENDING, 0);
                if (resolver.update(uri, values, null, null) != 1) throw new IOException("Unable to publish Downloads entry");
            } catch (IOException | IllegalArgumentException | SecurityException e) {
                Log.w("GravityPort", "Unable to export diagnostic file", e);
                if (uri != null) {
                    try {
                        resolver.delete(uri, null, null);
                    } catch (IllegalArgumentException | SecurityException cleanupError) {
                        Log.w("GravityPort", "Unable to remove incomplete diagnostic export", cleanupError);
                    }
                }
                runOnUiThread(() -> {
                    if (!isFinishing() && !isDestroyed()) {
                        Toast.makeText(this, R.string.diagnostic_export_failed, Toast.LENGTH_LONG).show();
                    }
                });
                return;
            }

            Uri saved = uri;
            runOnUiThread(() -> {
                if (isFinishing() || isDestroyed()) return;
                Toast.makeText(this, R.string.diagnostic_export_saved, Toast.LENGTH_LONG).show();
                if (!resumed) return;
                Intent send = new Intent(Intent.ACTION_SEND);
                send.setType(mimeType);
                send.putExtra(Intent.EXTRA_STREAM, saved);
                send.setClipData(ClipData.newRawUri(getString(shareTitle), saved));
                send.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                try {
                    startActivity(Intent.createChooser(send, getString(shareTitle)));
                } catch (ActivityNotFoundException e) {
                    // The file is already available in Downloads.
                }
            });
        }, "DiagnosticExport").start();
    }

    // ---------------------------------------------------------------- game menu and exit
    /** Called from native code (any thread) when Back is pressed. */
    public void showGameMenu() {
        runOnUiThread(this::showGameMenuUi);
    }

    private void showGameMenuUi() {
        if (savePicker != null || isFinishing() || isDestroyed() || (menuDialog != null && menuDialog.isShowing())) {
            return;
        }
        var prefs = getSharedPreferences(LauncherActivity.PREFS, MODE_PRIVATE);
        PerformanceOverlay mode = PerformanceOverlay.read(prefs);
        String[] items = {
                getString(R.string.menu_resume),
                getString(R.string.menu_performance, mode.label(this)),
                getString(R.string.recenter_gyro),
                getString(R.string.share_log),
                getString(R.string.share_performance_csv),
                "Touch controls: " + touchMode() + "  (tap to change)",
                getString(R.string.menu_settings),
                getString(R.string.menu_quit),
                "Bloom optimization: " + (nativeBloomOptimization() ? "On" : "Off")
        };
        trackMenuDialog(new AlertDialog.Builder(this)
                .setTitle(R.string.app_name)
                .setItems(items, (d, which) -> {
                    if (savePicker != null) return;
                    switch (which) {
                        case 1:
                            trackMenuDialog(PerformanceOverlay.choose(this, prefs, modeSelected -> updatePerformanceOverlay()));
                            break;
                        case 2: recenterGyro(); break;
                        case 3: shareLogFile(); break;
                        case 4: sharePerformanceCsv(); break;
                        case 5: cycleTouchMode(); break;
                        case 6: openSettings(); break;
                        case 7: confirmQuit(); break;
                        case 8: toggleBloomOptimization(); break;
                        default: break;
                    }
                })
                .show());
    }

    private void toggleBloomOptimization() {
        boolean enabled = !nativeBloomOptimization();
        if (BloomOptimization.write(this, enabled)) {
            nativeSetBloomOptimization(enabled);
            Toast.makeText(this, enabled ? "Bloom optimization on" : "Bloom optimization off",
                    Toast.LENGTH_SHORT).show();
        } else {
            Toast.makeText(this, "Could not save bloom optimization", Toast.LENGTH_SHORT).show();
        }
    }

    private void trackMenuDialog(AlertDialog dialog) {
        menuDialog = dialog;
        dialog.setOnDismissListener(d -> {
            if (menuDialog == dialog) menuDialog = null;
            if (savePicker == null) applyImmersiveMode();
        });
    }

    private void cycleTouchMode() {
        String m = touchMode();
        String next = m.equals("auto") ? "on" : (m.equals("on") ? "off" : "auto");
        getSharedPreferences(LauncherActivity.PREFS, MODE_PRIVATE).edit().putString(LauncherActivity.P_TOUCH, next).apply();
        updateTouchControls();
        Toast.makeText(this, "Touch controls: " + next, Toast.LENGTH_SHORT).show();
    }

    private void confirmQuit() {
        trackMenuDialog(new AlertDialog.Builder(this)
                .setTitle(R.string.menu_quit)
                .setMessage(R.string.menu_quit_confirm)
                .setPositiveButton(R.string.menu_quit, (d, w) -> quitGame(false))
                .setNegativeButton(R.string.menu_cancel, null)
                .show());
    }

    private void openSettings() {
        trackMenuDialog(new AlertDialog.Builder(this)
                .setTitle(R.string.menu_settings)
                .setMessage(R.string.menu_settings_confirm)
                .setPositiveButton(R.string.menu_settings, (d, w) -> quitGame(true))
                .setNegativeButton(R.string.menu_cancel, null)
                .show());
    }

    /** Ends the game process (the guest threads cannot be unwound). Optionally returns to the settings screen. */
    private void quitGame(boolean toSettings) {
        if (savePicker != null) return;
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
            finishGameTask();
        }
        new Handler(Looper.getMainLooper()).postDelayed(() -> Process.killProcess(Process.myPid()), 350);
    }

    private void finishGameTask() {
        // The launcher now stays underneath the game, so the game may not be the task root.
        if (!isTaskRoot()) {
            try {
                ActivityManager manager = getSystemService(ActivityManager.class);
                if (manager != null) {
                    int taskId = getTaskId();
                    for (ActivityManager.AppTask task : manager.getAppTasks()) {
                        ActivityManager.RecentTaskInfo info = task.getTaskInfo();
                        if (info != null && info.taskId == taskId) {
                            task.finishAndRemoveTask();
                            return;
                        }
                    }
                }
            } catch (RuntimeException e) {
                Log.w("GravityPort", "Could not remove the game task", e);
            }
        }
        finishAndRemoveTask();
    }

    private int dpToPx(int dp) {
        return Math.round(TypedValue.applyDimension(
                TypedValue.COMPLEX_UNIT_DIP, dp, getResources().getDisplayMetrics()));
    }
}
