package com.gravityport.app;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ActivityNotFoundException;
import android.content.ClipboardManager;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.text.InputType;
import android.view.WindowManager;
import android.widget.EditText;
import android.widget.ProgressBar;
import android.widget.Toast;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.drawable.GradientDrawable;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.CompoundButton;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.Switch;
import android.widget.TextView;

import java.io.File;
import java.io.FileWriter;
import java.io.IOException;
import java.io.InputStream;
import java.lang.ref.WeakReference;
import java.util.List;
import java.util.Locale;

/**
 * Launcher + settings screen ("Gravity Rush"). Settings live in SharedPreferences and are written to
 * <files>/gr_settings.txt (KEY=VALUE, read by the native layer at start-up; gr_env.txt still wins).
 * Play starts Game30Activity (30 fps, libgravityport.so) or Game60Activity (60 fps patch set, libgravityport60.so),
 * both in the ":game" process.
 */
public class LauncherActivity extends Activity {
    static final String PREFS = "gr_settings";
    static final String P_FPS = "fps_overlay";
    static final String P_RATE = "framerate";
    static final String P_SCALE = "scale";
    static final String P_STICK = "stick_x100";
    static final String P_PS4 = "ps4_controls";
    static final String P_PERF = "verbose_perf";
    static final String P_WIDE = "widescreen";            // legacy toggle (false -> 16:9)
    static final String P_ASPECT = "aspect";               // "native" | "16:9" | "21:9" | "4:3" | "custom"
    static final String P_ASPECT_CUSTOM = "aspect_custom"; // number (w/h) or "w:h" for the custom option
    static final String P_SKIP = "skip_launcher";
    static final String P_TOUCH = "touch_controls";        // "auto" | "on" | "off"
    static final String P_HIDE_OVERLAY = "hide_overlay";   // hide the Share Log / Recenter buttons
    static final String P_TILT = "slide_tilt_deg";         // gravity slide: roll (degrees) injected at full left-stick while L2+R2 are held
    static final String P_STEER = "slide_steer_pct";       // gravity slide stick steering: finger travel, % of panel width (0 = off)
    static final String EXTRA_SHOW_SETTINGS = "show_settings";

    private static final float[] SCALES = {0.75f, 1.0f, 1.5f, 2.0f, 3.0f};
    private static final String[] SCALE_NAMES = {
            "0.75x  (720 x 408)", "1x  (960 x 544, Vita native)", "1.5x  (1440 x 816)", "2x  (1920 x 1088, default)", "3x  (2880 x 1632)"};

