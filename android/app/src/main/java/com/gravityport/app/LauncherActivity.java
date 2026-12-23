package com.gravityport.app;

import android.app.Activity;
import android.app.ActivityManager;
import android.app.AlertDialog;
import android.content.ActivityNotFoundException;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.text.InputType;
import android.view.WindowManager;
import android.widget.EditText;
import android.widget.CheckBox;
import android.widget.ProgressBar;
import android.widget.ImageView;
import android.widget.Toast;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.res.ColorStateList;
import android.graphics.Color;
import android.graphics.drawable.GradientDrawable;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.ArrayAdapter;
import android.widget.Button;
import android.widget.CompoundButton;
import android.widget.LinearLayout;
import android.widget.ListView;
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
import java.io.OutputStream;
import java.lang.ref.WeakReference;
import java.nio.file.Path;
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
    static final String P_RATE = "framerate";
    static final String P_SCALE = "scale";
    private static final String P_ANISOTROPY = "anisotropy";
    static final String P_STICK = "stick_x100";
    static final String P_PS4 = "ps4_controls";
    static final String P_PERF = "verbose_perf";
    private static final String P_MALI_EXPERIMENT = "mali_renderer_experiment";
    private static final String P_MALI_EXTRA_COUNTERS = "mali_extra_counters";
    private static final boolean CHECK_RELEASE_UPDATES = BuildConfig.GR_BOOTSTRAP && !BuildConfig.GR_MALI_DIAGNOSTIC;
    static final String P_WIDE = "widescreen";            // legacy toggle (false -> 16:9)
    static final String P_ASPECT = "aspect";               // "native" | "16:9" | "21:9" | "4:3" | "custom"
    static final String P_ASPECT_CUSTOM = "aspect_custom"; // number (w/h) or "w:h" for the custom option
    private static final String P_SETUP_COMPLETE = "setup_complete";
    static final String P_SKIP = "skip_launcher";
    private static final String P_SKIP_STARTUP_SPLASHES = "skip_startup_splashes";
    private static final String P_TURNIP_FLUSH_ALL = "turnip_flush_all";
    private static final String P_GAME_LANGUAGE = "game_language";
    static final String P_TOUCH = "touch_controls";        // "auto" | "on" | "off"
    static final String P_TILT = "slide_tilt_deg";         // gravity slide: roll (degrees) injected at full left-stick while L2+R2 are held
    static final String P_STEER = "slide_steer_pct";       // gravity slide stick steering: finger travel, % of panel width (0 = off)
    static final String EXTRA_SHOW_SETTINGS = "show_settings";

    private static final float[] SCALES = {0.75f, 1.0f, 1.5f, 2.0f, 3.0f};
    private static final String[] SCALE_NAMES = {
            "0.75x  (720 x 408)", "1x  (960 x 544, Vita native)", "1.5x  (1440 x 816)", "2x  (1920 x 1088, default)", "3x  (2880 x 1632)"};

    private SharedPreferences prefs;
    private static final int REQ_DRIVER_ZIP = 76;
    private static final int REQ_DECRYPTED_ZIP = 77;
    private static final int REQ_BUILD_IN = 79, REQ_BUILD_OUT = 80;
    private static final String SYSTEM_DRIVER = "System driver";
    private Button play, chooseSave, chooseDriver, importDriver, fetchDriver;
    private Button importSave, exportSave, buildOnDevice, fasterBuildOnDevice, readyDriverDisclosure;
    private Switch bloomToggle;
    private TextView driverStatus, driverInstallStatus;
    private Button updateButton;
    private Button importCompiledBuild, exportCompiledBuild;
    private static final java.util.concurrent.atomic.AtomicBoolean BUILD_CACHE_BUSY =
            new java.util.concurrent.atomic.AtomicBoolean();
    // Operations and their results are main-thread state. Workers only read cancellation.
    private static GameImportOperation activeGameImport;
    private static GameRemovalOperation activeGameRemoval;
    private static GameBuildOperation activeGameBuild;
    private static DriverInstallOperation activeDriverInstall;
    private Object renderedWork;
    private static BuildTransferOperation activeBuildTransfer;
    private static SaveTransferOperation activeSaveTransfer;
    private AlertDialog saveTransferDialog;
    private Object installedSaveRequest, installedSaveWorker;
    private AlertDialog installedSaveDialog;
    private static Object diagnosticWorker;
    private Object diagnosticRequest;
    private AlertDialog diagnosticDialog;

    private static final class SaveTransferOperation {
        final boolean exporting;
        volatile boolean cancelled;
        boolean installing, finished, success;
        String result;
        SaveTransfer.PreparedSave prepared;

        SaveTransferOperation(boolean exporting) {
            this.exporting = exporting;
        }
    }

    private record WorkResult(boolean success, String error) {}

    private static final class GameRemovalOperation {
        WorkResult result;
    }

    private enum ImportKind { PACKAGE, DECRYPTED_ZIP }

    private static final class GameImportOperation {
        final ImportKind kind;
        final Bundle pkgForm;
        volatile boolean cancelled;
        String progress = "Preparing...";
        int done;
        WorkResult result;

        GameImportOperation(ImportKind kind, Bundle pkgForm) {
            this.kind = kind;
            this.pkgForm = pkgForm;
        }
    }

    private static final class GameBuildOperation {
        final GameBuild build;
        GameBuild.Progress progress = new GameBuild.Progress(1, 0, 0, "Unpacking offline build tools");
        WorkResult result;

        GameBuildOperation(boolean faster) {
            build = new GameBuild(faster);
        }
    }

    private static final class DriverInstallOperation {
        boolean finished;
        GpuDrivers.Driver installed;
        String error;
    }

    private static final class BuildTransferOperation {
        final boolean exporting;
        final boolean fromSetup;
        volatile boolean cancelled;
        String progress = "Preparing...";
        WorkResult result;
        WeakReference<LauncherActivity> launcher = new WeakReference<>(null);

        BuildTransferOperation(boolean exporting, boolean fromSetup) {
            this.fromSetup = fromSetup;
            this.exporting = exporting;
        }
    }
    private int settingsPage;
    private enum SetupPage { GAME_FILES, PREPARE_GAME, READY }
    private SetupPage setupPage;
    // Launcher-process update state, accessed only on the UI thread.
    private static final Handler UPDATE_MAIN = new Handler(Looper.getMainLooper());
    private static BootstrapReleaseCheck.Update availableUpdate;
    private static boolean checkingRelease, downloadingUpdate, showCheckResult;
    private static boolean checkedUpdateCache;
    private static File preparedUpdate;
    private static String updateNotice;
    private static WeakReference<LauncherActivity> currentLauncher = new WeakReference<>(null);

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        prefs = getSharedPreferences(PREFS, MODE_PRIVATE);
        if (b != null) settingsPage = b.getInt("settingsPage", 0);
        boolean forceSettings = getIntent() != null && getIntent().getBooleanExtra(EXTRA_SHOW_SETTINGS, false);
        filesDir = getExternalFilesDir(null) != null ? getExternalFilesDir(null).getAbsolutePath() : getFilesDir().getAbsolutePath();
        if (!prefs.contains(P_SETUP_COMPLETE)) {
            // Existing installations keep their settings screen; new imports get the guide.
            prefs.edit().putBoolean(P_SETUP_COMPLETE, hasGameData()).apply();
        }
        Bundle pkgForm = b == null ? null : b.getBundle("pkgForm");
        if (renderPendingWork()) {
            // A retained operation takes precedence over the saved form.
        } else if (pkgForm != null && !(pkgForm.getBoolean("firstImport") && hasGameData())) {
            restorePkgForm(pkgForm);
        } else if (b != null && b.containsKey("setupPage")) {
            restoreScreen(b.getString("setupPage"));
        } else if (requiresSetup()) {
            showSetup();
        } else if (!forceSettings && BuildConfig.GR_BOOTSTRAP && GameBuild.find(this, selectedFrameRate()) == null) {
            showSetup(false);
        } else if (b == null && prefs.getBoolean(P_SKIP, false) && !forceSettings && !isLauncherBusy()) {
            buildUi();
            startGame();
        } else {
            buildUi();
        }
        if (CHECK_RELEASE_UPDATES && availableUpdate == null) checkForRelease(false);
    }

    @Override
    protected void onResume() {
        super.onResume();
        currentLauncher = new WeakReference<>(this);
        refreshPendingWork();
        if (isFinishing()) return;
        if (bloomToggle != null) bloomToggle.setChecked(BloomOptimization.read(this));
        if (CHECK_RELEASE_UPDATES) refreshUpdateUi();
        refreshSaveTransferUi();
    }

    @Override
    protected void onPause() {
        if (currentLauncher.get() == this) currentLauncher.clear();
        dismissDiagnostics();
        dismissInstalledSaves();
        if (saveTransferDialog != null) {
            saveTransferDialog.dismiss();
            saveTransferDialog = null;
        }
        super.onPause();
    }

    private void checkForRelease(boolean requested) {
        showCheckResult |= requested;
        if (checkingRelease) return;
        checkingRelease = true;
        boolean coldStart = !checkedUpdateCache;
        checkedUpdateCache = true;
        Context context = getApplicationContext();
        refreshCurrentUpdateUi();
        new Thread(() -> {
            if (coldStart) {
                try {
                    if (BootstrapUpdate.discardAbandonedDownload(context.getCacheDir().toPath())) {
                        UPDATE_MAIN.post(() -> reportDiscardedUpdate(
                                "The previous update download was cleared. Download it again to install."));
                    }
                } catch (IOException | SecurityException e) {
                    UPDATE_MAIN.post(() -> reportDiscardedUpdate(
                            "The previous update cannot be resumed. Download it again to install."));
                }
            }
            try {
                BootstrapReleaseCheck.Update update = BootstrapReleaseCheck.check(BuildConfig.VERSION_NAME);
                UPDATE_MAIN.post(() -> finishReleaseCheck(update, null));
            } catch (IOException | SecurityException e) {
                UPDATE_MAIN.post(() -> finishReleaseCheck(null, "Could not check for updates. Check your connection and try again."));
            }
        }, "gr-release-check").start();
    }

    private static void reportDiscardedUpdate(String message) {
        updateNotice = message;
        refreshCurrentUpdateUi();
    }

    private static void finishReleaseCheck(BootstrapReleaseCheck.Update update, String failure) {
        checkingRelease = false;
        if (failure == null) availableUpdate = update;
        if (showCheckResult && (failure != null || update == null)) {
            updateNotice = failure == null ? "No newer installable release found." : failure;
            showCheckResult = false;
        }
        if (update != null) showCheckResult = true;
        refreshCurrentUpdateUi();
    }

    private static void refreshCurrentUpdateUi() {
        LauncherActivity launcher = currentLauncher.get();
        if (launcher != null && !launcher.isFinishing()) launcher.refreshUpdateUi();
    }

    @Override
    protected void onSaveInstanceState(Bundle state) {
        super.onSaveInstanceState(state);
        state.putInt("settingsPage", settingsPage);
        if (renderedWork == null) {
            // A present key with a null value means settings, not startup routing.
            state.putString("setupPage", setupPage == null ? null : setupPage.name());
        }
        if (activeGameImport != null && activeGameImport.pkgForm != null) {
            state.putBundle("pkgForm", activeGameImport.pkgForm);
        } else if (zrifField != null) {
            state.putBundle("pkgForm", capturePkgForm());
        }
    }

    private void restoreScreen(String page) {
        if (page == null) {
            buildUi();
            return;
        }
        switch (SetupPage.valueOf(page)) {
            case GAME_FILES -> buildImportUi();
            case PREPARE_GAME -> showSetup(false);
            case READY -> showSetup(true);
        }
    }

    private Bundle capturePkgForm() {
        Bundle form = new Bundle();
        form.putParcelable("pkg", pkgUri);
        form.putParcelable("license", licenseUri);
        form.putParcelable("keys", keysUri);
        form.putString("zrif", zrifField.getText().toString());
        return form;
    }

    private void restorePkgForm(Bundle form) {
        pkgUri = form.getParcelable("pkg");
        licenseUri = form.getParcelable("license");
        keysUri = form.getParcelable("keys");
        buildPkgImportUi(form.getString("zrif", ""));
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

    private void addUpdateButton(LinearLayout col) {
        if (!CHECK_RELEASE_UPDATES) return;
        updateButton = actionButton(col, "Check for updates", false, this::onUpdateClick);
        renderUpdateButton();
    }

    private void renderUpdateButton() {
        if (updateButton == null) return;
        updateButton.setText(downloadingUpdate ? "Downloading update…"
                : checkingRelease ? "Checking for updates…"
                : preparedUpdate != null ? "Install update " + availableUpdate.version()
                : availableUpdate != null ? "Update to " + availableUpdate.version() : "Check for updates");
        updateButton.setEnabled(!downloadingUpdate && !checkingRelease);
    }

    private void refreshUpdateUi() {
        renderUpdateButton();
        if (updateButton == null || !updateButton.isAttachedToWindow() || updateBlocked()) return;
        if (updateNotice != null) {
            Toast.makeText(this, updateNotice, Toast.LENGTH_LONG).show();
            updateNotice = null;
        }
        if (showCheckResult && !checkingRelease && availableUpdate != null) {
            showCheckResult = false;
            promptUpdate();
        }
    }

    private boolean updateBlocked() {
        return isLauncherBusy();
    }

    private void onUpdateClick() {
        if (updateBlocked()) {
            showMessage("App is busy", "Wait for the current operation to finish before updating.");
        } else if (preparedUpdate != null) {
            installUpdate();
        } else if (availableUpdate != null) {
            showCheckResult = false;
            promptUpdate();
        } else {
            checkForRelease(true);
        }
    }

    private void promptUpdate() {
        BootstrapReleaseCheck.Update update = availableUpdate;
        new AlertDialog.Builder(this).setTitle("Update to " + update.version() + "?")
                .setMessage("Download the update and confirm installation in Android. Your game data, saves, and settings stay in place. If your compiled build is no longer compatible, the launcher will ask you to prepare it again.")
                .setPositiveButton("Download", (d, w) -> downloadUpdate(update))
                .setNeutralButton("Release notes", (d, w) -> {
                    try {
                        startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse(update.releaseUrl())));
                    } catch (ActivityNotFoundException e) {
                        showMessage("Release notes", update.releaseUrl());
                    }
                })
                .setNegativeButton("Not now", null).show();
    }

    private void downloadUpdate(BootstrapReleaseCheck.Update update) {
        if (downloadingUpdate || checkingRelease) return;
        downloadingUpdate = true;
        renderUpdateButton();
        Context context = getApplicationContext();
        new Thread(() -> {
            try {
                File apk = BootstrapUpdate.download(context, update);
                UPDATE_MAIN.post(() -> finishUpdateDownload(apk, "Download complete. Select Install update to continue."));
            } catch (IOException | SecurityException e) {
                UPDATE_MAIN.post(() -> finishUpdateDownload(null,
                        "Update download failed: " + e.getMessage() + ". Check for updates to try again."));
            }
        }, "gr-update-download").start();
    }

    private static void finishUpdateDownload(File apk, String message) {
        downloadingUpdate = false;
        preparedUpdate = apk;
        if (apk == null) {
            availableUpdate = null;
            showCheckResult = false;
        }
        updateNotice = message;
        refreshCurrentUpdateUi();
    }

    private void installUpdate() {
        if (!preparedUpdate.isFile()) {
            preparedUpdate = null;
            renderUpdateButton();
            showMessage("Update not found", "Android cleared the download. Download it again to continue.");
            return;
        }
        try {
            if (!getPackageManager().canRequestPackageInstalls()) {
                new AlertDialog.Builder(this).setTitle("Allow app updates")
                        .setMessage("Allow Gravity Rush to install apps in Android Settings. Return here and select Install update again.")
                        .setPositiveButton("Open Android Settings", (d, w) -> {
                            try {
                                startActivity(new Intent(android.provider.Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                                        Uri.fromParts("package", getPackageName(), null)));
                            } catch (ActivityNotFoundException | SecurityException e) {
                                showMessage("Installation blocked", "Android does not allow installation from this app.");
                            }
                        })
                        .setNegativeButton("Cancel", null).show();
                return;
            }
            Uri apk = androidx.core.content.FileProvider.getUriForFile(this, getPackageName() + ".fileprovider", preparedUpdate);
            Intent install = new Intent(Intent.ACTION_VIEW)
                    .setDataAndType(apk, "application/vnd.android.package-archive")
                    .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
            startActivity(install);
        } catch (ActivityNotFoundException | IllegalArgumentException | SecurityException e) {
            showMessage("Could not open installer", "Install the APK manually from the GitHub release.");
        }
    }

    private LinearLayout column() {
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        return col;
    }

    private void hint(LinearLayout col, String text) {
        TextView note = label(text, 13, 0xFFA0AEC0);
        note.setPadding(0, dp(4), 0, dp(12));
        col.addView(note);
    }

    private LinearLayout settingsPanel(LinearLayout parent) {
        LinearLayout panel = column();
        panel.setPadding(dp(8), 0, dp(8), dp(24));
        parent.addView(panel);
        return panel;
    }

    private void addSettingsNavigation(LinearLayout root, ScrollView scroll, LinearLayout pages) {
        RadioGroup navigation = new RadioGroup(this);
        navigation.setOrientation(RadioGroup.HORIZONTAL);
        String[] titles = {"Graphics", "Controls", "Saves & data", "App & help"};
        int[] ids = new int[titles.length];
        ColorStateList text = new ColorStateList(new int[][] {new int[] {android.R.attr.state_checked}, new int[] {}},
                new int[] {0xFF101820, Color.WHITE});
        ColorStateList surface = new ColorStateList(new int[][] {new int[] {android.R.attr.state_checked}, new int[] {}},
                new int[] {0xFF70CFC3, 0xFF1C2B38});
        for (int n = 0; n < titles.length; n++) {
            RadioButton tab = radio(titles[n], n);
            ids[n] = tab.getId();
            tab.setButtonDrawable(null);
            tab.setTextColor(text);
            tab.setGravity(Gravity.CENTER);
            tab.setMinHeight(dp(48));
            tab.setPadding(dp(4), dp(8), dp(4), dp(8));
            GradientDrawable background = new GradientDrawable();
            background.setCornerRadius(dp(8));
            background.setColor(surface);
            tab.setBackground(background);
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1);
            lp.setMargins(dp(2), 0, dp(2), 0);
            navigation.addView(tab, lp);
            pages.getChildAt(n).setVisibility(n == settingsPage ? View.VISIBLE : View.GONE);
        }
        navigation.check(ids[settingsPage]);
        navigation.setOnCheckedChangeListener((group, id) -> {
            for (int n = 0; n < ids.length; n++) {
                boolean selected = ids[n] == id;
                pages.getChildAt(n).setVisibility(selected ? View.VISIBLE : View.GONE);
                if (selected) settingsPage = n;
            }
            scroll.scrollTo(0, 0);
        });
        root.addView(navigation);
    }

    private Button actionButton(LinearLayout parent, String text, boolean primary, Runnable action) {
        Button button = new Button(this);
        button.setText(text);
        button.setAllCaps(false);
        button.setMinHeight(dp(48));
        button.setTextColor(primary ? 0xFF101820 : Color.WHITE);
        button.setBackgroundTintList(ColorStateList.valueOf(primary ? 0xFF70CFC3 : 0xFF26394A));
        if (action != null) button.setOnClickListener(v -> action.run());
        parent.addView(button, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        return button;
    }

    private LinearLayout card(LinearLayout parent) {
        LinearLayout content = column();
        content.setPadding(dp(16), dp(4), dp(16), dp(12));
        GradientDrawable surface = new GradientDrawable();
        surface.setColor(0xFF1C2B38);
        surface.setCornerRadius(dp(12));
        content.setBackground(surface);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.setMargins(0, dp(12), 0, 0);
        parent.addView(content, lp);
        return content;
    }

    private LinearLayout expandableCard(LinearLayout parent, String title) {
        return expandableCard(parent, title, false);
    }

    private LinearLayout expandableCard(LinearLayout parent, String title, boolean expanded) {
        LinearLayout container = card(parent);
        return disclosureBody(container, actionButton(container, title, false, null), expanded);
    }

    private LinearLayout disclosureBody(LinearLayout container, Button toggle, boolean expanded) {
        LinearLayout content = column();
        container.addView(content);
        toggle.setCompoundDrawableTintList(ColorStateList.valueOf(Color.WHITE));
        setExpanded(toggle, content, expanded);
        toggle.setOnClickListener(v -> setExpanded(toggle, content, content.getVisibility() != View.VISIBLE));
        return content;
    }

    private static void setExpanded(Button toggle, LinearLayout content, boolean expanded) {
        content.setVisibility(expanded ? View.VISIBLE : View.GONE);
        toggle.setCompoundDrawablesRelativeWithIntrinsicBounds(
                0, 0, expanded ? android.R.drawable.arrow_up_float : android.R.drawable.arrow_down_float, 0);
        androidx.core.view.ViewCompat.setStateDescription(toggle, expanded ? "Expanded" : "Collapsed");
    }

    private void setupProgress(LinearLayout parent) {
        LinearLayout row = new LinearLayout(this);
        SetupPage[] pages = BuildConfig.GR_BOOTSTRAP ? SetupPage.values()
                : new SetupPage[] {SetupPage.GAME_FILES, SetupPage.READY};
        for (SetupPage page : pages) {
            String title = switch (page) {
                case GAME_FILES -> "Game files";
                case PREPARE_GAME -> "Prepare game";
                case READY -> "Ready";
            };
            TextView step = label(title, 13, page == setupPage ? 0xFF70CFC3 : 0xFFA0AEC0);
            step.setPadding(0, dp(8), 0, dp(12));
            step.setGravity(Gravity.CENTER);
            if (page == setupPage) step.setTypeface(null, android.graphics.Typeface.BOLD);
            row.addView(step, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));
        }
        parent.addView(row);
    }

    private boolean requiresSetup() {
        return !hasGameData() || !prefs.getBoolean(P_SETUP_COMPLETE, false);
    }

    private void afterGameImport() {
        if (requiresSetup()) showSetup();
        else buildUi();
    }

    private void showSetup() {
        if (!hasGameData()) {
            buildImportUi();
            return;
        }
        showSetup(!BuildConfig.GR_BOOTSTRAP || GameBuild.find(this, selectedFrameRate()) != null);
    }

    private void showSetup(boolean ready) {
        setupPage = ready ? SetupPage.READY : SetupPage.PREPARE_GAME;
        resetContentViews();
        LinearLayout root = column();
        root.setBackgroundColor(0xFF101820);
        root.setPadding(dp(24), dp(12), dp(24), dp(12));
        setupProgress(root);
        root.addView(label(ready ? "Ready to play" : "Prepare game", 26, Color.WHITE));
        ScrollView scroll = new ScrollView(this);
        LinearLayout body = column();
        scroll.addView(body);
        root.addView(scroll, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1));
        addDriverInstallStatus(root);
        addDiagnosticsButton(root);
        if (ready) {
            boolean customDrivers = GpuDrivers.supportsCustomDrivers(this);
            hint(body, customDrivers
                    ? "Play without importing a save or changing the GPU driver. Adjust graphics and controls later in Launcher settings."
                    : "Importing a save is optional. Adjust graphics and controls later in Launcher settings.");
            importSave = actionButton(card(body), "Import a save", false, this::showSaveImportOptions);
            if (customDrivers) {
                LinearLayout driver = card(body);
                readyDriverDisclosure = actionButton(driver, "GPU driver", false, null);
                addDriverSection(disclosureBody(driver, readyDriverDisclosure, false));
            }
            play = actionButton(root, "Play", true, this::playFromSetup);
            chooseSave = actionButton(root, "Choose a save", false, () -> chooseInstalledSave(true));
        } else {
            boolean setupComplete = prefs.getBoolean(P_SETUP_COMPLETE, false);
            if (setupComplete) {
                hint(body, "No compatible compiled build is ready for this app version. Build it again or import a compatible ZIP. Your game files, saves, and settings stay in place.");
            }
            LinearLayout local = card(body);
            hint(local, "Prepare any missing game code or shaders offline. This can take several minutes.");
            buildOnDevice = actionButton(local, "Build on this device", true, () -> chooseLocalBuild(false));
            if (BuildConfig.GR_BOOTSTRAP_SUPPORTS_COMPILE_JOBS && GameBuild.needsGame(this)) {
                fasterBuildOnDevice = actionButton(local, "Faster build (4 workers)", false,
                        this::confirmFasterBuild);
            }
            LinearLayout transfer = card(body);
            hint(transfer, "Import a compatible compiled build to skip building on this device.");
            importCompiledBuild = actionButton(transfer, "Import compiled build ZIP", false, this::confirmBuildImport);
            if (setupComplete) actionButton(body, "Launcher settings", false, this::buildUi);
        }
        refreshBuildTransferButtons();
        setContentView(root);
    }

    private void playFromSetup() {
        startGame(-1, true);
    }

    private void addFrameRateSettings(LinearLayout col) {
        col.addView(section("Frame rate"));
        hint(col, "30 fps is the original timing. 60 fps is smoother but needs more performance.");
        RadioGroup rate = new RadioGroup(this);
        rate.setOrientation(RadioGroup.VERTICAL);
        RadioButton r30 = radio("30 fps · Original", 30);
        RadioButton r60 = optionalRate("60 fps · Patched", 60);
        RadioButton r120 = optionalRate("120 fps · Experimental", 120);
        rate.addView(r30);
        rate.addView(r60);
        if (hasFrameRate(120)) rate.addView(r120);
        int rcur = selectedFrameRate();
        rate.check(rcur == 120 ? r120.getId() : rcur == 60 ? r60.getId() : r30.getId());
        rate.setOnCheckedChangeListener((g, id) -> prefs.edit().putInt(P_RATE, id == r120.getId() ? 120 : id == r60.getId() ? 60 : 30).apply());
        col.addView(rate);
    }

    private void addResolutionSettings(LinearLayout col) {
        col.addView(section("Internal resolution"));
        hint(col, "Lower this first if the game is slow. Higher resolutions make 3D graphics sharper.");
        RadioGroup res = new RadioGroup(this);
        res.setOrientation(RadioGroup.VERTICAL);
        float cur = prefs.getFloat(P_SCALE, 2.0f);
        final int[] ids = new int[SCALES.length];
        for (int i = 0; i < SCALES.length; i++) {
            RadioButton rb = radio(SCALE_NAMES[i], i);
            ids[i] = rb.getId();
            res.addView(rb);
            if (Math.abs(SCALES[i] - cur) < 0.01f) res.check(rb.getId());
        }
        res.setOnCheckedChangeListener((g, id) -> {
            for (int i = 0; i < ids.length; i++) {
                if (ids[i] == id) prefs.edit().putFloat(P_SCALE, SCALES[i]).apply();
            }
        });
        col.addView(res);
    }

    private void addAnisotropySettings(LinearLayout col) {
        col.addView(section("Anisotropic filtering"));
        hint(col, "Sharpens textures viewed at an angle. Higher settings may reduce performance. If the game is running, quit and relaunch to apply changes.");
        RadioGroup choices = new RadioGroup(this);
        choices.setOrientation(RadioGroup.VERTICAL);
        int current = prefs.getInt(P_ANISOTROPY, 0);
        int[] levels = {0, 2, 4, 8, 16};
        for (int level : levels) {
            RadioButton choice = radio(level == 0 ? "Off" : level + "×", level);
            choice.setOnClickListener(v -> prefs.edit().putInt(P_ANISOTROPY, level).apply());
            choices.addView(choice);
            if (current == level) choices.check(choice.getId());
        }
        col.addView(choices);
    }

    private void addTouchSettings(LinearLayout col) {
        col.addView(section("On-screen touch controls"));
        RadioGroup tc = new RadioGroup(this);
        tc.setOrientation(RadioGroup.VERTICAL);
        RadioButton tcAuto = radio("Automatic · Only without a gamepad", 0), tcOn = radio("Always visible", 1), tcOff = radio("Hidden", 2);
        tc.addView(tcAuto);
        tc.addView(tcOn);
        tc.addView(tcOff);
        String tcv = prefs.getString(P_TOUCH, "auto");
        tc.check(tcv.equals("on") ? tcOn.getId() : (tcv.equals("off") ? tcOff.getId() : tcAuto.getId()));
        tc.setOnCheckedChangeListener((g, id) -> prefs.edit().putString(P_TOUCH, id == tcOn.getId() ? "on" : (id == tcOff.getId() ? "off" : "auto")).apply());
        col.addView(tc);
        hint(col, "Hiding touch controls also hides the in-game cog. Press Back to open the menu.");
    }

    private void buildUi() {
        resetContentViews();
        setupPage = null;
        final int fg = Color.WHITE, dim = 0xFFA0AEC0;
        LinearLayout root = column();
        root.setBackgroundColor(0xFF101820);
        root.setPadding(dp(16), dp(12), dp(16), 0);
        LinearLayout header = new LinearLayout(this);
        header.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout title = column();
        title.addView(label("Gravity Rush", 24, fg));
        hint(title, "Settings save automatically. Applied on your next Play.");
        header.addView(title, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1));

        play = new Button(this);
        play.setText("Play");
        play.setTextSize(TypedValue.COMPLEX_UNIT_SP, 20);
        play.setAllCaps(false);
        play.setOnClickListener(v -> startGame());
        LinearLayout.LayoutParams playSize = new LinearLayout.LayoutParams(dp(132), dp(56));
        playSize.leftMargin = dp(12);
        header.addView(play, playSize);
        root.addView(header);
        chooseSave = actionButton(root, "Choose a save", false, () -> chooseInstalledSave(false));
        addDiagnosticsButton(root);
        addDriverInstallStatus(root);
        ScrollView sv = new ScrollView(this);
        sv.setFillViewport(true);
        LinearLayout pages = column();
        sv.addView(pages);
        LinearLayout col = settingsPanel(pages);

        addFrameRateSettings(card(col));
        addResolutionSettings(card(col));
        addAnisotropySettings(card(col));
        LinearLayout bloom = card(col);
        bloomToggle = new Switch(this);
        bloomToggle.setText("Bloom optimization");
        bloomToggle.setTextColor(Color.WHITE);
        bloomToggle.setChecked(BloomOptimization.read(this));
        bloomToggle.setOnClickListener(v -> {
            if (!BloomOptimization.write(this, bloomToggle.isChecked())) {
                bloomToggle.setChecked(BloomOptimization.read(this));
                Toast.makeText(this, "Could not save bloom optimization", Toast.LENGTH_SHORT).show();
            }
        });
        bloom.addView(bloomToggle);
        hint(bloom, "Reuses unchanged bloom textures to reduce GPU copies. Applies on your next Play.");
        LinearLayout startup = card(col);
        startup.addView(section("Startup"));
        startup.addView(toggle("Skip startup screens", P_SKIP_STARTUP_SPLASHES, false));
        hint(startup, "Skips the health warning and studio logos. The apple scene still plays.");
        LinearLayout display = expandableCard(col, "Advanced display options");
        addAspectSettings(display);
        if (GpuDrivers.supportsCustomDrivers(this)) {
            display.addView(section("GPU driver"));
            driverStatus = label("", 14, fg);
            display.addView(driverStatus);
            addDriverSection(display);
            display.addView(toggle("Turnip flicker workaround", P_TURNIP_FLUSH_ALL, false));
            hint(display, "Use only if textures flicker with a custom Turnip driver. It can lower FPS. "
                    + "Relaunch the game after changing it.");
        }

        // --- controls
        col = settingsPanel(pages);
        addTouchSettings(card(col));
        LinearLayout gamepad = card(col);
        gamepad.addView(section("Gamepad"));
        gamepad.addView(toggle("Use L2 / R2 shortcuts", P_PS4, true));
        hint(gamepad, "L2 + R2: Gravity Slide. R2: dodge. L1 / R1 remain Vita L / R.");
        final TextView stickLabel = label("", 14, fg);
        SeekBar stick = new SeekBar(this);
        stick.setMax(100);   // 1.00x .. 2.00x
        int sv100 = prefs.getInt(P_STICK, 140);
        stick.setProgress(Math.max(0, Math.min(100, sv100 - 100)));
        stickLabel.setText(String.format(Locale.US, "Left stick sensitivity: %.2fx", stick.getProgress() / 100f + 1f));
        stick.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar s, int p, boolean user) {
                stickLabel.setText(String.format(Locale.US, "Left stick sensitivity: %.2fx", p / 100f + 1f));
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
        gamepad.addView(stickLabel);
        gamepad.addView(stick);

        col = expandableCard(col, "Gravity Slide steering");
        hint(col, "These map the left stick to tilt and touch gestures while sliding. Set either to 0 to turn it off.");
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

        col = settingsPanel(pages);
        LinearLayout data = col;
        col = card(data);
        col.addView(section("Saves"));
        hint(col, "Import a Vita, Vita3K, Vita3K+, or Gravity Rush Recomp save. Your current save is backed up before replacement.");

        importSave = actionButton(col, "Import a save", false, this::showSaveImportOptions);
        exportSave = actionButton(col, "Export save as ZIP", false, () -> {
            if (isLauncherBusy()) return;
            Intent i = new Intent(Intent.ACTION_CREATE_DOCUMENT);
            i.addCategory(Intent.CATEGORY_OPENABLE);
            i.setType("application/zip");
            i.putExtra(Intent.EXTRA_TITLE, "gravity_rush_save.zip");
            startActivityForResult(i, REQ_SAVE_OUT);
        });

        if (BuildConfig.GR_BOOTSTRAP) {
            col = card(data);
            col.addView(section("Compiled build"));
            hint(col, "Moves compiled game code and shaders; game data and saves are separate; device GPU drivers are not copied.");
            importCompiledBuild = actionButton(col, "Import compiled build ZIP", false, this::confirmBuildImport);
            exportCompiledBuild = actionButton(col, "Export compiled build ZIP", false, () -> pickBuildTransfer(true));
        }

        col = card(data);
        col.addView(section("Installed game"));
        if (BuildConfig.GR_BOOTSTRAP) {
            hint(col, "Game files are installed. You can remove the original ZIP or PKG from Downloads.");
            if (vitaKeyCache().isFile()) {
                Button clearKeys = new Button(this);
                clearKeys.setText("Clear cached Vita keys");
                clearKeys.setAllCaps(false);
                clearKeys.setOnClickListener(v -> {
                    if (isLauncherBusy()) return;
                    if (vitaKeyCache().delete()) {
                        ((ViewGroup) clearKeys.getParent()).removeView(clearKeys);
                    } else {
                        showMessage("Could not clear cached Vita keys", "Try again after restarting the app.");
                    }
                });
                col.addView(clearKeys);
            }
        } else {
            hint(col, "Game files are installed. You can remove the original PKG from Downloads.");
            Button reimport = new Button(this);
            reimport.setText("Re-import from .pkg");
            reimport.setAllCaps(false);
            reimport.setOnClickListener(v -> { if (!isLauncherBusy()) buildImportUi(); });
            col.addView(reimport);
        }
        Button del = new Button(this);
        del.setText("Remove installed game files");
        del.setAllCaps(false);
        del.setTextColor(0xFFFFB4AB);
        del.setOnClickListener(v -> {
            if (isLauncherBusy()) return;
            new AlertDialog.Builder(this)
                .setTitle("Delete game data?")
                .setMessage(BuildConfig.GR_BOOTSTRAP
                        ? "Removes the imported dump. Your saves and compiled game cache stay."
                        : "Removes the imported game files. Your save data stays. You will need the .pkg and license again to play.")
                .setPositiveButton("Delete", (d, w) -> removeGameFiles())
                .setNegativeButton("Cancel", null).show();
        });
        col.addView(del);
        hint(col, "Keeps your saves" + (BuildConfig.GR_BOOTSTRAP ? " and compiled game cache." : "."));

        col = settingsPanel(pages);
        LinearLayout app = col;
        addGameLanguageSettings(card(app));
        if (CHECK_RELEASE_UPDATES) {
            LinearLayout updates = card(app);
            updates.addView(section("Updates"));
            addUpdateButton(updates);
        }
        col = card(app);
        col.addView(section("Startup"));
        col.addView(toggle("Go straight to the game", P_SKIP, false));
        hint(col, "Skip this screen on startup. Open the in-game menu with Back or the cog and choose "
                + getString(R.string.menu_settings) + " to return.");
        actionButton(col, "Run setup guide", false, () -> {
            if (isLauncherBusy()) return;
            prefs.edit().putBoolean(P_SETUP_COMPLETE, false).apply();
            showSetup();
        });
        addDiagnosticsSettings(expandableCard(app, "Diagnostics"));

        addSettingsNavigation(root, sv, pages);
        refreshBuildTransferButtons();
        root.addView(sv, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1));
        setContentView(root);
    }

    // Localizations selected by the Americas startup branch of PCSA00011.
    private enum GameLanguage {
        DEVICE(-1, "Device language"),
        ENGLISH(1, "English (US)"),
        FRENCH(2, "Français"),
        SPANISH(3, "Español"),
        PORTUGUESE_BR(17, "Português (Brasil)");

        final int vitaId;
        final String label;

        GameLanguage(int vitaId, String label) {
            this.vitaId = vitaId;
            this.label = label;
        }
    }

    private GameLanguage selectedGameLanguage() {
        int saved = prefs.getInt(P_GAME_LANGUAGE, GameLanguage.DEVICE.vitaId);
        for (GameLanguage language : GameLanguage.values()) {
            if (language.vitaId == saved) return language;
        }
        return GameLanguage.DEVICE;
    }

    private void addGameLanguageSettings(LinearLayout col) {
        col.addView(section("Game language"));
        hint(col, "Applies on the next Play. Changes the game's language, not the launcher.");
        Button button = actionButton(col, selectedGameLanguage().label, false, null);
        button.setOnClickListener(v -> {
            GameLanguage[] options = GameLanguage.values();
            String[] labels = new String[options.length];
            for (GameLanguage option : options) labels[option.ordinal()] = option.label;
            new AlertDialog.Builder(this)
                    .setTitle("Game language")
                    .setSingleChoiceItems(labels, selectedGameLanguage().ordinal(), (dialog, which) -> {
                        GameLanguage next = options[which];
                        prefs.edit().putInt(P_GAME_LANGUAGE, next.vitaId).apply();
                        button.setText(next.label);
                        dialog.dismiss();
                    })
                    .setNegativeButton(R.string.menu_cancel, null)
                    .show();
        });
    }

    private void addDiagnosticsButton(LinearLayout parent) {
        actionButton(parent, GameDiagnostics.TITLE, false, this::openDiagnostics);
    }

    private void dismissDiagnostics() {
        diagnosticRequest = null;
        if (diagnosticDialog != null) {
            diagnosticDialog.dismiss();
            diagnosticDialog = null;
        }
    }

    private boolean diagnosticsActive(Object request) {
        return diagnosticRequest == request && currentLauncher.get() == this && !isFinishing() && !isDestroyed();
    }

    private void openDiagnostics() {
        if (diagnosticWorker != null || currentLauncher.get() != this || isFinishing() || isDestroyed()) return;
        Object request = new Object();
        diagnosticRequest = diagnosticWorker = request;
        Context context = getApplicationContext();
        Path root = new File(filesDir).toPath();
        new Thread(() -> {
            List<GameDiagnostics.Choice> choices = GameDiagnostics.discover(context, root);
            UPDATE_MAIN.post(() -> {
                diagnosticWorker = null;
                if (!diagnosticsActive(request)) return;
                if (choices.isEmpty()) {
                    diagnosticRequest = null;
                    showMessage(GameDiagnostics.TITLE, "No game diagnostics available yet.");
                } else {
                    showDiagnostics(request, choices);
                }
            });
        }, "DiagnosticDiscovery").start();
    }

    private ListView setDialogChoices(AlertDialog.Builder builder, View details, String[] rows) {
        Context context = builder.getContext();
        ListView list = new ListView(context);
        list.setChoiceMode(ListView.CHOICE_MODE_SINGLE);
        list.setAdapter(new ArrayAdapter<>(context, android.R.layout.simple_list_item_single_choice, rows));
        list.setScrollIndicators(View.SCROLL_INDICATOR_TOP | View.SCROLL_INDICATOR_BOTTOM);

        // A single content panel leaves room for the native dialog buttons.
        LinearLayout content = new LinearLayout(context);
        content.setOrientation(LinearLayout.VERTICAL);
        content.addView(details, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        content.addView(list, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        builder.setView(content);
        return list;
    }

    private void showDiagnostics(Object request, List<GameDiagnostics.Choice> choices) {
        LinearLayout details = column();
        details.setPadding(dp(24), dp(8), dp(24), 0);
        details.addView(label("Shared diagnostics may contain local paths and, if included, an Android system trace.",
                14, 0xFFA0AEC0));
        AlertDialog.Builder builder = new AlertDialog.Builder(this).setTitle(GameDiagnostics.TITLE)
                .setNegativeButton("Cancel", null)
                .setPositiveButton("Share", null);
        CheckBox trace = new CheckBox(builder.getContext());
        trace.setText("Include Android system trace");
        trace.setVisibility(View.GONE);
        details.addView(trace);
        String[] rows = choices.stream().map(GameDiagnostics.Choice::label).toArray(String[]::new);
        ListView list = setDialogChoices(builder, details, rows);
        AlertDialog dialog = builder.create();
        diagnosticDialog = dialog;
        dialog.setOnDismissListener(d -> {
            if (diagnosticDialog == dialog) {
                diagnosticDialog = null;
                diagnosticRequest = null;
            }
        });
        dialog.show();
        Button share = dialog.getButton(AlertDialog.BUTTON_POSITIVE);
        share.setEnabled(false);
        list.setOnItemClickListener((parent, view, which, id) -> {
            trace.setChecked(false);
            trace.setVisibility(choices.get(which).canIncludeTrace() ? View.VISIBLE : View.GONE);
            share.setEnabled(true);
        });
        share.setOnClickListener(v -> {
            int which = list.getCheckedItemPosition();
            if (which < 0 || diagnosticWorker != null || !diagnosticsActive(request)) return;
            diagnosticDialog = null;
            dialog.dismiss();
            shareDiagnostics(request, choices.get(which), trace.isChecked());
        });
    }

    private void shareDiagnostics(Object request, GameDiagnostics.Choice choice, boolean includeTrace) {
        diagnosticWorker = request;
        Path cache = getCacheDir().toPath();
        new Thread(() -> {
            Path archive = null;
            String error = null;
            try {
                archive = choice.archive(cache, includeTrace);
            } catch (IOException | SecurityException e) {
                android.util.Log.w("GravityPort", "Could not prepare game diagnostics", e);
                error = "Game logs changed. Open diagnostics again.".equals(e.getMessage())
                        ? e.getMessage() : "Could not read or package the selected diagnostics.";
            }
            Path result = archive;
            String failure = error;
            UPDATE_MAIN.post(() -> {
                diagnosticWorker = null;
                if (!diagnosticsActive(request)) return;
                diagnosticRequest = null;
                if (failure != null) {
                    showMessage(GameDiagnostics.TITLE, failure);
                    return;
                }
                Uri uri = androidx.core.content.FileProvider.getUriForFile(
                        this, getPackageName() + ".fileprovider", result.toFile());
                Intent send = new Intent(Intent.ACTION_SEND).setType("application/zip")
                        .putExtra(Intent.EXTRA_STREAM, uri)
                        .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                send.setClipData(ClipData.newRawUri(GameDiagnostics.TITLE, uri));
                try {
                    if (send.resolveActivity(getPackageManager()) == null) throw new ActivityNotFoundException();
                    startActivity(Intent.createChooser(send, GameDiagnostics.TITLE));
                } catch (ActivityNotFoundException e) {
                    showMessage(GameDiagnostics.TITLE, "No app can share the diagnostics ZIP.");
                }
            });
        }, "DiagnosticArchive").start();
    }

    private void addDiagnosticsSettings(LinearLayout diagnostics) {
        Button overlay = actionButton(diagnostics,
                getString(R.string.menu_performance, PerformanceOverlay.read(prefs).label(this)), false, null);
        overlay.setOnClickListener(v -> PerformanceOverlay.choose(this, prefs, mode ->
                overlay.setText(getString(R.string.menu_performance, mode.label(this)))));
        hint(diagnostics, "Shows stats on screen. Minimal shows FPS only. Change it live from the in-game menu.");

        if (BuildConfig.GR_MALI_DIAGNOSTIC) {
            Button capture = actionButton(diagnostics,
                    getString(R.string.mali_capture_selection, PerformanceCapture.read(prefs).label(this)), false, null);
            capture.setOnClickListener(v -> PerformanceCapture.choose(this, prefs, mode ->
                    capture.setText(getString(R.string.mali_capture_selection, mode.label(this)))));
            hint(diagnostics, "Off never records. Follow overlay records in Medium or Full. Other modes also work with the overlay hidden. Applies next launch.");
        } else {
            hint(diagnostics, "Medium and Full record a CSV.");
        }
        hint(diagnostics, "Export the current log or recorded CSVs from the in-game menu. Use Share game diagnostics in the launcher for recent game logs and available Android exit details.");

        boolean advancedActive = prefs.getBoolean(P_PERF, false)
                || (BuildConfig.GR_MALI_DIAGNOSTIC && (prefs.getBoolean(P_MALI_EXTRA_COUNTERS, false)
                        || rendererExperiment() != RendererExperiment.DEFAULT));
        LinearLayout advanced = disclosureBody(diagnostics,
                actionButton(diagnostics, "Advanced troubleshooting", false, null), advancedActive);
        hint(advanced, "Leave these at their defaults for normal play and timing comparisons.");
        if (BuildConfig.GR_MALI_DIAGNOSTIC) {
            Button experiment = actionButton(advanced,
                    "Renderer experiment: " + rendererExperiment().label, false, null);
            experiment.setOnClickListener(v -> chooseRendererExperiment(experiment));
            advanced.addView(toggle("Extra renderer counters (restart)", P_MALI_EXTRA_COUNTERS, false));
        }
        advanced.addView(toggle("Detailed performance logging", P_PERF, false));
    }

    private void removeGameFiles() {
        if (isFinishing() || isLauncherBusy()) return;
        GameRemovalOperation op = new GameRemovalOperation();
        activeGameRemoval = op;
        showGameRemovalUi(op);
        String root = filesDir;
        new Thread(() -> {
            String error = null;
            try {
                if (BuildConfig.GR_BOOTSTRAP) {
                    DecryptedDump.remove(new File(root, DecryptedDump.DIRECTORY).toPath());
                } else {
                    GameImporter.deleteGame(root);
                }
            } catch (IOException | java.io.UncheckedIOException | SecurityException e) {
                error = errorMessage(e);
            }
            WorkResult result = new WorkResult(error == null, error);
            UPDATE_MAIN.post(() -> {
                op.result = result;
                notifyPendingWork();
            });
        }, "gr-game-removal").start();
    }

    private void showGameRemovalUi(GameRemovalOperation op) {
        buildProgressUi(op, "Removing game files…", null, false);
        progressBar.setIndeterminate(true);
    }

    private void finishGameRemoval(GameRemovalOperation op) {
        activeGameRemoval = null;
        if (op.result.success()) {
            buildImportUi();
        } else {
            afterGameImport();
            showMessage("Could not delete game data", op.result.error());
        }
    }

    private void showSaveImportOptions() {
        if (isLauncherBusy()) return;
        new AlertDialog.Builder(this)
                .setTitle("Import save")
                .setMessage("Pick one Gravity Rush savedata folder (usually PCSA00011), or a ZIP of that folder or a port export. The first raw Vita import may download support files. Saves are never uploaded.")
                .setPositiveButton("Folder", (d, w) -> startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), REQ_SAVE_TREE))
                .setNeutralButton("Zip file", (d, w) -> openPicker(REQ_SAVE_ZIP))
                .setNegativeButton("Cancel", null).show();
    }

    private static String tiltText(int deg) {
        return deg == 0 ? "Stick-to-tilt: off" : String.format(Locale.US, "Stick-to-tilt: %d° at full stick", deg);
    }

    private static String steerText(int pct) {
        return pct == 0 ? "Stick-to-touch steering: off" : String.format(Locale.US, "Stick-to-touch steering: %d%% screen travel", pct);
    }

    private int nextId = 1000;

    // ------------------------------------------------------------------ aspect ratio (3D view; HUD and menus stay 16:9, scaled to fit when narrower)
    private static final String[] ASPECT_KEYS = {"native", "16:9", "21:9", "4:3", "custom"};
    private static final String[] ASPECT_NAMES = {
            "Fill screen · Match this device", "16:9 · Original Vita view", "21:9 · Ultrawide",
            "4:3 · Narrow view", "Custom"};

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
        hint(col, "Changes the 3D view. HUD and menus keep their original proportions.");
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
        custom.setHint("Width:height, e.g. 21:9, or a number from 1.0 to 3.0");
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
        TextView t = label(name, 18, 0xFF70CFC3);
        t.setAccessibilityHeading(true);
        t.setPadding(0, dp(16), 0, dp(4));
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

    private void addDriverSection(LinearLayout col) {
        hint(col, "Start with the system driver. Try a custom driver only for graphics or compatibility problems.");
        chooseDriver = actionButton(col, "Choose GPU driver", false, this::showDriverChooser);
        importDriver = actionButton(col, "Import driver ZIP", false, () -> openPicker(REQ_DRIVER_ZIP));
        fetchDriver = actionButton(col, "Download Turnip v27 R2", false, this::confirmTurnipFetch);
        refreshDriverSection();
    }

    private void refreshDriverSection() {
        if (driverStatus != null || readyDriverDisclosure != null) {
            GpuDrivers.Driver driver = selectedDriver();
            String selection = driver == null ? SYSTEM_DRIVER : driver.label();
            if (driverStatus != null) driverStatus.setText(selection);
            if (readyDriverDisclosure != null) readyDriverDisclosure.setText("GPU driver: " + selection);
        }
        if (driverInstallStatus != null) {
            driverInstallStatus.setVisibility(activeDriverInstall == null ? View.GONE : View.VISIBLE);
        }
        refreshBuildTransferButtons();
    }

    private void addDriverInstallStatus(LinearLayout root) {
        driverInstallStatus = label("Installing GPU driver…", 14, 0xFFA0AEC0);
        driverInstallStatus.setVisibility(activeDriverInstall == null ? View.GONE : View.VISIBLE);
        root.addView(driverInstallStatus);
    }

    private void showDriverChooser() {
        if (isLauncherBusy()) return;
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
        if (isLauncherBusy()) return;
        new AlertDialog.Builder(this).setTitle("Fetch Turnip v27 R2")
                .setMessage("Download StevenMXZ's Turnip v27 R2 from GitHub? The ZIP contains native GPU driver code that Gravity Rush will use on the next Play.")
                .setPositiveButton("Fetch", (dialog, which) -> installDriver(null))
                .setNegativeButton("Cancel", null).show();
    }

    private void installDriver(Uri source) {
        if (isLauncherBusy() || !GpuDrivers.supportsCustomDrivers(this)) return;
        Context context = getApplicationContext();
        DriverInstallOperation op = new DriverInstallOperation();
        activeDriverInstall = op;
        refreshDriverSection();
        new Thread(() -> {
            GpuDrivers.Driver driver = null;
            String error = null;
            try {
                if (source == null) {
                    driver = GpuDrivers.fetchTurnipR2(context);
                } else {
                    try (InputStream in = context.getContentResolver().openInputStream(source)) {
                        if (in == null) {
                            throw new IOException("The document provider could not open the ZIP.");
                        }
                        driver = GpuDrivers.install(context, in);
                    }
                }
            } catch (IOException | SecurityException e) {
                error = e.getMessage() == null ? e.getClass().getSimpleName() : e.getMessage();
            }
            GpuDrivers.Driver installed = driver;
            String message = error;
            UPDATE_MAIN.post(() -> {
                op.installed = installed;
                op.error = message;
                op.finished = true;
                notifyPendingWork();
            });
        }, "gr-driver-install").start();
    }

    @Override
    protected void onDestroy() {
        resetContentViews();
        if (activeBuildTransfer != null && activeBuildTransfer.launcher.get() == this) {
            activeBuildTransfer.launcher.clear();
        }
        super.onDestroy();
    }

    private enum RendererExperiment {
        DEFAULT("default", "Default", ""),
        UNBATCHED("unbatched", "Unbatched scene submits", "GXM_BATCH_SUBMIT=0\n"),
        FIFO("fifo", "FIFO present", "GXM_PRESENT_MODE=fifo\n"),
        VISIBLE("visible", "Force visibility results to visible", "GXM_VIS_FORCE=1\n"),
        DEPTH_COPY("depth_copy", "Copy depth textures", "GXM_DEPTH_COPY=1\n"),
        SYNC_PIPELINES("sync_pipelines", "Synchronous pipeline compilation", "GXM_ASYNC_PIPELINES=0\n"),
        FULL_RENDER_AREA("full_render_area", "Full render area", "GXM_RENDER_AREA=0\n"),
        NO_ADPF("no_adpf", "Disable ADPF", "GR_HINT=0\n");

        final String id, label, setting;

        RendererExperiment(String id, String label, String setting) {
            this.id = id;
            this.label = label;
            this.setting = setting;
        }
    }

    private RendererExperiment rendererExperiment() {
        String saved = prefs.getString(P_MALI_EXPERIMENT, "default");
        for (RendererExperiment experiment : RendererExperiment.values()) {
            if (experiment.id.equals(saved)) return experiment;
        }
        return RendererExperiment.DEFAULT;
    }

    private void chooseRendererExperiment(Button button) {
        RendererExperiment[] options = RendererExperiment.values();
        String[] labels = new String[options.length];
        for (RendererExperiment option : options) labels[option.ordinal()] = option.label;
        new AlertDialog.Builder(this)
                .setTitle("Renderer experiment (restart)")
                .setSingleChoiceItems(labels, rendererExperiment().ordinal(), (dialog, which) -> {
                    RendererExperiment next = options[which];
                    prefs.edit().putString(P_MALI_EXPERIMENT, next.id).apply();
                    button.setText("Renderer experiment: " + next.label);
                    dialog.dismiss();
                })
                .setNegativeButton(R.string.menu_cancel, null)
                .show();
    }

    private void writeSettingsFile(boolean customDriver) {
        File dir = getExternalFilesDir(null);
        if (dir == null) {
            return;
        }
        StringBuilder sb = new StringBuilder("# written by the launcher settings screen; gr_env.txt overrides these\n");
        sb.append(String.format(Locale.US, "GR_SCALE=%.2f\n", prefs.getFloat(P_SCALE, 2.0f)));
        sb.append("GXM_ANISOTROPY=").append(prefs.getInt(P_ANISOTROPY, 0)).append('\n');
        sb.append("GXM_REUSE_BLOOM_CROPS=").append(BloomOptimization.read(this) ? 1 : 0).append('\n');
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
        GameLanguage language = selectedGameLanguage();
        if (language != GameLanguage.DEVICE) {
            sb.append("GR_LANG=").append(language.vitaId).append('\n');
        }
        sb.append("GR_SKIP_STARTUP_SPLASHES=").append(prefs.getBoolean(P_SKIP_STARTUP_SPLASHES, false) ? 1 : 0).append('\n');
        if (customDriver && prefs.getBoolean(P_TURNIP_FLUSH_ALL, false)) {
            sb.append("TU_DEBUG=flushall\n");
        }
        if (prefs.getBoolean(P_PERF, false)) {
            sb.append("GXM_PROFILE=1\n");
        }
        if (BuildConfig.GR_MALI_DIAGNOSTIC) {
            sb.append(rendererExperiment().setting);
            if (prefs.getBoolean(P_MALI_EXTRA_COUNTERS, false)) sb.append("GXM_MALI_DIAG=1\n");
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
    private String filesDir;
    private Uri pkgUri;
    private Uri keysUri;
    private TextView keysLabel;
    private Uri licenseUri;
    private EditText zrifField;
    private TextView pkgLabel, licLabel;
    private Button startBtn;

    private void buildImportUi() {
        getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (!hasGameData() && prefs.getBoolean(P_SETUP_COMPLETE, false)) {
            prefs.edit().putBoolean(P_SETUP_COMPLETE, false).apply();
        }
        if (BuildConfig.GR_BOOTSTRAP) {
            buildDumpImportUi();
            return;
        }
        buildPkgImportUi();
    }

    private void buildPkgImportUi() {
        buildPkgImportUi(zrifField == null ? "" : zrifField.getText().toString());
    }

    private void buildPkgImportUi(String pastedZrif) {
        resetContentViews();
        final int fg = Color.WHITE, dim = 0xFFA0AEC0;
        setupPage = SetupPage.GAME_FILES;
        ScrollView sv = new ScrollView(this);
        sv.setBackgroundColor(0xFF101820);
        sv.setFillViewport(true);
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        col.setPadding(dp(24), dp(24), dp(24), dp(24));
        sv.addView(col, new ViewGroup.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        setupProgress(col);
        col.addView(label("Import a game package", 26, fg));
        addDiagnosticsButton(col);
        hint(col, "Choose the PKG and matching license from your legally owned PS Vita copy of Gravity Rush. Do not share either file.");
        actionButton(col, "Choose PKG", false, () -> openPicker(REQ_PKG));
        pkgLabel = label(pkgUri == null ? "No PKG selected" : "Selected: " + displayName(pkgUri), 13, dim);
        col.addView(pkgLabel);
        actionButton(col, "Choose license file", false, () -> openPicker(REQ_LIC));
        licLabel = label(licenseUri == null ? "No license file selected" : "License file: " + displayName(licenseUri), 13, dim);
        col.addView(licLabel);

        LinearLayout other = expandableCard(col, "Other import options", keysUri != null || !pastedZrif.trim().isEmpty());
        hint(other, "Paste zRIF text instead of choosing a work.bin or .rif file.");
        zrifField = new EditText(this);
        zrifField.setHint("zRIF text · Leave blank if using a license file");
        zrifField.setTextColor(fg);
        zrifField.setHintTextColor(dim);
        zrifField.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        zrifField.setMinLines(2);
        zrifField.setMaxLines(4);
        zrifField.setText(pastedZrif);
        other.addView(zrifField);
        actionButton(other, "Paste zRIF", false, () -> {
            ClipboardManager cm = (ClipboardManager) getSystemService(CLIPBOARD_SERVICE);
            if (cm != null && cm.hasPrimaryClip() && cm.getPrimaryClip().getItemCount() > 0) {
                CharSequence t = cm.getPrimaryClip().getItemAt(0).coerceToText(this);
                zrifField.setText(t == null ? "" : t.toString().trim());
            }
        });
        if (BuildConfig.GR_BOOTSTRAP) {
            hint(other, "Choose a local .grkeys bundle to decrypt the package without downloading support.");
            actionButton(other, "Choose Vita key bundle", false, () -> openPicker(REQ_VITA_KEYS));
            keysLabel = label(keysUri != null ? "Selected: " + displayName(keysUri)
                    : vitaKeyCache().isFile() ? "Cached keys ready" : "No local keys", 13, dim);
            other.addView(keysLabel);
            if (vitaKeyCache().isFile()) {
                actionButton(other, "Refresh Vita3K support and import", false, () -> startImport(true));
            }
            hint(col, "Vita3K support downloads files needed to decrypt your PKG. It does not download the game or install Vita3K.");
        }
        startBtn = actionButton(col, "Import game", true, () -> startImport(needsVitaSupport()));
        refreshImportAction();
        if (BuildConfig.GR_BOOTSTRAP || GameImporter.isComplete(filesDir)) {
            Button back = new Button(this);
            back.setText(BuildConfig.GR_BOOTSTRAP ? "Choose another import method" : "Back to settings");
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
        addUpdateButton(col);
        setContentView(sv);
    }

    private boolean needsVitaSupport() {
        return BuildConfig.GR_BOOTSTRAP && keysUri == null && !vitaKeyCache().isFile();
    }

    private void refreshImportAction() {
        if (startBtn != null) {
            startBtn.setText(needsVitaSupport() ? "Download Vita3K support and import" : "Import game");
        }
    }

    private void openPicker(int req) {
        if (isLauncherBusy()) return;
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
        if ((req == REQ_BUILD_IN || req == REQ_BUILD_OUT) && BuildConfig.GR_BOOTSTRAP) {
            startBuildTransfer(u, req == REQ_BUILD_OUT);
            return;
        }
        if (req == REQ_DECRYPTED_ZIP && BuildConfig.GR_BOOTSTRAP) {
            importDump(u);
            return;
        }
        if (req == REQ_VITA_KEYS && BuildConfig.GR_BOOTSTRAP) {
            keysUri = u;
            if (keysLabel != null) keysLabel.setText("Selected: " + displayName(u));
            refreshImportAction();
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

    private void runSaveTransfer(int req, Uri uri) {
        if (isLauncherBusy()) return;
        Context context = getApplicationContext();
        File dir = new File(filesDir);
        SaveTransferOperation op = new SaveTransferOperation(req == REQ_SAVE_OUT);
        activeSaveTransfer = op;
        refreshBuildTransferButtons();
        new Thread(() -> {
            File tmp = null;
            SaveTransfer.PreparedSave prepared = null;
            try {
                if (op.exporting) {
                    finishSaveTransfer(op, true, SaveTransfer.exportSave(context.getContentResolver(), dir, uri));
                    return;
                }
                SaveTransfer.RawDecoder decoder = (src, dst, plaintextSlots, cancelled) ->
                        VitaRawSave.decode(src, dst, plaintextSlots, context, cancelled);
                if (req == REQ_SAVE_TREE) {
                    prepared = SaveTransfer.prepareImport(SaveTransfer.listTree(context.getContentResolver(), uri),
                            dir, decoder, () -> op.cancelled);
                } else {
                    tmp = SaveTransfer.copyToCache(context.getContentResolver(), uri, context.getCacheDir(), () -> op.cancelled);
                    try (java.util.zip.ZipFile archive = new java.util.zip.ZipFile(tmp)) {
                        prepared = SaveTransfer.prepareImport(SaveTransfer.listZip(archive), dir, decoder, () -> op.cancelled);
                    }
                }
            } catch (Exception e) {
                if (prepared != null) prepared.close();
                finishSaveTransfer(op, false, saveTransferError(e));
                return;
            } finally {
                if (tmp != null) tmp.delete();
            }
            SaveTransfer.PreparedSave ready = prepared;
            UPDATE_MAIN.post(() -> {
                op.prepared = ready;
                if (op.cancelled) cancelSaveTransfer(op);
                else notifySaveTransfer();
            });
        }, "gr-save-transfer").start();
    }

    private static String saveTransferError(Exception e) {
        return e.getMessage() == null ? "The save transfer could not be completed." : e.getMessage();
    }

    private static void notifySaveTransfer() {
        LauncherActivity launcher = currentLauncher.get();
        if (launcher != null && !launcher.isFinishing()) launcher.refreshSaveTransferUi();
    }

    private static void finishSaveTransfer(SaveTransferOperation op, boolean success, String result) {
        UPDATE_MAIN.post(() -> {
            op.success = success;
            op.result = result;
            op.finished = true;
            notifySaveTransfer();
        });
    }

    private static void cancelSaveTransfer(SaveTransferOperation op) {
        op.cancelled = true;
        SaveTransfer.PreparedSave prepared = op.prepared;
        op.prepared = null;
        if (prepared != null) {
            new Thread(() -> {
                prepared.close();
                finishSaveTransfer(op, false, null);
            }, "gr-save-cancel").start();
        }
        notifySaveTransfer();
    }

    private static void installSave(SaveTransferOperation op, int checkpoint) {
        SaveTransfer.PreparedSave prepared = op.prepared;
        op.prepared = null;
        op.installing = true;
        notifySaveTransfer();
        new Thread(() -> {
            String result;
            try (prepared) {
                result = prepared.install(checkpoint, () -> op.cancelled);
            } catch (Exception e) {
                finishSaveTransfer(op, false, saveTransferError(e));
                return;
            }
            finishSaveTransfer(op, true, result);
        }, "gr-save-install").start();
    }

    private void refreshSaveTransferUi() {
        if (saveTransferDialog != null) {
            saveTransferDialog.dismiss();
            saveTransferDialog = null;
        }
        SaveTransferOperation op = activeSaveTransfer;
        refreshBuildTransferButtons();
        if (op == null || isFinishing()) return;
        if (op.finished) {
            activeSaveTransfer = null;
            refreshBuildTransferButtons();
            if (!op.cancelled) {
                showMessage(op.exporting ? (op.success ? "Save exported" : "Export failed")
                        : (op.success ? "Save imported" : "Import failed"), op.result);
            }
            return;
        }
        if (op.prepared != null) {
            var checkpoints = op.prepared.checkpoints;
            if (checkpoints.size() == 1 && !checkpoints.get(0).recovered) {
                installSave(op, 0);
                return;
            }
            String[] labels = checkpoints.stream().map(c -> c.label).toArray(String[]::new);
            saveTransferDialog = new AlertDialog.Builder(this)
                    .setTitle(op.prepared.skippedUnreadable ? "Choose a readable checkpoint" : "Choose a checkpoint")
                    .setItems(labels, (d, which) -> installSave(op, which))
                    .setNegativeButton("Cancel", (d, w) -> cancelSaveTransfer(op))
                    .setOnCancelListener(d -> cancelSaveTransfer(op)).show();
            return;
        }
        AlertDialog.Builder progress = new AlertDialog.Builder(this)
                .setTitle(op.exporting ? "Export save" : "Import save")
                .setMessage(op.cancelled ? "Cancelling…" : op.installing ? "Installing checkpoint…"
                        : op.exporting ? "Exporting your save…" : "Reading the save. A first raw Vita import may download support files.")
                .setCancelable(false);
        if (!op.cancelled && !op.installing && !op.exporting) {
            progress.setNegativeButton("Cancel", (d, w) -> cancelSaveTransfer(op));
        }
        saveTransferDialog = progress.show();
    }

    private void showMessage(String title, String msg) {
        new AlertDialog.Builder(this).setTitle(title).setMessage(msg).setPositiveButton("OK", null).show();
    }

    private boolean isLauncherBusy() {
        return activeGameImport != null || activeGameRemoval != null || activeGameBuild != null
                || activeBuildTransfer != null || activeDriverInstall != null || activeSaveTransfer != null
                || BUILD_CACHE_BUSY.get();
    }

    private void resetContentViews() {
        dismissDiagnostics();
        dismissInstalledSaves();
        renderedWork = null;
        bloomToggle = null;
        play = chooseSave = importSave = exportSave = updateButton = readyDriverDisclosure = null;
        buildOnDevice = fasterBuildOnDevice = null;
        importCompiledBuild = exportCompiledBuild = chooseDriver = importDriver = fetchDriver = null;
        driverStatus = driverInstallStatus = progressText = keysLabel = pkgLabel = licLabel = null;
        progressBar = null;
        zrifField = null;
        startBtn = null;
    }

    private void refreshBuildTransferButtons() {
        boolean enabled = !isLauncherBusy();
        if (play != null) play.setEnabled(enabled);
        if (chooseSave != null) chooseSave.setEnabled(enabled && installedSaveWorker == null);
        if (buildOnDevice != null) buildOnDevice.setEnabled(enabled);
        if (fasterBuildOnDevice != null) fasterBuildOnDevice.setEnabled(enabled);
        if (importSave != null) importSave.setEnabled(enabled);
        if (exportSave != null) exportSave.setEnabled(enabled);
        if (importCompiledBuild != null) importCompiledBuild.setEnabled(enabled);
        if (exportCompiledBuild != null) exportCompiledBuild.setEnabled(enabled);
        if (chooseDriver != null) chooseDriver.setEnabled(enabled);
        if (readyDriverDisclosure != null) readyDriverDisclosure.setEnabled(enabled);
        if (importDriver != null) importDriver.setEnabled(enabled);
        if (fetchDriver != null) fetchDriver.setEnabled(enabled);
        if (startBtn != null) startBtn.setEnabled(enabled);
    }

    private void confirmBuildImport() {
        if (isLauncherBusy()) return;
        new AlertDialog.Builder(this)
                .setTitle("Import compiled build ZIP?")
                .setMessage("Choose a ZIP you exported from your own game. A compiled build contains code that runs on your device. File checks can spot a damaged ZIP, but can't tell you whether the code is safe.\n\nThe build must be compatible with this app. Game data, saves, and GPU drivers are not included.")
                .setPositiveButton("Choose ZIP", (dialog, which) -> pickBuildTransfer(false))
                .setNegativeButton("Cancel", null).show();
    }

    private void pickBuildTransfer(boolean exporting) {
        if (!BuildConfig.GR_BOOTSTRAP || isLauncherBusy()) return;
        Intent intent = new Intent(exporting ? Intent.ACTION_CREATE_DOCUMENT : Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("application/zip");
        if (exporting) intent.putExtra(Intent.EXTRA_TITLE, "gravity_rush_compiled_build.zip");
        try {
            startActivityForResult(intent, exporting ? REQ_BUILD_OUT : REQ_BUILD_IN);
        } catch (ActivityNotFoundException e) {
            showMessage("File picker unavailable", "Install or enable a document provider, then try again.");
        }
    }

    private void showBuildTransferUi(BuildTransferOperation operation) {
        operation.launcher = new WeakReference<>(this);
        buildProgressUi(operation, operation.exporting ? "Exporting compiled build" : "Importing compiled build",
                () -> operation.cancelled = true, operation.cancelled);
        progressBar.setIndeterminate(true);
        progressText.setText(operation.cancelled ? "Cancelling..." : operation.progress);
    }

    private void restoreAfterPreparation(boolean fromSetup) {
        if (fromSetup || requiresSetup()) showSetup();
        else buildUi();
    }

    private void startBuildTransfer(Uri uri, boolean exporting) {
        if (!BuildConfig.GR_BOOTSTRAP || isLauncherBusy()) return;
        if (!hasGameData()) {
            showMessage("Import game data first", "Install your game data before transferring compiled game code and shaders.");
            return;
        }
        BUILD_CACHE_BUSY.set(true);
        BuildTransferOperation operation = new BuildTransferOperation(exporting, setupPage == SetupPage.PREPARE_GAME);
        activeBuildTransfer = operation;
        showBuildTransferUi(operation);
        Context application = getApplicationContext();
        new Thread(() -> runBuildTransfer(application, uri, operation), "gr-build-transfer").start();
    }

    private static void runBuildTransfer(Context application, Uri uri, BuildTransferOperation operation) {
        java.util.function.Consumer<String> progress = message -> UPDATE_MAIN.post(() -> {
            operation.progress = message;
            LauncherActivity launcher = operation.launcher.get();
            if (launcher != null && launcher.renderedWork == operation && !operation.cancelled) {
                launcher.progressText.setText(message);
            }
        });
        String error = null;
        boolean ready = false;
        try {
            if (operation.cancelled) throw new java.util.concurrent.CancellationException();
            // This caller owns and closes the SAF stream, including after failure or cancellation.
            if (operation.exporting) {
                try (OutputStream out = application.getContentResolver().openOutputStream(uri, "wt")) {
                    if (out == null) throw new IOException("The document provider could not open the export file.");
                    GameBuildTransfer.exportBuild(application, out, () -> operation.cancelled, progress);
                }
            } else {
                try (InputStream in = application.getContentResolver().openInputStream(uri)) {
                    if (in == null) throw new IOException("The document provider could not open the ZIP.");
                    GameBuildTransfer.importBuild(application, in, () -> operation.cancelled, progress);
                }
            }
            ready = true;
        } catch (java.util.concurrent.CancellationException ignored) {
        } catch (IOException | IllegalArgumentException | SecurityException e) {
            error = e.getMessage() == null ? e.getClass().getSimpleName() : e.getMessage();
        } finally {
            BUILD_CACHE_BUSY.set(false);
        }
        final String failure = error;
        final boolean complete = ready;
        UPDATE_MAIN.post(() -> {
            operation.result = new WorkResult(complete, failure);
            notifyPendingWork();
        });
    }

    private void finishBuildTransfer(BuildTransferOperation op) {
        activeBuildTransfer = null;
        op.launcher.clear();
        restoreAfterPreparation(op.fromSetup);
        WorkResult result = op.result;
        if (result.error() != null) {
            showMessage(op.exporting ? "Could not export compiled build" : "Could not import compiled build",
                    result.error() + (op.exporting ? "\n\nDelete the incomplete export ZIP before trying again." : ""));
        } else if (result.success()) {
            if (!op.exporting && (op.fromSetup ? setupPage != SetupPage.READY
                    : GameBuild.find(this, selectedFrameRate()) == null)) {
                showPreparationMissing();
            } else if (!op.fromSetup) {
                showMessage(op.exporting ? "Compiled build exported" : "Compatible compiled build ready",
                        op.exporting
                                ? "Use this ZIP to move the build between your own devices. Do not upload or share it. Move game data and saves separately."
                                : "Compatible compiled game code and shaders are ready. Your settings and saves are unchanged. Press Play when you're ready.");
            }
        } else if (op.exporting) {
            showMessage("Export cancelled", "Delete the incomplete export ZIP before trying again.");
        }
    }

    private void startImport(boolean downloadKeys) {
        if (isLauncherBusy()) return;
        if (pkgUri == null) {
            showMessage("No package", "Choose the game's PKG file first.");
            return;
        }
        if (BuildConfig.GR_BOOTSTRAP && !downloadKeys && keysUri == null && !vitaKeyCache().isFile()) {
            showMessage("No Vita key bundle", "Choose a local key bundle or download Vita3K support.");
            return;
        }
        final String pastedZrif = zrifField.getText().toString().trim();
        final Uri selectedLicense = licenseUri;
        if (selectedLicense == null && pastedZrif.isEmpty()) {
            showMessage("No license", "Paste the zRIF text or pick the work.bin / .rif file.");
            return;
        }
        Bundle form = capturePkgForm();
        form.putBoolean("firstImport", !hasGameData());
        GameImportOperation op = new GameImportOperation(ImportKind.PACKAGE, form);
        activeGameImport = op;
        Context context = getApplicationContext();
        File root = new File(filesDir);
        Uri selectedPackage = pkgUri;
        Uri selectedKeys = keysUri;
        showGameImportUi(op);
        new Thread(() -> runPackageImport(op, context, root, selectedPackage, selectedLicense,
                selectedKeys, pastedZrif, downloadKeys), "gr-import").start();
    }

    private static void runPackageImport(GameImportOperation op, Context context, File root, Uri selectedPackage,
                                         Uri selectedLicense, Uri selectedKeys, String pastedZrif, boolean downloadKeys) {
        GameImporter.Listener progress = (phase, done, total, item) -> {
            int pct = total > 0 ? (int) (done * 1000 / total) : 0;
            switch (phase) {
                case GameImporter.PH_EXTRACT:
                    postImportProgress(op, pct / 2, "Copying game files... " + (pct / 10) + "%\n" + item);
                    break;
                case GameImporter.PH_DECRYPT:
                    postImportProgress(op, 500 + pct / 2, "Decrypting game data... " + (pct / 10) + "%\n" + item);
                    break;
                case GameImporter.PH_FINISH:
                    postImportProgress(op, 1000, "Finishing...");
                    break;
                default:
                    postImportProgress(op, 0, "Preparing...");
            }
            return op.cancelled;
        };
        boolean ready = false;
        String error = null;
        try (ParcelFileDescriptor pkg = context.getContentResolver().openFileDescriptor(selectedPackage, "r")) {
            if (pkg == null) throw new IOException("The file provider refused access to the package.");
            long size = pkg.getStatSize();
            if (size <= 0) {
                throw new IOException("Cannot read the package. Copy it to internal storage and select that copy.");
            }
            byte[] license = null;
            if (selectedLicense != null) {
                try (InputStream in = context.getContentResolver().openInputStream(selectedLicense)) {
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
            if (op.cancelled) throw new java.util.concurrent.CancellationException();
            if (BuildConfig.GR_BOOTSTRAP) DecryptedDump.reclaimPackageStages(root.toPath());
            long free = root.getUsableSpace();
            long need = size + (size >> 4) + (200L << 20);
            if (free < need) {
                throw new IOException(String.format(Locale.US,
                        "Importing needs about %.1f GB free, only %.1f GB available.", need / 1e9, free / 1e9));
            }
            if (zrif.isEmpty()) zrif = null;
            if (BuildConfig.GR_BOOTSTRAP) {
                importBootstrapPackage(op, context, root, pkg, size, zrif, rif, selectedKeys, downloadKeys, progress);
            } else {
                GameImporter.run(pkg.getFd(), size, zrif, rif, null, root.getPath(), progress);
            }
            ready = true;
        } catch (java.util.concurrent.CancellationException ignored) {
        } catch (IOException | SecurityException e) {
            error = errorMessage(e);
        }
        postImportResult(op, new WorkResult(ready, error));
    }

    private static void importBootstrapPackage(GameImportOperation op, Context context, File directory,
                                               ParcelFileDescriptor pkg, long size, String zrif, byte[] rif,
                                               Uri keysUri, boolean downloadKeys, GameImporter.Listener progress) throws IOException {
        java.nio.file.Path root = directory.toPath();
        java.nio.file.Path staging = java.nio.file.Files.createTempDirectory(root, DecryptedDump.PACKAGE_STAGE_PREFIX);
        try {
            byte[] keys = downloadKeys
                    ? VitaKeyDownload.download(() -> op.cancelled, message -> postImportProgress(op, -1, message))
                    : readKeyBundle(context, keysUri);
            try {
                if (op.cancelled) throw new java.util.concurrent.CancellationException();
                GameImporter.run(pkg.getFd(), size, zrif, rif, keys, staging.toString(), progress);
                DecryptedDump.publishPackage(root, staging, () -> op.cancelled, message -> postImportProgress(op, -1, message));
                if (downloadKeys) cacheVitaKeys(context, keys);
            } finally {
                java.util.Arrays.fill(keys, (byte) 0);
            }
        } finally {
            DecryptedDump.remove(staging);
        }
    }

    private static void postImportProgress(GameImportOperation op, int done, String message) {
        UPDATE_MAIN.post(() -> {
            if (done >= 0) op.done = done;
            op.progress = message;
            LauncherActivity launcher = currentLauncher.get();
            if (launcher != null && launcher.renderedWork == op && !op.cancelled) {
                launcher.updateGameImportProgress(op);
            }
        });
    }

    private static void postImportResult(GameImportOperation op, WorkResult result) {
        UPDATE_MAIN.post(() -> {
            op.result = result;
            notifyPendingWork();
        });
    }

    private void showGameImportUi(GameImportOperation op) {
        boolean pkg = op.kind == ImportKind.PACKAGE;
        buildProgressUi(op, pkg ? "Importing Gravity Rush" : "Importing decrypted ZIP",
                () -> op.cancelled = true, op.cancelled);
        progressBar.setIndeterminate(!pkg);
        if (!op.cancelled) updateGameImportProgress(op);
    }

    private void updateGameImportProgress(GameImportOperation op) {
        progressBar.setProgress(op.done);
        progressText.setText(op.progress);
    }

    private void finishGameImport(GameImportOperation op) {
        activeGameImport = null;
        boolean pkg = op.kind == ImportKind.PACKAGE;
        if (op.result.success()) {
            pkgUri = keysUri = licenseUri = null;
            if (pkg) Toast.makeText(this, "Game imported. You can delete the .pkg now.", Toast.LENGTH_LONG).show();
            afterGameImport();
        } else if (pkg) {
            restorePkgForm(op.pkgForm);
        } else {
            buildImportUi();
        }
        if (!op.cancelled && op.result.error() != null) {
            showMessage(pkg ? "Import failed" : "Could not import dump", op.result.error());
        }
    }

    private File vitaKeyCache() {
        return vitaKeyCache(this);
    }

    private static File vitaKeyCache(Context context) {
        return new File(context.getNoBackupFilesDir(), VITA_KEY_CACHE);
    }

    private static void cacheVitaKeys(Context context, byte[] keys) {
        android.util.AtomicFile cache = new android.util.AtomicFile(vitaKeyCache(context));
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

    private static byte[] readKeyBundle(Context context, Uri uri) throws IOException {
        byte[] buf = new byte[8193];
        try (InputStream in = uri == null ? new java.io.FileInputStream(vitaKeyCache(context))
                : context.getContentResolver().openInputStream(uri)) {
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

    private void buildProgressUi(Object operation, String title, Runnable stop, boolean cancelled) {
        resetContentViews();
        renderedWork = operation;
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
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
        if (stop != null) {
            progressText = label(cancelled ? "Cancelling..." : "Preparing...", 14, 0xFFA0AEC0);
            progressText.setPadding(0, dp(12), 0, dp(12));
            col.addView(progressText);
            Button cancel = new Button(this);
            cancel.setText("Cancel");
            cancel.setAllCaps(false);
            cancel.setEnabled(!cancelled);
            cancel.setOnClickListener(v -> {
                stop.run();
                cancel.setEnabled(false);
                progressText.setText("Cancelling...");
            });
            col.addView(cancel);
        }
        setContentView(col);
    }

    @Override
    public void onBackPressed() {
        if (activeBuildTransfer != null) {
            Toast.makeText(this, "Transfer in progress. Use Cancel to stop it.", Toast.LENGTH_SHORT).show();
            return;
        }
        if (activeGameBuild != null) {
            Toast.makeText(this, "Build in progress. Use Cancel to stop it.", Toast.LENGTH_SHORT).show();
            return;
        }
        if (activeGameImport != null) {
            Toast.makeText(this, "Import in progress - use Cancel to stop it.", Toast.LENGTH_SHORT).show();
            return;
        }
        if (activeDriverInstall != null) {
            Toast.makeText(this, "Wait for the GPU driver installation to finish.", Toast.LENGTH_SHORT).show();
            return;
        }
        if (activeGameRemoval != null) {
            Toast.makeText(this, "Wait for game file removal to finish.", Toast.LENGTH_SHORT).show();
            return;
        }
        if (BuildConfig.GR_BOOTSTRAP && !hasGameData() && zrifField != null) {
            buildDumpImportUi();
            return;
        }
        super.onBackPressed();
    }

    private void dismissInstalledSaves() {
        installedSaveRequest = null;
        if (installedSaveDialog != null) {
            installedSaveDialog.dismiss();
            installedSaveDialog = null;
        }
    }

    private boolean installedSavesActive(Object request) {
        return installedSaveRequest == request && currentLauncher.get() == this && !isFinishing() && !isDestroyed();
    }

    private void chooseInstalledSave(boolean fromSetup) {
        if (isLauncherBusy() || installedSaveWorker != null || currentLauncher.get() != this) return;
        Object request = new Object();
        installedSaveRequest = installedSaveWorker = request;
        refreshBuildTransferButtons();
        File root = new File(filesDir);
        new Thread(() -> {
            List<SaveTransfer.InstalledSlot> slots = null;
            try {
                slots = SaveTransfer.listInstalledSlots(root);
            } catch (IOException | SecurityException e) {
                android.util.Log.w("GravityPort", "Could not read installed saves", e);
            }
            List<SaveTransfer.InstalledSlot> result = slots;
            UPDATE_MAIN.post(() -> {
                installedSaveWorker = null;
                refreshBuildTransferButtons();
                if (!installedSavesActive(request)) return;
                if (result == null || result.isEmpty()) {
                    installedSaveRequest = null;
                    showMessage("Choose a save", result == null
                            ? "Could not read installed saves." : "No playable saves found.");
                } else {
                    showInstalledSaves(request, result, fromSetup);
                }
            });
        }, "InstalledSaveScan").start();
    }

    private void showInstalledSaves(Object request, List<SaveTransfer.InstalledSlot> slots, boolean fromSetup) {
        String[] rows = slots.stream().map(SaveTransfer.InstalledSlot::label).toArray(String[]::new);
        TextView explanation = label("Press Continue in the game to load this save once.", 14, 0xFFA0AEC0);
        explanation.setPadding(dp(24), dp(8), dp(24), 0);
        AlertDialog.Builder builder = new AlertDialog.Builder(this).setTitle("Choose a save")
                .setNegativeButton("Cancel", null)
                .setPositiveButton("Play selected save", null);
        ListView list = setDialogChoices(builder, explanation, rows);
        AlertDialog dialog = builder.create();
        installedSaveDialog = dialog;
        dialog.setOnDismissListener(d -> {
            if (installedSaveDialog == dialog) {
                installedSaveDialog = null;
                installedSaveRequest = null;
            }
        });
        dialog.show();
        Button confirm = dialog.getButton(AlertDialog.BUTTON_POSITIVE);
        confirm.setEnabled(false);
        list.setOnItemClickListener((parent, view, which, id) -> confirm.setEnabled(true));
        confirm.setOnClickListener(v -> {
            int which = list.getCheckedItemPosition();
            if (which < 0 || !installedSavesActive(request)) return;
            dismissInstalledSaves();
            startGame(slots.get(which).id(), fromSetup);
        });
    }

    private void startGame() {
        startGame(-1, false);
    }

    private boolean gameProcessRunning() {
        ActivityManager manager = getSystemService(ActivityManager.class);
        if (manager == null) return false;
        List<ActivityManager.RunningAppProcessInfo> processes = manager.getRunningAppProcesses();
        if (processes == null) return false;
        String gameProcess = getPackageName() + ":game";
        for (ActivityManager.RunningAppProcessInfo process : processes) {
            if (gameProcess.equals(process.processName)) return true;
        }
        return false;
    }

    private void startGame(int startupSlot, boolean fromSetup) {
        if (isLauncherBusy()) return;
        if (startupSlot >= 0 && gameProcessRunning()) {
            showMessage("Choose a save", MainActivity.SELECTED_SAVE_REQUIRES_QUIT);
            return;
        }
        if (!hasGameData()) {
            buildImportUi();
            return;
        }
        int rate = selectedFrameRate();
        if (BuildConfig.GR_BOOTSTRAP && GameBuild.find(this, rate) == null) {
            showSetup(false);
            return;
        }
        if (fromSetup) {
            prefs.edit().putBoolean(P_SETUP_COMPLETE, true).remove("setup_step").apply();
            buildUi();
        }
        launchGame(rate, startupSlot);
    }

    private void launchGame(int rate, int startupSlot) {
        Class<?> cls = BuildConfig.GR_BOOTSTRAP || rate == 30 ? Game30Activity.class :
                rate == 60 ? Game60Activity.class : Game120Activity.class;
        Intent i = new Intent(this, cls);
        i.addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP);
        if (startupSlot >= 0) i.putExtra(MainActivity.EXTRA_STARTUP_SAVE_SLOT, startupSlot);
        if (BuildConfig.GR_BOOTSTRAP) i.putExtra(MainActivity.EXTRA_PREPARED_FPS, rate);
        if (BuildConfig.GR_MALI_DIAGNOSTIC) {
            i.putExtra(MainActivity.EXTRA_PERFORMANCE_CAPTURE, PerformanceCapture.read(prefs).id);
        }
        GpuDrivers.Driver driver = GpuDrivers.supportsCustomDrivers(this) ? selectedDriver() : null;
        if (driver != null) {
            i.putExtra(MainActivity.EXTRA_GPU_DRIVER_ID, driver.id);
        }
        writeSettingsFile(driver != null);
        startActivity(i);
    }

    private void confirmFasterBuild() {
        if (isLauncherBusy()) return;
        new AlertDialog.Builder(this).setTitle("Build with 4 workers?")
                .setMessage("Uses more memory and may heat up your device. If the build fails, try Build on this device, which uses 2 workers. This choice applies only to this build.")
                .setPositiveButton("Build with 4 workers", (d, w) -> chooseLocalBuild(true))
                .setNegativeButton("Cancel", null).show();
    }

    private void chooseLocalBuild(boolean faster) {
        if (isLauncherBusy()) return;
        if (!hasGameData()) {
            showSetup();
            return;
        }
        if (GameBuild.canReuseLegacy(this)) {
            new AlertDialog.Builder(this).setTitle("Reuse the previous game build?")
                    .setMessage("Choose Reuse only if the saved build came from the compatible Vita3K-source download version of this app. Older builds did not record their inputs. If you are unsure, rebuild.")
                    .setPositiveButton("Reuse", (d, w) -> prepareGame(true, faster))
                    .setNeutralButton("Rebuild", (d, w) -> prepareGame(false, faster))
                    .setNegativeButton("Cancel", null).show();
        } else {
            prepareGame(false, faster);
        }
    }

    private void showPreparationMissing() {
        showMessage("Could not prepare game", "No compatible compiled build is available for the selected frame rate.");
    }

    private boolean hasGameData() {
        return BuildConfig.GR_BOOTSTRAP
                ? DecryptedDump.isInstalled(new File(filesDir).toPath()) : GameImporter.isComplete(filesDir);
    }

    private void buildDumpImportUi() {
        resetContentViews();
        setupPage = SetupPage.GAME_FILES;
        ScrollView scroll = new ScrollView(this);
        scroll.setBackgroundColor(0xFF101820);
        scroll.setFillViewport(true);
        LinearLayout col = column();
        col.setPadding(dp(24), dp(20), dp(24), dp(24));
        scroll.addView(col);
        setupProgress(col);
        LinearLayout hero = new LinearLayout(this);
        hero.setGravity(Gravity.CENTER_VERTICAL);
        ImageView icon = new ImageView(this);
        icon.setImageResource(R.mipmap.ic_launcher);
        icon.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        LinearLayout.LayoutParams iconSize = new LinearLayout.LayoutParams(dp(56), dp(56));
        iconSize.rightMargin = dp(16);
        hero.addView(icon, iconSize);
        hero.addView(label("Set up Gravity Rush", 28, Color.WHITE));
        col.addView(hero);
        addDiagnosticsButton(col);
        hint(col, "Import a dump you made from your legally owned PS Vita copy of Gravity Rush. The app does not include or download the game.");
        hint(col, "Only PCSA00011 version 01.01 is supported. Do not upload or share your dump, license, or compiled builds.");
        LinearLayout dump = card(col);
        dump.addView(section("Decrypted game ZIP"));
        hint(dump, "Your ZIP must contain eboot.bin.elf, Gravite.psarc, and args.txt. No license or Vita keys needed.");
        actionButton(dump, "Choose decrypted dump ZIP", true, () -> openPicker(REQ_DECRYPTED_ZIP));
        LinearLayout pkg = card(col);
        pkg.addView(section("PKG + license"));
        hint(pkg, "Use the PKG and matching work.bin, .rif, or zRIF from your own copy.");
        actionButton(pkg, "Import PKG + license", false, this::buildPkgImportUi);
        addUpdateButton(col);
        setContentView(scroll);
    }

    private void importDump(Uri uri) {
        if (isLauncherBusy()) return;
        GameImportOperation op = new GameImportOperation(ImportKind.DECRYPTED_ZIP, null);
        activeGameImport = op;
        Context context = getApplicationContext();
        java.nio.file.Path root = new File(filesDir).toPath();
        showGameImportUi(op);
        new Thread(() -> {
            String error = null;
            boolean installed = false;
            try (InputStream hash = context.getAssets().open("elf.sha256");
                 InputStream dump = context.getContentResolver().openInputStream(uri)) {
                if (dump == null) throw new IOException("The file provider could not open the dump.");
                byte[] bytes = new byte[65];
                new java.io.DataInputStream(hash).readFully(bytes);
                String expected = new String(bytes, java.nio.charset.StandardCharsets.US_ASCII).trim();
                DecryptedDump.install(dump, root, expected, () -> op.cancelled,
                        message -> postImportProgress(op, -1, message));
                installed = true;
            } catch (java.util.concurrent.CancellationException ignored) {
            } catch (IOException | IllegalArgumentException | SecurityException e) {
                error = errorMessage(e);
            }
            postImportResult(op, new WorkResult(installed, error));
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

    private void prepareGame(boolean reuseLegacy, boolean faster) {
        if (isLauncherBusy()) return;
        BUILD_CACHE_BUSY.set(true);
        GameBuildOperation op = new GameBuildOperation(faster);
        activeGameBuild = op;
        Context context = getApplicationContext();
        showGameBuildUi(op);
        File elf = new File(new File(filesDir, DecryptedDump.DIRECTORY), DecryptedDump.ELF);
        new Thread(() -> {
            String error = null;
            boolean built = false;
            try {
                op.build.run(context, elf, reuseLegacy, update -> UPDATE_MAIN.post(() -> {
                    op.progress = update;
                    LauncherActivity launcher = currentLauncher.get();
                    if (launcher != null && launcher.renderedWork == op && !op.build.isCancelled()) {
                        launcher.showGameBuildProgress(update);
                    }
                }));
                built = true;
            } catch (java.util.concurrent.CancellationException e) {
                // Keep the imported data so the player can retry the build.
            } catch (IOException | InterruptedException | SecurityException e) {
                error = errorMessage(e);
            } finally {
                BUILD_CACHE_BUSY.set(false);
            }
            WorkResult result = new WorkResult(built, error);
            UPDATE_MAIN.post(() -> {
                op.result = result;
                notifyPendingWork();
            });
        }, "gr-game-build").start();
    }

    private void showGameBuildUi(GameBuildOperation op) {
        boolean cancelled = op.build.isCancelled();
        buildProgressUi(op, "Preparing Gravity Rush", op.build::cancel, cancelled);
        if (!cancelled) showGameBuildProgress(op.progress);
    }

    private void finishGameBuild(GameBuildOperation op) {
        activeGameBuild = null;
        showSetup();
        if (op.build.isCancelled()) return;
        if (op.result.success()) {
            if (setupPage != SetupPage.READY) showPreparationMissing();
        } else if (op.result.error() != null) {
            String error = op.result.error();
            if (op.build.faster) error += "\n\nTry Build on this device to use 2 workers.";
            showMessage("Could not build Gravity Rush", error);
        }
    }

    private boolean renderPendingWork() {
        if (activeGameImport != null) {
            if (renderedWork != activeGameImport) showGameImportUi(activeGameImport);
            else if (!activeGameImport.cancelled) updateGameImportProgress(activeGameImport);
        } else if (activeGameRemoval != null) {
            if (renderedWork != activeGameRemoval) showGameRemovalUi(activeGameRemoval);
        } else if (activeGameBuild != null) {
            if (renderedWork != activeGameBuild) showGameBuildUi(activeGameBuild);
            else if (!activeGameBuild.build.isCancelled()) showGameBuildProgress(activeGameBuild.progress);
        } else if (activeBuildTransfer != null) {
            if (renderedWork != activeBuildTransfer) showBuildTransferUi(activeBuildTransfer);
            else if (!activeBuildTransfer.cancelled) progressText.setText(activeBuildTransfer.progress);
        } else {
            return false;
        }
        return true;
    }

    private static void notifyPendingWork() {
        LauncherActivity launcher = currentLauncher.get();
        if (launcher != null && !launcher.isFinishing()) {
            launcher.refreshPendingWork();
            if (!launcher.isFinishing()) launcher.refreshUpdateUi();
        }
    }

    private void refreshPendingWork() {
        if (activeGameImport != null && activeGameImport.result != null) {
            finishGameImport(activeGameImport);
        } else if (activeGameRemoval != null && activeGameRemoval.result != null) {
            finishGameRemoval(activeGameRemoval);
        } else if (activeGameBuild != null && activeGameBuild.result != null) {
            finishGameBuild(activeGameBuild);
        } else if (activeBuildTransfer != null && activeBuildTransfer.result != null) {
            finishBuildTransfer(activeBuildTransfer);
        } else if (activeDriverInstall != null && activeDriverInstall.finished) {
            DriverInstallOperation op = activeDriverInstall;
            activeDriverInstall = null;
            if (op.error == null) selectDriver(op.installed);
            refreshDriverSection();
            if (op.error != null) showMessage("Could not install GPU driver", op.error);
        } else {
            renderPendingWork();
        }
        if (renderedWork == null) getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
    }

    private static String errorMessage(Exception e) {
        return e.getMessage() == null ? e.getClass().getSimpleName() : e.getMessage();
    }
}