    private SharedPreferences prefs;
    private static final int REQ_DRIVER_ZIP = 76;
    private static final int REQ_DECRYPTED_ZIP = 77;
    private static final String SYSTEM_DRIVER = "System driver";
    private Button play, chooseDriver, importDriver, fetchDriver;
    private TextView driverStatus;
    private Thread driverWorker;
    private GameBuild gameBuild;
    private Button releaseLink;
    // Release check state belongs to the launcher process; all access is on the UI thread.
    private static BootstrapReleaseCheck.Update availableUpdate;
    private static boolean checkingRelease;
    private static WeakReference<LauncherActivity> currentLauncher = new WeakReference<>(null);

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        prefs = getSharedPreferences(PREFS, MODE_PRIVATE);
        boolean forceSettings = getIntent() != null && getIntent().getBooleanExtra(EXTRA_SHOW_SETTINGS, false);
        filesDir = getExternalFilesDir(null) != null ? getExternalFilesDir(null).getAbsolutePath() : getFilesDir().getAbsolutePath();
        Bundle pkgForm = b == null ? null : b.getBundle("pkgForm");
        if (pkgForm != null) {
            pkgUri = pkgForm.getParcelable("pkg");
            licenseUri = pkgForm.getParcelable("license");
            keysUri = pkgForm.getParcelable("keys");
            buildPkgImportUi();
            zrifField.setText(pkgForm.getString("zrif"));
        } else if (!hasGameData()) {
            buildImportUi();
        } else if (prefs.getBoolean(P_SKIP, false) && !forceSettings) {
            writeSettingsFile();
            startGame();
        } else {
            buildUi();
        }
        if (BuildConfig.GR_BOOTSTRAP) checkForRelease();
    }

    @Override
    protected void onStart() {
        super.onStart();
        if (BuildConfig.GR_BOOTSTRAP) {
            currentLauncher = new WeakReference<>(this);
            refreshReleaseLink();
        }
    }

    @Override
    protected void onStop() {
        if (currentLauncher.get() == this) currentLauncher.clear();
        super.onStop();
    }

    private static void checkForRelease() {
        if (availableUpdate != null || checkingRelease) return;
        checkingRelease = true;
        Handler main = new Handler(Looper.getMainLooper());
        new Thread(() -> {
            BootstrapReleaseCheck.Update update = BootstrapReleaseCheck.check(BuildConfig.VERSION_NAME);
            main.post(() -> {
                checkingRelease = false;
                availableUpdate = update;
                LauncherActivity launcher = currentLauncher.get();
                if (launcher != null && !launcher.isFinishing()) launcher.refreshReleaseLink();
            });
        }, "gr-release-check").start();
    }

    @Override
    protected void onSaveInstanceState(Bundle state) {
        super.onSaveInstanceState(state);
        if (zrifField != null) {
            Bundle form = new Bundle();
            form.putParcelable("pkg", pkgUri);
            form.putParcelable("license", licenseUri);
            form.putParcelable("keys", keysUri);
            form.putString("zrif", zrifField.getText().toString());
            state.putBundle("pkgForm", form);
        }
    }

    private int dp(int v) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics()));
    }

    private TextView label(String text, int sp, int color) {
        TextView t = new TextView(this);
        t.setText(text);
        t.setTextColor(color);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        return t;
    }

    private void addReleaseLink(LinearLayout col) {
        if (!BuildConfig.GR_BOOTSTRAP) return;
        releaseLink = new Button(this);
        releaseLink.setAllCaps(false);
        releaseLink.setVisibility(View.GONE);
        col.addView(releaseLink);
        refreshReleaseLink();
    }

    private void refreshReleaseLink() {
        if (releaseLink == null || availableUpdate == null) return;
        releaseLink.setText("View update " + availableUpdate.version() + " on GitHub");
        releaseLink.setOnClickListener(v -> {
            try {
                startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse(availableUpdate.url())));
            } catch (ActivityNotFoundException ignored) {
            }
        });
        releaseLink.setVisibility(View.VISIBLE);
    }

    private void buildUi() {
        zrifField = null;
        final int fg = Color.WHITE, dim = 0xFFA0AEC0;
        ScrollView sv = new ScrollView(this);
        sv.setBackgroundColor(0xFF101820);
        sv.setFillViewport(true);
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        col.setPadding(dp(24), dp(24), dp(24), dp(24));
        sv.addView(col, new ViewGroup.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        col.addView(label("Gravity Rush", 28, fg));
        TextView sub = label("Settings take effect the next time the game starts.", 13, dim);
        sub.setPadding(0, 0, 0, dp(12));
        col.addView(sub);

        play = new Button(this);
        play.setText("Play");
        play.setTextSize(TypedValue.COMPLEX_UNIT_SP, 20);
        play.setAllCaps(false);
        play.setOnClickListener(v -> {
            writeSettingsFile();
            startGame();
        });
        col.addView(play, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(64)));
        addReleaseLink(col);

        // --- frame rate
        col.addView(section("Frame rate"));
        RadioGroup rate = new RadioGroup(this);
        rate.setOrientation(RadioGroup.VERTICAL);
        RadioButton r30 = radio("30 fps (stock)", 30);
        RadioButton r60 = optionalRate("60 fps (patched game code)", 60);
        RadioButton r120 = optionalRate("120 fps (experimental, needs a 120 Hz display)", 120);
        rate.addView(r30);
        rate.addView(r60);
        rate.addView(r120);
        int rcur = selectedFrameRate();
        rate.check(rcur == 120 ? r120.getId() : rcur == 60 ? r60.getId() : r30.getId());
        rate.setOnCheckedChangeListener((g, id) -> prefs.edit().putInt(P_RATE, id == r120.getId() ? 120 : id == r60.getId() ? 60 : 30).apply());
        col.addView(rate);

        if (GpuDrivers.supportsCustomDrivers(this)) {
            col.addView(section("GPU driver"));
            driverStatus = label("", 14, fg);
            col.addView(driverStatus);
            chooseDriver = driverButton(col, "Choose GPU driver", this::showDriverChooser);
            importDriver = driverButton(col, "Import driver ZIP", () -> openPicker(REQ_DRIVER_ZIP));
            fetchDriver = driverButton(col, "Fetch Turnip v27 R2", this::confirmTurnipFetch);
            refreshDriverSection();
        }

        // --- resolution
        col.addView(section("Internal resolution"));
        RadioGroup res = new RadioGroup(this);
        res.setOrientation(RadioGroup.VERTICAL);
        float cur = prefs.getFloat(P_SCALE, 2.0f);
        final int[] ids = new int[SCALES.length];
        for (int i = 0; i < SCALES.length; i++) {
            RadioButton rb = radio(SCALE_NAMES[i], i);
            ids[i] = rb.getId();
            res.addView(rb);
            if (Math.abs(SCALES[i] - cur) < 0.01f) {
                res.check(rb.getId());
            }
        }
        res.setOnCheckedChangeListener((g, id) -> {
            for (int i = 0; i < ids.length; i++) {
                if (ids[i] == id) {
                    prefs.edit().putFloat(P_SCALE, SCALES[i]).apply();
                }
            }
        });
        col.addView(res);

        // --- controls
        col.addView(section("Controls"));
        col.addView(toggle("PS4-style triggers: L2 + R2 = Gravity Slide, R2 = dodge swipe (no touch needed)", P_PS4, true));
        final TextView stickLabel = label("", 14, fg);
        SeekBar stick = new SeekBar(this);
        stick.setMax(100);   // 1.00x .. 2.00x
        int sv100 = prefs.getInt(P_STICK, 140);
        stick.setProgress(Math.max(0, Math.min(100, sv100 - 100)));
        stickLabel.setText(String.format(Locale.US, "Left stick multiplier: %.2fx", stick.getProgress() / 100f + 1f));
        stick.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar s, int p, boolean user) {
                stickLabel.setText(String.format(Locale.US, "Left stick multiplier: %.2fx", p / 100f + 1f));
                prefs.edit().putInt(P_STICK, 100 + p).apply();
            }

            @Override
            public void onStartTrackingTouch(SeekBar s) {
            }

            @Override
            public void onStopTrackingTouch(SeekBar s) {
            }
        });
        stickLabel.setPadding(0, dp(8), 0, 0);
        col.addView(stickLabel);
        col.addView(stick);

        final TextView steerLabel = label("", 14, fg);
        SeekBar steer = new SeekBar(this);
        steer.setMax(60);   // finger travel 0..60 % of the screen width at full stick
        steer.setProgress(Math.max(0, Math.min(60, prefs.getInt(P_STEER, 0))));
        steerLabel.setText(steerText(steer.getProgress()));
        steer.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar s, int p, boolean user) {
                steerLabel.setText(steerText(p));
                prefs.edit().putInt(P_STEER, p).apply();
            }

            @Override
            public void onStartTrackingTouch(SeekBar s) {
            }

            @Override
            public void onStopTrackingTouch(SeekBar s) {
            }
        });
        steerLabel.setPadding(0, dp(8), 0, 0);
        col.addView(steerLabel);
        col.addView(steer);

        final TextView tiltLabel = label("", 14, fg);
        SeekBar tilt = new SeekBar(this);
        tilt.setMax(70);   // 0..70 degrees
        tilt.setProgress(Math.max(0, Math.min(70, prefs.getInt(P_TILT, 35))));
        tiltLabel.setText(tiltText(tilt.getProgress()));
        tilt.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar s, int p, boolean user) {
                tiltLabel.setText(tiltText(p));
                prefs.edit().putInt(P_TILT, p).apply();
            }

            @Override
            public void onStartTrackingTouch(SeekBar s) {
            }

            @Override
            public void onStopTrackingTouch(SeekBar s) {
            }
        });
        tiltLabel.setPadding(0, dp(8), 0, 0);
        col.addView(tiltLabel);
        col.addView(tilt);

        col.addView(label("On-screen touch controls", 14, fg));
        RadioGroup tc = new RadioGroup(this);
        tc.setOrientation(RadioGroup.HORIZONTAL);
        RadioButton tcAuto = radio("Auto (when no gamepad)", 0), tcOn = radio("Always on", 1), tcOff = radio("Off", 2);
        tc.addView(tcAuto);
        tc.addView(tcOn);
        tc.addView(tcOff);
        String tcv = prefs.getString(P_TOUCH, "auto");
        tc.check(tcv.equals("on") ? tcOn.getId() : (tcv.equals("off") ? tcOff.getId() : tcAuto.getId()));
        tc.setOnCheckedChangeListener((g, id) -> prefs.edit().putString(P_TOUCH, id == tcOn.getId() ? "on" : (id == tcOff.getId() ? "off" : "auto")).apply());
        col.addView(tc);
        col.addView(toggle("Hide overlay buttons (Share Log, Recenter); they stay in the Back-hold menu", P_HIDE_OVERLAY, false));

        // --- misc
        col.addView(section("Other"));
        addAspectSettings(col);
        col.addView(toggle("Performance overlay", P_FPS, false));
        col.addView(toggle("Verbose performance log (GPU profile, bigger log)", P_PERF, false));
        col.addView(toggle("Skip this screen next time (hold Back in the game, then Settings, to come back)", P_SKIP, false));

        col.addView(section("Game data"));
        if (BuildConfig.GR_BOOTSTRAP) {
            col.addView(label("The decrypted game is installed. Import files are no longer needed to play.", 13, dim));
            if (vitaKeyCache().isFile()) {
                Button clearKeys = new Button(this);
                clearKeys.setText("Clear cached Vita keys");
                clearKeys.setAllCaps(false);
                clearKeys.setOnClickListener(v -> {
                    if (PACKAGE_BUSY.get()) {
                        showMessage("Import in progress", "Wait for the package import to finish before clearing its keys.");
                    } else if (vitaKeyCache().delete()) {
                        col.removeView(clearKeys);
                    } else {
                        showMessage("Could not clear cached Vita keys", "Try again after restarting the app.");
                    }
                });
                col.addView(clearKeys);
            }
        } else {
            col.addView(label("Gravity Rush (PCSA00011) is installed in the app's storage. The .pkg file is no longer needed and can be deleted.", 13, dim));
            Button reimport = new Button(this);
            reimport.setText("Re-import from .pkg");
            reimport.setAllCaps(false);
            reimport.setOnClickListener(v -> buildImportUi());
            col.addView(reimport);
        }
        Button del = new Button(this);
        del.setText("Delete game data (keeps saves)");
        del.setAllCaps(false);
        del.setOnClickListener(v -> new AlertDialog.Builder(this)
                .setTitle("Delete game data?")
                .setMessage(BuildConfig.GR_BOOTSTRAP
                        ? "Removes the imported dump. Your saves and compiled game cache stay."
                        : "Removes the imported game files. Your save data stays. You will need the .pkg and license again to play.")
                .setPositiveButton("Delete", (d, w) -> new Thread(() -> {
                    try {
                        if (BuildConfig.GR_BOOTSTRAP) {
                            DecryptedDump.remove(new File(filesDir, DecryptedDump.DIRECTORY).toPath());
                        } else {
                            GameImporter.deleteGame(filesDir);
                        }
                        runOnUiThread(() -> { if (!isFinishing() && !isDestroyed()) buildImportUi(); });
                    } catch (IOException e) {
                        runOnUiThread(() -> { if (!isFinishing() && !isDestroyed()) showMessage("Could not delete game data", e.getMessage()); });
                    }
                }).start())
                .setNegativeButton("Cancel", null).show());
        col.addView(del);

        col.addView(section("Save data"));
        col.addView(label("Continue a save from a real PS Vita or Vita3K: copy the savedata folder (ux0/user/00/savedata/PCSA00011) to the phone, or zip it. "
                + "Your current save is backed up first.", 13, dim));
        Button imp = new Button(this);
        imp.setText("Import save (Vita3K / Vita folder or .zip)");
        imp.setAllCaps(false);
        imp.setOnClickListener(v -> new AlertDialog.Builder(this)
                .setTitle("Import save")
                .setMessage("Pick the savedata folder (with data0000.bin and sce_sys) or a .zip containing it.")
                .setPositiveButton("Folder", (d, w) -> startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), REQ_SAVE_TREE))
                .setNeutralButton("Zip file", (d, w) -> {
                    Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
                    i.addCategory(Intent.CATEGORY_OPENABLE);
                    i.setType("*/*");
                    startActivityForResult(i, REQ_SAVE_ZIP);
                })
                .setNegativeButton("Cancel", null).show());
        col.addView(imp);
        Button exp = new Button(this);
        exp.setText("Export save (zip)");
        exp.setAllCaps(false);
        exp.setOnClickListener(v -> {
            Intent i = new Intent(Intent.ACTION_CREATE_DOCUMENT);
            i.addCategory(Intent.CATEGORY_OPENABLE);
            i.setType("application/zip");
            i.putExtra(Intent.EXTRA_TITLE, "gravity_rush_save.zip");
            startActivityForResult(i, REQ_SAVE_OUT);
        });
        col.addView(exp);

        TextView help = label("In game: hold Back for the performance overlay, CSV export, gyro recenter, logs, settings, and quit. "
                + "Shoulders: L1/R1 = Vita L/R (R1 = float).", 12, dim);
        help.setPadding(0, dp(16), 0, 0);
        col.addView(help);

        setContentView(sv);
    }

    private static String tiltText(int deg) {
        return deg == 0 ? "Gravity Slide stick tilt: off" : String.format(Locale.US, "Gravity Slide stick tilt: full stick = %d degrees of roll (like tilting the console)", deg);
    }

    private static String steerText(int pct) {
        return pct == 0 ? "Gravity Slide finger steering (alternative to tilt): off" : String.format(Locale.US, "Gravity Slide finger steering (alternative to tilt): fingers move up to %d%% of the screen width", pct);
    }

    private int nextId = 1000;

    // ------------------------------------------------------------------ aspect ratio (3D view; HUD and menus stay 16:9, scaled to fit when narrower)
    private static final String[] ASPECT_KEYS = {"native", "16:9", "21:9", "4:3", "custom"};
    private static final String[] ASPECT_NAMES = {
            "Native (fill the whole screen, default)", "16:9 (Vita original, bars on wider screens)", "21:9 (ultrawide)",
            "4:3 (HUD scaled to fit the width)", "Custom"};

    private String aspectKey() {
        String k = prefs.getString(P_ASPECT, null);
        if (k == null) {
            k = prefs.getBoolean(P_WIDE, true) ? "native" : "16:9";   // migrate the old widescreen toggle
        }
        return k;
    }

    /** Value for GR_ASPECT: "" = native. */
    private String aspectValue() {
        String k = aspectKey();
        switch (k) {
            case "16:9": return "1.7778";
            case "21:9": return "2.3333";
            case "4:3": return "1.3333";
            case "custom": {
                String c = prefs.getString(P_ASPECT_CUSTOM, "").trim();
                try {
                    double v = c.contains(":") ? Double.parseDouble(c.substring(0, c.indexOf(':')).trim()) / Double.parseDouble(c.substring(c.indexOf(':') + 1).trim()) : Double.parseDouble(c);
                    if (v >= 1.0 && v <= 3.0) {
                        return String.format(Locale.US, "%.4f", v);
                    }
                } catch (RuntimeException ignored) {
                }
                return "";
            }
            default: return "";
        }
    }

    private void addAspectSettings(LinearLayout col) {
        col.addView(section("Aspect ratio"));
        RadioGroup g = new RadioGroup(this);
        g.setOrientation(RadioGroup.VERTICAL);
        final int[] ids = new int[ASPECT_KEYS.length];
        String cur = aspectKey();
        for (int i = 0; i < ASPECT_KEYS.length; i++) {
            RadioButton rb = radio(ASPECT_NAMES[i], i);
            ids[i] = rb.getId();
            g.addView(rb);
            if (ASPECT_KEYS[i].equals(cur)) {
                g.check(rb.getId());
            }
        }
        final EditText custom = new EditText(this);
        custom.setHint("custom: 1.0 - 3.0 (e.g. 2.1667) or 21:9");
        custom.setText(prefs.getString(P_ASPECT_CUSTOM, ""));
        custom.setTextColor(Color.WHITE);
        custom.setHintTextColor(0xFF888888);
        custom.setSingleLine(true);
        custom.setInputType(InputType.TYPE_CLASS_TEXT);
        custom.setVisibility(cur.equals("custom") ? View.VISIBLE : View.GONE);
        custom.addTextChangedListener(new android.text.TextWatcher() {
            @Override public void beforeTextChanged(CharSequence a, int b, int c, int d) { }
            @Override public void onTextChanged(CharSequence a, int b, int c, int d) { }
            @Override public void afterTextChanged(android.text.Editable e) {
                prefs.edit().putString(P_ASPECT_CUSTOM, e.toString()).apply();
            }
        });
        g.setOnCheckedChangeListener((grp, id) -> {
            for (int i = 0; i < ids.length; i++) {
                if (ids[i] == id) {
                    prefs.edit().putString(P_ASPECT, ASPECT_KEYS[i]).apply();
                    custom.setVisibility(ASPECT_KEYS[i].equals("custom") ? View.VISIBLE : View.GONE);
                }
            }
        });
        col.addView(g);
        col.addView(custom);
    }

    private RadioButton radio(String text, int tag) {
        RadioButton r = new RadioButton(this);
        r.setText(text);
        r.setTextColor(Color.WHITE);
        r.setId(nextId++);
        r.setPadding(dp(4), dp(6), dp(16), dp(6));
        return r;
    }

    private TextView section(String name) {
        TextView t = label(name.toUpperCase(Locale.ROOT), 12, 0xFF56B6F7);
        t.setPadding(0, dp(20), 0, dp(4));
        return t;
    }

    private Switch toggle(String text, final String key, boolean def) {
        Switch s = new Switch(this);
        s.setText(text);
        s.setTextColor(Color.WHITE);
        s.setChecked(prefs.getBoolean(key, def));
        s.setPadding(0, dp(8), 0, dp(8));
        s.setOnCheckedChangeListener((CompoundButton v, boolean on) -> prefs.edit().putBoolean(key, on).apply());
        return s;
    }

    private boolean hasFrameRate(int fps) {
        if (BuildConfig.GR_BOOTSTRAP) return fps == 60;
        return new File(getApplicationInfo().nativeLibraryDir, "libgravityport" + fps + ".so").isFile();
    }

    private int selectedFrameRate() {
        int fps = prefs.getInt(P_RATE, 30);
        if ((fps == 60 || fps == 120) && hasFrameRate(fps)) {
            return fps;
        }
        if (fps != 30) {
            prefs.edit().putInt(P_RATE, 30).apply();
        }
        return 30;
    }

    private RadioButton optionalRate(String text, int fps) {
        boolean available = hasFrameRate(fps);
        RadioButton button = radio(available ? text : text + " (not installed in this build)", fps);
        button.setEnabled(available);
        return button;
    }

    private GpuDrivers.Driver selectedDriver() {
        String id = prefs.getString(MainActivity.EXTRA_GPU_DRIVER_ID, "");
        if (id.isEmpty()) {
            return null;
        }
        GpuDrivers.Driver driver = GpuDrivers.find(this, id);
        if (driver == null) {
            selectDriver(null);
        }
        return driver;
    }

    private void selectDriver(GpuDrivers.Driver driver) {
        prefs.edit().putString(MainActivity.EXTRA_GPU_DRIVER_ID, driver == null ? "" : driver.id).apply();
    }

    private Button driverButton(LinearLayout col, String title, Runnable action) {
        Button button = new Button(this);
        button.setText(title);
        button.setAllCaps(false);
        button.setOnClickListener(v -> action.run());
        col.addView(button);
        return button;
    }

    private void refreshDriverSection() {
        boolean busy = driverWorker != null;
        GpuDrivers.Driver driver = busy ? null : selectedDriver();
        driverStatus.setText(busy ? "Installing GPU driver…" : driver == null ? SYSTEM_DRIVER : driver.label());
        play.setEnabled(!busy);
        chooseDriver.setEnabled(!busy);
        importDriver.setEnabled(!busy);
        fetchDriver.setEnabled(!busy);
    }

    private void showDriverChooser() {
        GpuDrivers.Driver current = selectedDriver();
        List<GpuDrivers.Driver> drivers = GpuDrivers.list(this);
        String[] labels = new String[drivers.size() + 1];
        labels[0] = SYSTEM_DRIVER;
        int checked = 0;
        for (int i = 0; i < drivers.size(); i++) {
            GpuDrivers.Driver driver = drivers.get(i);
            labels[i + 1] = driver.label();
            if (current != null && driver.id.equals(current.id)) {
                checked = i + 1;
            }
        }
        new AlertDialog.Builder(this).setTitle("Choose GPU driver")
                .setSingleChoiceItems(labels, checked, (dialog, which) -> {
                    selectDriver(which == 0 ? null : drivers.get(which - 1));
                    refreshDriverSection();
                    dialog.dismiss();
                })
                .setNegativeButton("Cancel", null).show();
    }

    private void confirmTurnipFetch() {
        new AlertDialog.Builder(this).setTitle("Fetch Turnip v27 R2")
                .setMessage("Download StevenMXZ's Turnip v27 R2 from GitHub? The ZIP contains native GPU driver code that Gravity Rush will use on the next Play.")
                .setPositiveButton("Fetch", (dialog, which) -> installDriver(null))
                .setNegativeButton("Cancel", null).show();
    }

    private void installDriver(Uri source) {
        if (driverWorker != null || driverStatus == null) {
            return;
        }
        driverWorker = new Thread(() -> {
            GpuDrivers.Driver driver = null;
            String error = null;
            try {
                if (source == null) {
                    driver = GpuDrivers.fetchTurnipR2(getApplicationContext());
                } else {
                    try (InputStream in = getContentResolver().openInputStream(source)) {
                        if (in == null) {
                            throw new IOException("The document provider could not open the ZIP.");
                        }
                        driver = GpuDrivers.install(getApplicationContext(), in);
                    }
                }
            } catch (IOException | SecurityException e) {
                error = e.getMessage() == null ? e.getClass().getSimpleName() : e.getMessage();
            }
            GpuDrivers.Driver installed = driver;
            String message = error;
            runOnUiThread(() -> {
                driverWorker = null;
                if (isFinishing() || isDestroyed()) {
                    return;
                }
                if (message == null) {
                    selectDriver(installed);
                }
                refreshDriverSection();
                if (message != null) {
                    showMessage("Could not install GPU driver", message);
                }
            });
        }, "gr-driver-install");
        refreshDriverSection();
        driverWorker.start();
    }

    @Override
    protected void onDestroy() {
        if (driverWorker != null) {
            driverWorker.interrupt();
        }
        if (gameBuild != null) gameBuild.cancel();
        if (BuildConfig.GR_BOOTSTRAP) cancelFlag = true;
        super.onDestroy();
    }

    private void writeSettingsFile() {
        File dir = getExternalFilesDir(null);
        if (dir == null) {
            return;
        }
        StringBuilder sb = new StringBuilder("# written by the launcher settings screen; gr_env.txt overrides these\n");
        sb.append(String.format(Locale.US, "GR_SCALE=%.2f\n", prefs.getFloat(P_SCALE, 2.0f)));
        sb.append(String.format(Locale.US, "GR_STICK_MULT=%.2f\n", prefs.getInt(P_STICK, 140) / 100f));
        sb.append(String.format(Locale.US, "GR_SLIDE_STEER=%.2f\n", prefs.getInt(P_STEER, 0) / 100f));
        sb.append(String.format(Locale.US, "GR_SLIDE_TILT_DEG=%d\n", prefs.getInt(P_TILT, 35)));
        sb.append("GR_PS4_CONTROLS=").append(prefs.getBoolean(P_PS4, true) ? 1 : 0).append('\n');
        String asp = aspectValue();   // "" = native (fill the screen)
        sb.append("GR_WIDESCREEN=1\n");
        if (!asp.isEmpty()) {
            sb.append("GR_ASPECT=").append(asp).append('\n');
        }
        sb.append("GR_FRAMERATE=").append(selectedFrameRate()).append('\n');
        if (prefs.getBoolean(P_PERF, false)) {
            sb.append("GXM_PROFILE=1\n");
        }
        try (FileWriter w = new FileWriter(new File(dir, "gr_settings.txt"))) {
            w.write(sb.toString());
        } catch (IOException ignored) {
        }
    }


    // ------------------------------------------------------------------ game import (PKG + license picked via SAF)
    private static final int REQ_PKG = 71, REQ_LIC = 72, REQ_SAVE_TREE = 73, REQ_SAVE_ZIP = 74, REQ_SAVE_OUT = 75;
    private static final int REQ_VITA_KEYS = 78;
    private static final String VITA_KEY_CACHE = "vita-import.grkeys";
    // Recreation can leave a previous Activity's worker unwinding in this process.
    private static final java.util.concurrent.atomic.AtomicBoolean PACKAGE_BUSY =
            new java.util.concurrent.atomic.AtomicBoolean();
    private String filesDir;
    private Uri pkgUri;
    private Uri keysUri;
    private TextView keysLabel;
    private Uri licenseUri;
    private EditText zrifField;
    private TextView pkgLabel, licLabel;
    private Button startBtn;
    private volatile boolean importing;
    private volatile boolean cancelFlag;

    private void buildImportUi() {
        getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (BuildConfig.GR_BOOTSTRAP) {
            buildDumpImportUi();
            return;
        }
        buildPkgImportUi();
    }

    private void buildPkgImportUi() {
        final int fg = Color.WHITE, dim = 0xFFA0AEC0;
        ScrollView sv = new ScrollView(this);
        sv.setBackgroundColor(0xFF101820);
        sv.setFillViewport(true);
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        col.setPadding(dp(24), dp(24), dp(24), dp(24));
        sv.addView(col, new ViewGroup.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        col.addView(label("Gravity Rush", 28, fg));
        TextView sub = label(BuildConfig.GR_BOOTSTRAP
                ? "Choose your game package and license. Use cached keys, choose a local key bundle, or download Vita3K sources."
                : "Install the game from your own PS Vita package and license (zRIF, work.bin, or .rif).", 13, dim);
        sub.setPadding(0, 0, 0, dp(12));
        col.addView(sub);
        addReleaseLink(col);

        Button pick = new Button(this);
        pick.setText("1. Import game (.pkg)");
        pick.setAllCaps(false);
        pick.setOnClickListener(v -> openPicker(REQ_PKG));
        col.addView(pick, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(56)));
        pkgLabel = label(pkgUri == null ? "No file selected" : "Selected: " + displayName(pkgUri), 13, dim);
        col.addView(pkgLabel);

        col.addView(section("2. License"));
        EditText previousZrif = zrifField;
        zrifField = new EditText(this);
        zrifField.setHint("Paste the zRIF text here");
        zrifField.setTextColor(fg);
        zrifField.setHintTextColor(dim);
        zrifField.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        zrifField.setMinLines(2);
        zrifField.setMaxLines(4);
        if (previousZrif != null) zrifField.setText(previousZrif.getText());
        col.addView(zrifField);
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        Button paste = new Button(this);
        paste.setText("Paste");
        paste.setAllCaps(false);
        paste.setOnClickListener(v -> {
            ClipboardManager cm = (ClipboardManager) getSystemService(CLIPBOARD_SERVICE);
            if (cm != null && cm.hasPrimaryClip() && cm.getPrimaryClip().getItemCount() > 0) {
                CharSequence t = cm.getPrimaryClip().getItemAt(0).coerceToText(this);
                zrifField.setText(t == null ? "" : t.toString().trim());
            }
        });
        Button lic = new Button(this);
        lic.setText("Pick work.bin / .rif file");
        lic.setAllCaps(false);
        lic.setOnClickListener(v -> openPicker(REQ_LIC));
        row.addView(paste);
        row.addView(lic);
        col.addView(row);
        licLabel = label(licenseUri == null ? "" : "License file: " + displayName(licenseUri), 13, dim);
        col.addView(licLabel);
        if (BuildConfig.GR_BOOTSTRAP) {
            Button keys = new Button(this);
            keys.setText("3. Choose Vita key bundle");
            keys.setAllCaps(false);
            keys.setOnClickListener(v -> openPicker(REQ_VITA_KEYS));
            col.addView(keys);
            keysLabel = label(keysUri != null ? "Key bundle selected" :
                    vitaKeyCache().isFile() ? "Downloaded keys cached for offline import" : "No key bundle selected", 13, dim);
            col.addView(keysLabel);
        }

        startBtn = new Button(this);
        startBtn.setText("Start import");
        startBtn.setAllCaps(false);
        startBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 18);
        startBtn.setOnClickListener(v -> startImport(false));
        LinearLayout.LayoutParams slp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(60));
        slp.topMargin = dp(20);
        col.addView(startBtn, slp);
        if (BuildConfig.GR_BOOTSTRAP) {
            Button download = new Button(this);
            download.setText("Download Vita3K sources and import");
            download.setAllCaps(false);
            download.setOnClickListener(v -> startImport(true));
            col.addView(download, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(56)));
        }
        if (BuildConfig.GR_BOOTSTRAP || GameImporter.isComplete(filesDir)) {
            Button back = new Button(this);
            back.setText("Back");
            back.setAllCaps(false);
            back.setOnClickListener(v -> {
                if (BuildConfig.GR_BOOTSTRAP) buildDumpImportUi();
                else buildUi();
            });
            col.addView(back);
        }
        TextView note = label("Needs about 4 GB of free space while importing (about 1.6 GB remain afterwards). Importing takes a few minutes; "
                + "keep the app open and the screen on. Only Gravity Rush (PCSA00011, version 01.01) is supported.", 12, dim);
        note.setPadding(0, dp(16), 0, 0);
        col.addView(note);
        setContentView(sv);
    }

    private void openPicker(int req) {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        startActivityForResult(i, req);
    }

    private String displayName(Uri u) {
        String name = u.getLastPathSegment();
        try (android.database.Cursor c = getContentResolver().query(u, new String[] {android.provider.OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (c != null && c.moveToFirst()) {
                name = c.getString(0);
            }
        } catch (Exception ignored) {
        }
        return name;
    }

    @Override
    protected void onActivityResult(int req, int res, Intent data) {
        super.onActivityResult(req, res, data);
        if (res != RESULT_OK || data == null || data.getData() == null) {
            return;
        }
        Uri u = data.getData();
        if (req == REQ_DECRYPTED_ZIP && BuildConfig.GR_BOOTSTRAP) {
            importDump(u);
            return;
        }
        if (req == REQ_VITA_KEYS && BuildConfig.GR_BOOTSTRAP) {
            keysUri = u;
            if (keysLabel != null) keysLabel.setText("Key bundle selected");
            return;
        }
        if (req == REQ_DRIVER_ZIP) {
            installDriver(u);
            return;
        }
        if (req == REQ_SAVE_TREE || req == REQ_SAVE_ZIP || req == REQ_SAVE_OUT) {
            runSaveTransfer(req, u);
            return;
        }
        if (req == REQ_PKG) {
            pkgUri = u;
            if (pkgLabel != null) {
                pkgLabel.setText("Selected: " + displayName(u));
            }
        } else if (req == REQ_LIC) {
            licenseUri = u;
            if (licLabel != null) licLabel.setText("License file: " + displayName(u));
        }
    }

    /** Save import (folder / zip) and export (zip) on a worker thread; result shown in a dialog. */
    private void runSaveTransfer(final int req, final Uri u) {
        Toast.makeText(this, req == REQ_SAVE_OUT ? "Exporting save..." : "Importing save...", Toast.LENGTH_SHORT).show();
        final File fdir = new File(filesDir);
        new Thread(() -> {
            String msg;
            boolean ok = true;
            File tmp = null;
            try {
                if (req == REQ_SAVE_OUT) {
                    msg = SaveTransfer.exportSave(getContentResolver(), fdir, u);
                } else if (req == REQ_SAVE_TREE) {
                    msg = SaveTransfer.importSave(SaveTransfer.listTree(getContentResolver(), u), fdir);
                } else {
                    tmp = SaveTransfer.copyToCache(getContentResolver(), u, getCacheDir());
                    try (java.util.zip.ZipFile zf = new java.util.zip.ZipFile(tmp)) {
                        msg = SaveTransfer.importSave(SaveTransfer.listZip(zf), fdir);
                    }
                }
            } catch (Exception e) {
                ok = false;
                msg = String.valueOf(e.getMessage() != null ? e.getMessage() : e);
            } finally {
                if (tmp != null) {
                    tmp.delete();
                }
            }
            final String m = msg;
            final boolean good = ok;
            runOnUiThread(() -> showMessage(req == REQ_SAVE_OUT ? (good ? "Save exported" : "Export failed") : (good ? "Save imported" : "Import failed"), m));
        }).start();
    }

    private void showMessage(String title, String msg) {
        new AlertDialog.Builder(this).setTitle(title).setMessage(msg).setPositiveButton("OK", null).show();
    }

    private void startImport(boolean downloadKeys) {
        if (importing) {
            return;
        }
        if (pkgUri == null) {
            showMessage("No package", "Pick the game's .pkg file first (button 1).");
            return;
        }
        if (BuildConfig.GR_BOOTSTRAP && !downloadKeys && keysUri == null && !vitaKeyCache().isFile()) {
            showMessage("No Vita key bundle", "Choose a local key bundle or use Download Vita3K sources and import.");
            return;
        }
        final String pastedZrif = zrifField.getText().toString().trim();
        final Uri selectedLicense = licenseUri;
        if (selectedLicense == null && pastedZrif.isEmpty()) {
            showMessage("No license", "Paste the zRIF text or pick the work.bin / .rif file.");
            return;
        }
        if (!PACKAGE_BUSY.compareAndSet(false, true)) {
            showMessage("Import in progress", "Wait for the previous package import to finish.");
            return;
        }
        buildProgressUi("Importing Gravity Rush", () -> cancelFlag = true);
        importing = true;
        cancelFlag = false;
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        final Uri selectedPackage = pkgUri;
        final Uri selectedKeys = keysUri;
        new Thread(() -> {
            final GameImporter.Listener progress = (phase, done, total, item) -> {
                int pct = total > 0 ? (int) (done * 1000 / total) : 0;
                int overall;
                String text;
                switch (phase) {
                    case GameImporter.PH_EXTRACT:
                        overall = pct / 2;
                        text = "Copying game files... " + (pct / 10) + "%\n" + item;
                        break;
                    case GameImporter.PH_DECRYPT:
                        overall = 500 + pct / 2;
                        text = "Decrypting game data... " + (pct / 10) + "%\n" + item;
                        break;
                    case GameImporter.PH_FINISH:
                        overall = 1000;
                        text = "Finishing...";
                        break;
                    default:
                        overall = 0;
                        text = "Preparing...";
                }
                final int o = overall;
                final String t = text;
                runOnUiThread(() -> {
                    if (!cancelFlag && !isFinishing() && !isDestroyed()) {
                        progressBar.setProgress(o);
                        progressText.setText(t);
                    }
                });
                return cancelFlag;
            };
            boolean ready = false;
            String error = null;
            try (ParcelFileDescriptor pkg = getContentResolver().openFileDescriptor(selectedPackage, "r")) {
                if (pkg == null) throw new IOException("The file provider refused access to the package.");
                long size = pkg.getStatSize();
                if (size <= 0) {
                    throw new IOException("Cannot read the package. Copy it to internal storage and select that copy.");
                }
                byte[] license = null;
                if (selectedLicense != null) {
                    try (InputStream in = getContentResolver().openInputStream(selectedLicense)) {
                        if (in == null) throw new IOException("Cannot open the license file.");
                        byte[] buf = new byte[8192];
                        int n = 0, k;
                        while (n < buf.length && (k = in.read(buf, n, buf.length - n)) > 0) n += k;
                        license = java.util.Arrays.copyOf(buf, n);
                    }
                }
                byte[] rif = license != null && license.length >= 0x100 && license.length <= 0x400 ? license : null;
                String zrif = pastedZrif;
                if (rif == null && zrif.isEmpty() && license != null) {
                    zrif = new String(license, java.nio.charset.StandardCharsets.US_ASCII).trim();
                }
                if (rif == null && zrif.isEmpty()) throw new IOException("The selected license is empty.");
                if (cancelFlag) throw new java.util.concurrent.CancellationException();
                File root = new File(filesDir);
                if (BuildConfig.GR_BOOTSTRAP) DecryptedDump.reclaimPackageStages(root.toPath());
                long free = root.getUsableSpace();
                long need = size + (size >> 4) + (200L << 20);
                if (free < need) {
                    throw new IOException(String.format(Locale.US,
                            "Importing needs about %.1f GB free, only %.1f GB available.", need / 1e9, free / 1e9));
                }
                if (zrif.isEmpty()) zrif = null;
                if (BuildConfig.GR_BOOTSTRAP) {
                    importBootstrapPackage(pkg, size, zrif, rif, selectedKeys, downloadKeys, progress);
                } else {
                    GameImporter.run(pkg.getFd(), size, zrif, rif, null, filesDir, progress);
                }
                ready = true;
            } catch (java.util.concurrent.CancellationException ignored) {
            } catch (IOException | SecurityException e) {
                error = e.getMessage();
                if (error == null) error = e.getClass().getSimpleName();
            } finally {
                PACKAGE_BUSY.set(false);
            }
            final boolean installed = ready;
            final String failure = error;
            runOnUiThread(() -> {
                importing = false;
                if (isFinishing() || isDestroyed()) return;
                getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                if (installed) {
                    pkgUri = null;
                    keysUri = null;
                    licenseUri = null;
                    Toast.makeText(this, "Game imported. You can delete the .pkg now.", Toast.LENGTH_LONG).show();
                    buildUi();
                } else {
                    buildPkgImportUi();
                    if (failure != null) showMessage("Import failed", failure);
                }
            });
        }, "gr-import").start();
    }

    private void importBootstrapPackage(ParcelFileDescriptor pkg, long size, String zrif, byte[] rif,
                                        Uri keysUri, boolean downloadKeys, GameImporter.Listener progress) throws IOException {
        java.nio.file.Path root = new File(filesDir).toPath();
        java.nio.file.Path staging = java.nio.file.Files.createTempDirectory(root, DecryptedDump.PACKAGE_STAGE_PREFIX);
        try {
            byte[] keys = downloadKeys
                    ? VitaKeyDownload.download(() -> cancelFlag, this::showImportStatus)
                    : readKeyBundle(keysUri);
            try {
                if (cancelFlag) throw new java.util.concurrent.CancellationException();
                GameImporter.run(pkg.getFd(), size, zrif, rif, keys, staging.toString(), progress);
                DecryptedDump.publishPackage(root, staging, () -> cancelFlag, this::showImportStatus);
                if (downloadKeys) cacheVitaKeys(keys);
            } finally {
                java.util.Arrays.fill(keys, (byte) 0);
            }
        } finally {
            DecryptedDump.remove(staging);
        }
    }

    private void showImportStatus(String message) {
        runOnUiThread(() -> {
            if (!cancelFlag && !isFinishing() && !isDestroyed()) progressText.setText(message);
        });
    }

    private File vitaKeyCache() {
        return new File(getNoBackupFilesDir(), VITA_KEY_CACHE);
    }

    private void cacheVitaKeys(byte[] keys) {
        android.util.AtomicFile cache = new android.util.AtomicFile(vitaKeyCache());
        java.io.FileOutputStream out = null;
        try {
            out = cache.startWrite();
            out.write(keys);
            cache.finishWrite(out);
        } catch (IOException e) {
            cache.failWrite(out);
            android.util.Log.w("GravityPort", "Could not cache Vita keys", e);
        }
    }

    private byte[] readKeyBundle(Uri uri) throws IOException {
        byte[] buf = new byte[8193];
        try (InputStream in = uri == null ? new java.io.FileInputStream(vitaKeyCache())
                : getContentResolver().openInputStream(uri)) {
            if (in == null) throw new IOException("Cannot open the Vita key bundle.");
            int count = 0;
            while (count < buf.length) {
                int n = in.read(buf, count, buf.length - count);
                if (n == -1) break;
                count += n;
            }
            if (count == buf.length) throw new IOException("The Vita key bundle is too large.");
            return java.util.Arrays.copyOf(buf, count);
        } finally {
            java.util.Arrays.fill(buf, (byte) 0);
        }
    }

    private ProgressBar progressBar;
    private TextView progressText;

    private void buildProgressUi(String title, Runnable stop) {
        releaseLink = null;
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        col.setBackgroundColor(0xFF101820);
        col.setGravity(Gravity.CENTER);
        col.setPadding(dp(32), dp(24), dp(32), dp(24));
        col.addView(label(title, 24, Color.WHITE));
        progressBar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        progressBar.setMax(1000);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(20);
        col.addView(progressBar, lp);
        progressText = label("Preparing...", 14, 0xFFA0AEC0);
        progressText.setPadding(0, dp(12), 0, dp(12));
        col.addView(progressText);
        Button cancel = new Button(this);
        cancel.setText("Cancel");
        cancel.setAllCaps(false);
        cancel.setOnClickListener(v -> {
            stop.run();
            cancel.setEnabled(false);
            progressText.setText("Cancelling...");
        });
        col.addView(cancel);
        setContentView(col);
    }

    @Override
    public void onBackPressed() {
        if (gameBuild != null) {
            Toast.makeText(this, "Build in progress. Use Cancel to stop it.", Toast.LENGTH_SHORT).show();
            return;
        }
        if (importing) {
            Toast.makeText(this, "Import in progress - use Cancel to stop it.", Toast.LENGTH_SHORT).show();
            return;
        }
        super.onBackPressed();
    }

    private void startGame() {
        if (BuildConfig.GR_BOOTSTRAP && !hasGameData()) {
            buildImportUi();
            return;
        }
        int rate = selectedFrameRate();
        if (BuildConfig.GR_BOOTSTRAP && GameBuild.find(this, rate) == null) {
            if (gameBuild != null) return;
            if (GameBuild.canReuseLegacy(this)) {
                if (play == null || !play.isAttachedToWindow()) buildUi();
                new AlertDialog.Builder(this).setTitle("Reuse the previous game build?")
                        .setMessage("Choose Reuse only if the saved build came from the compatible Vita3K-source download version of this app. Older builds did not record their inputs. If you are unsure, rebuild.")
                        .setPositiveButton("Reuse", (d, w) -> prepareGame(true))
                        .setNeutralButton("Rebuild", (d, w) -> prepareGame(false))
                        .setNegativeButton("Cancel", null)
                        .show();
            } else {
                prepareGame(false);
            }
            return;
        }
        Class<?> cls = BuildConfig.GR_BOOTSTRAP || rate == 30 ? Game30Activity.class :
                rate == 60 ? Game60Activity.class : Game120Activity.class;
        Intent i = new Intent(this, cls);
        i.addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP);
        if (BuildConfig.GR_BOOTSTRAP) i.putExtra(MainActivity.EXTRA_PREPARED_FPS, rate);
        if (GpuDrivers.supportsCustomDrivers(this)) {
            GpuDrivers.Driver driver = selectedDriver();
            if (driver != null) {
                i.putExtra(MainActivity.EXTRA_GPU_DRIVER_ID, driver.id);
            }
        }
        startActivity(i);
        finish();
    }

    private boolean hasGameData() {
        return BuildConfig.GR_BOOTSTRAP
                ? DecryptedDump.isInstalled(new File(filesDir).toPath()) : GameImporter.isComplete(filesDir);
    }

    private void buildDumpImportUi() {
        zrifField = null;
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        col.setBackgroundColor(0xFF101820);
        col.setPadding(dp(24), dp(24), dp(24), dp(24));
        col.addView(label("Gravity Rush", 28, Color.WHITE));
        col.addView(label("Choose how to import your copy of Gravity Rush (PCSA00011 01.01). A decrypted ZIP needs no license or Vita keys.", 15, Color.WHITE));
        Button pick = new Button(this);
        pick.setAllCaps(false);
        pick.setText("Choose decrypted dump ZIP");
        pick.setOnClickListener(v -> openPicker(REQ_DECRYPTED_ZIP));
        col.addView(pick);
        Button pkg = new Button(this);
        pkg.setAllCaps(false);
        pkg.setText("Import PKG + license");
        pkg.setOnClickListener(v -> buildPkgImportUi());
        col.addView(pkg);
        addReleaseLink(col);
        setContentView(col);
    }

    private void importDump(Uri uri) {
        if (importing) return;
        importing = true;
        cancelFlag = false;
        buildProgressUi("Importing decrypted dump", () -> cancelFlag = true);
        progressBar.setIndeterminate(true);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        new Thread(() -> {
            String error = null;
            boolean installed = false;
            try (java.io.InputStream hash = getAssets().open("elf.sha256");
                 java.io.InputStream dump = getContentResolver().openInputStream(uri)) {
                if (dump == null) throw new IOException("The file provider could not open the dump.");
                byte[] bytes = new byte[65];
                new java.io.DataInputStream(hash).readFully(bytes);
                String expected = new String(bytes, java.nio.charset.StandardCharsets.US_ASCII).trim();
                DecryptedDump.install(dump, new File(filesDir).toPath(), expected, () -> cancelFlag,
                        message -> runOnUiThread(() -> {
                            if (!cancelFlag && !isDestroyed() && !isFinishing()) progressText.setText(message);
                        }));
                installed = true;
            } catch (java.util.concurrent.CancellationException ignored) {
            } catch (IOException | IllegalArgumentException | SecurityException e) {
                error = e.getMessage();
                if (error == null) error = e.getClass().getSimpleName();
            }
            String failure = error;
            boolean ready = installed;
            runOnUiThread(() -> {
                importing = false;
                if (isFinishing() || isDestroyed()) return;
                getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                if (ready) buildUi();
                else buildImportUi();
                if (failure != null) showMessage("Could not import dump", failure);
            });
        }, "gr-dump-import").start();
    }

    private void showGameBuildProgress(GameBuild.Progress update) {
        progressText.setText("Step " + update.step + " of " + GameBuild.Progress.STEPS + "\n" + update.detail);
        progressBar.setIndeterminate(update.total == 0);
        if (update.total != 0) {
            progressBar.setMax(update.total);
            progressBar.setProgress(update.done);
        }
    }

    private void prepareGame(boolean reuseLegacy) {
        if (gameBuild != null) return;
        GameBuild build = new GameBuild();
        gameBuild = build;
        buildProgressUi("Preparing Gravity Rush", build::cancel);
        showGameBuildProgress(new GameBuild.Progress(1, 0, 0, "Unpacking offline build tools"));
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        File elf = new File(new File(filesDir, DecryptedDump.DIRECTORY), DecryptedDump.ELF);
        new Thread(() -> {
            String error = null;
            boolean built = false;
            try {
                build.run(getApplicationContext(), elf, reuseLegacy, update -> runOnUiThread(() -> {
                    if (gameBuild == build && !build.isCancelled() && !isFinishing() && !isDestroyed()) {
                        showGameBuildProgress(update);
                    }
                }));
                built = true;
            } catch (java.util.concurrent.CancellationException e) {
                // Keep the imported data. Play can retry the build.
            } catch (IOException | InterruptedException e) {
                error = e.getMessage();
                if (error == null) error = e.getClass().getSimpleName();
            }
            String failure = error;
            boolean ready = built;
            runOnUiThread(() -> {
                gameBuild = null;
                if (isFinishing() || isDestroyed()) return;
                getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                if (ready && !build.isCancelled()) {
                    startGame();
                } else {
                    buildUi();
                    if (failure != null && !build.isCancelled()) showMessage("Could not build Gravity Rush", failure);
                }
            });
        }, "gr-game-build").start();
    }
}
