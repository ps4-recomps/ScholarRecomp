package org.ps4recomps.scholarrecomp;

import android.app.AlertDialog;
import android.content.Intent;
import android.content.SharedPreferences;
import android.database.Cursor;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.provider.OpenableColumns;
import android.system.Os;
import android.util.Log;
import android.view.Display;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.RelativeLayout;
import android.widget.TextView;
import android.window.OnBackInvokedCallback;
import android.window.OnBackInvokedDispatcher;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import org.libsdl.app.SDLActivity;
import org.ps4recomps.androidui.AppUpdateDialog;
import org.ps4recomps.androidui.ButtonRemapDialog;
import org.ps4recomps.androidui.ControllerOpacityDialog;
import org.ps4recomps.androidui.IniFile;
import org.ps4recomps.androidui.LogReportHelper;
import org.ps4recomps.androidui.NativeDrawerLayout;
import org.ps4recomps.androidui.SaveArchiveHelper;
import org.ps4recomps.androidui.SettingsDialogBuilder;
import org.ps4recomps.androidui.TouchControllerOverlay;
import org.ps4recomps.androidui.TouchPadSink;
import org.ps4recomps.androidui.TrophiesDialog;
import org.ps4recomps.androidui.VulkanDriverStore;

public class Ds2Activity extends SDLActivity implements TouchPadSink {
    private static final String TAG = "DS2SotFS";
    private static final String GITHUB_REPO = "ps4-recomps/ScholarRecomp";
    private static final String PREFS_NAME = "scholarrecomp_ui";
    private static final String PREF_TOUCH_ENABLED = "touch_overlay_enabled";
    private static final String PREF_VIBRATION = "vibration_enabled";
    private static final int REQ_PICK_PKG = 2001;
    private static final int REQ_PICK_DRIVER = 2002;
    private static final int REQ_PICK_DRIVER_NATIVE = 2003;

    private static final String INI_HEADER =
        "# Dark Souls II: Scholar of the First Sin user settings.\n"
        + "# Remove a line to use the default.";
    private static final String ENV_HEADER =
        "# Optional ScholarRecomp runtime environment overrides (KEY = VALUE).";

    private static native void nativeOnPkgPicked(int fd);
    private static native void nativeOnDriverPicked(String name, String err);
    private static native void nativeSetTouchPadState(int buttons, int lx, int ly, int rx, int ry,
                                                      boolean leftActive, boolean rightActive,
                                                      int l2, int r2);
    private static native void nativeSetDrawerOpen(boolean open);
    private static native void nativeReloadSettings();
    private static native void nativeSetGamePaused(boolean paused);
    private static native void nativeSetVibrationEnabled(boolean enabled);
    private static native void nativeSetPadRemap(String remapSpec);
    private static native String nativeGetTrophiesJson(String app0Dir, String userDir);

    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private IniFile iniFile;
    private IniFile envFile;
    private VulkanDriverStore driverStore;
    private TouchControllerOverlay touchOverlay;
    private NativeDrawerLayout drawer;
    private TextView pausedChip;

    private NativeDrawerLayout.Row rowPause;
    private NativeDrawerLayout.Row rowVOnline;
    private NativeDrawerLayout.Row rowGameSettings;
    private NativeDrawerLayout.Row rowSetup;
    private NativeDrawerLayout.Row rowGraphics;
    private NativeDrawerLayout.Row rowDriver;
    private NativeDrawerLayout.Row rowTouchToggle;
    private NativeDrawerLayout.Row rowOpacity;
    private NativeDrawerLayout.Row rowVibration;
    private NativeDrawerLayout.Row rowRemap;

    private boolean opacityPreviewing;
    private boolean launcherMode;
    private boolean gamePaused;
    private String appVersion = "0.2.0";
    private OnBackInvokedCallback backCallback;

    private File resolveBaseDir() {
        File ext = getExternalFilesDir(null);
        if (ext == null) ext = getFilesDir();
        if (!ext.exists()) ext.mkdirs();
        return ext;
    }

    private SharedPreferences uiPrefs() {
        return getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
    }

    private boolean isTouchEnabled() {
        return uiPrefs().getBoolean(PREF_TOUCH_ENABLED, true);
    }

    private boolean isVibrationEnabled() {
        return uiPrefs().getBoolean(PREF_VIBRATION, true);
    }

    private boolean isGameReady(File ext) {
        return new File(ext, "boot.bin").isFile()
            && new File(ext, "game_aot.bin").isFile()
            && new File(ext, "app0").isDirectory();
    }

    private int dp(float n) {
        return Math.round(n * getResources().getDisplayMetrics().density);
    }

    private void stageCustomVulkanDriver(File extDir) {
        if (extDir == null) return;
        File srcDir = new File(extDir, "driver");
        if (!srcDir.isDirectory()) return;
        File[] files = srcDir.listFiles();
        if (files == null) return;
        File src = null;
        for (File f : files) {
            if (f.isFile() && f.getName().endsWith(".so") && f.length() > 0) {
                src = f;
                break;
            }
        }
        if (src == null) return;
        try {
            File dstDir = new File(getFilesDir(), "driver");
            if (!dstDir.exists()) dstDir.mkdirs();
            String libName = src.getName();
            /* Avoid colliding with system /vendor/lib64/hw/vulkan.adreno.so SONAME/filename. */
            if ("vulkan.adreno.so".equals(libName)) {
                libName = "vulkan.custom.so";
            }
            File dst = new File(dstDir, libName);
            if (!dst.isFile() || dst.length() != src.length() || dst.lastModified() < src.lastModified()) {
                byte[] buf = new byte[65536];
                try (FileInputStream in = new FileInputStream(src);
                     FileOutputStream out = new FileOutputStream(dst)) {
                    int n;
                    while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
                }
                dst.setReadable(true, false);
                dst.setExecutable(true, false);
            }
            File tmpDir = new File(getCacheDir(), "adrenotools_tmp");
            if (!tmpDir.exists()) tmpDir.mkdirs();
            String hookDir = getApplicationInfo().nativeLibraryDir;
            Os.setenv("DCP_VULKAN_DRIVER_DIR", dstDir.getAbsolutePath() + "/", true);
            Os.setenv("DCP_VULKAN_DRIVER", libName, true);
            Os.setenv("DCP_VULKAN_TMP_DIR", tmpDir.getAbsolutePath() + "/", true);
            Os.setenv("DCP_VULKAN_HOOK_DIR", hookDir.endsWith("/") ? hookDir : (hookDir + "/"), true);
            Log.i(TAG, "Staged custom Vulkan driver: " + dst.getAbsolutePath() + " (" + dst.length() + " bytes)");
        } catch (Exception e) {
            Log.e(TAG, "Failed to stage custom Vulkan driver", e);
        }
    }

    /** Called from C++ unified SDL3+ImGui launcher to re-stage a newly installed driver before Vulkan init. */
    public void refreshVulkanDriver() {
        stageCustomVulkanDriver(getExternalFilesDir(null));
    }

    /** Called from C++ unified SDL3+ImGui launcher to pick a PS4 .pkg via Android SAF. */
    public void pickPkgFile() {
        runOnUiThread(() -> {
            Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
            intent.addCategory(Intent.CATEGORY_OPENABLE);
            intent.setType("*/*");
            startActivityForResult(intent, REQ_PICK_PKG);
        });
    }

    /** Called from C++ unified SDL3+ImGui launcher to pick a Turnip .zip or .so via Android SAF. */
    public void pickDriverFile() {
        runOnUiThread(() -> {
            Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
            intent.addCategory(Intent.CATEGORY_OPENABLE);
            intent.setType("*/*");
            startActivityForResult(intent, REQ_PICK_DRIVER);
        });
    }

    private void pickDriverFileNative() {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("*/*");
        startActivityForResult(intent, REQ_PICK_DRIVER_NATIVE);
    }

    private String queryDisplayName(Uri uri) {
        try (Cursor c = getContentResolver().query(uri, null, null, null, null)) {
            if (c != null && c.moveToFirst()) {
                int idx = c.getColumnIndex(OpenableColumns.DISPLAY_NAME);
                if (idx >= 0) return c.getString(idx);
            }
        } catch (Exception ignored) {}
        return "selected_file";
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        if (requestCode == REQ_PICK_PKG) {
            if (resultCode != RESULT_OK || data == null || data.getData() == null) {
                nativeOnPkgPicked(-1);
                return;
            }
            try {
                ParcelFileDescriptor pfd = getContentResolver().openFileDescriptor(data.getData(), "r");
                nativeOnPkgPicked(pfd != null ? pfd.detachFd() : -1);
            } catch (Exception e) {
                Log.e(TAG, "Failed to open selected PKG", e);
                nativeOnPkgPicked(-1);
            }
            return;
        }
        if (requestCode == REQ_PICK_DRIVER || requestCode == REQ_PICK_DRIVER_NATIVE) {
            final boolean fromNative = (requestCode == REQ_PICK_DRIVER_NATIVE);
            if (resultCode != RESULT_OK || data == null || data.getData() == null) {
                if (!fromNative) nativeOnDriverPicked("", "");
                return;
            }
            final Uri uri = data.getData();
            new Thread(() -> {
                try {
                    String name = queryDisplayName(uri);
                    String installed;
                    try (InputStream is = getContentResolver().openInputStream(uri)) {
                        if (is == null) throw new IllegalStateException("Cannot read selected file");
                        installed = driverStore.installFromStream(is, name);
                    }
                    if (!fromNative) {
                        nativeOnDriverPicked(installed, "");
                    } else {
                        mainHandler.post(() -> {
                            refreshDrawerDetails();
                            promptRestart("Driver installed",
                                "Installed " + installed + ". Restart the game to activate it?");
                        });
                    }
                } catch (Exception e) {
                    Log.e(TAG, "Driver install failed", e);
                    String msg = e.getMessage() != null ? e.getMessage() : "Install failed";
                    if (!fromNative) {
                        nativeOnDriverPicked("", msg);
                    } else {
                        mainHandler.post(() -> showMessage("Driver install failed", msg));
                    }
                }
            }).start();
            return;
        }
        super.onActivityResult(requestCode, resultCode, data);
    }

    @Override
    public void onTouchPadState(int buttonsMask, int leftX, int leftY, int rightX, int rightY,
                                boolean leftActive, boolean rightActive, int l2, int r2) {
        try {
            nativeSetTouchPadState(buttonsMask, leftX, leftY, rightX, rightY,
                                   leftActive, rightActive, l2, r2);
        } catch (UnsatisfiedLinkError ignored) {}
    }

    private void safeSetDrawerOpen(boolean open) {
        try { nativeSetDrawerOpen(open); } catch (UnsatisfiedLinkError ignored) {}
    }

    private void safeReloadSettings() {
        try { nativeReloadSettings(); } catch (UnsatisfiedLinkError ignored) {}
    }

    private void safeSetGamePaused(boolean paused) {
        try { nativeSetGamePaused(paused); } catch (UnsatisfiedLinkError ignored) {}
    }

    private void safeSetVibration(boolean enabled) {
        try { nativeSetVibrationEnabled(enabled); } catch (UnsatisfiedLinkError ignored) {}
    }

    private void safeSetPadRemap(String spec) {
        try { nativeSetPadRemap(spec); } catch (UnsatisfiedLinkError ignored) {}
    }

    private void applyImmersiveMode() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            if (getWindow() == null || getWindow().peekDecorView() == null) return;
            WindowInsetsController ctrl = getWindow().getInsetsController();
            if (ctrl != null) {
                ctrl.hide(WindowInsets.Type.statusBars() | WindowInsets.Type.navigationBars());
                ctrl.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            }
        }
    }

    /** Match the display refresh rate to a whole multiple of fpsCap (e.g. 40 FPS -> 120 Hz
     *  for even 25 ms pacing, 30/60 FPS -> 60 Hz for lower OLED power). Called from native
     *  VideoOutDriver on start and whenever frame_rate_cap changes in the in-game menu. */
    public void setPreferredFps(final int fpsCap) {
        runOnUiThread(() -> {
            if (isFinishing() || isDestroyed() || getWindow() == null) return;
            if (launcherMode) {
                launcherMode = false;
                applyOverlayVisibility();
            }
            Display display = Build.VERSION.SDK_INT >= Build.VERSION_CODES.R
                    ? getDisplay() : getWindowManager().getDefaultDisplay();
            if (display == null) return;
            Display.Mode current = display.getMode();
            if (current == null) return;
            final int targetHz = (fpsCap == 30 || fpsCap == 40 || fpsCap == 120) ? fpsCap : 60;
            int bestId = 0;
            float slowestMatch = Float.MAX_VALUE;
            for (Display.Mode m : display.getSupportedModes()) {
                if (m.getPhysicalWidth() != current.getPhysicalWidth() ||
                    m.getPhysicalHeight() != current.getPhysicalHeight()) continue;
                float k = m.getRefreshRate() / (float) targetHz;
                if (k >= 0.98f && Math.abs(k - Math.round(k)) < 0.02f && m.getRefreshRate() < slowestMatch) {
                    slowestMatch = m.getRefreshRate();
                    bestId = m.getModeId();
                }
            }
            WindowManager.LayoutParams attrs = getWindow().getAttributes();
            if (bestId != 0 && attrs.preferredDisplayModeId != bestId) {
                attrs.preferredDisplayModeId = bestId;
                getWindow().setAttributes(attrs);
                Log.i(TAG, "Display refresh matched for " + targetHz + " FPS -> mode " + bestId
                        + " (" + slowestMatch + " Hz)");
            }
        });
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        File ext = resolveBaseDir();
        iniFile = new IniFile(new File(new File(ext, "user"), "ds2.ini"), INI_HEADER);
        envFile = new IniFile(new File(ext, "env.txt"), ENV_HEADER);
        driverStore = new VulkanDriverStore(ext, getFilesDir());
        try {
            appVersion = getPackageManager().getPackageInfo(getPackageName(), 0).versionName;
        } catch (Exception ignored) {}
        stageCustomVulkanDriver(ext);
        try {
            Intent intent = getIntent();
            boolean forceLauncher = intent != null && (
                    intent.getBooleanExtra("force_launcher", false) ||
                    "org.ps4recomps.scholarrecomp.ACTION_OPEN_LAUNCHER".equals(intent.getAction()));
            if (forceLauncher) {
                Os.setenv("DCP_FORCE_LAUNCHER", "1", true);
            } else {
                Os.unsetenv("DCP_FORCE_LAUNCHER");
            }
            if (intent != null && intent.getBooleanExtra("auto_build", false)) {
                Os.setenv("DCP_AUTO_BUILD", "1", true);
            } else {
                Os.unsetenv("DCP_AUTO_BUILD");
            }
            boolean showLauncherSetting = iniFile.getBool("show_launcher", false);
            launcherMode = forceLauncher || !isGameReady(ext) || showLauncherSetting;
        } catch (Exception ignored) {}

        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            WindowManager.LayoutParams lp = getWindow().getAttributes();
            lp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
            getWindow().setAttributes(lp);
        }

        // Apply persisted gamepad preferences once native library is loaded
        safeSetVibration(isVibrationEnabled());
        safeSetPadRemap(ButtonRemapDialog.loadSpec(uiPrefs()));

        installNativeUiOverlay();
        registerBackHandler();
        applyImmersiveMode();
    }

    private void installNativeUiOverlay() {
        if (mLayout == null) return;
        FrameLayout overlayRoot = new FrameLayout(this);
        mLayout.addView(overlayRoot, new RelativeLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        touchOverlay = new TouchControllerOverlay(this, this, PREFS_NAME);
        overlayRoot.addView(touchOverlay, new FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        // Top floating "Paused · tap to play" chip
        pausedChip = new TextView(this);
        pausedChip.setText("Paused \u00b7 tap to play");
        pausedChip.setTextSize(13);
        pausedChip.setTextColor(NativeDrawerLayout.TEXT);
        pausedChip.setPadding(dp(14), dp(7), dp(14), dp(7));
        GradientDrawable chipBg = new GradientDrawable();
        chipBg.setColor(0xcc121318);
        chipBg.setCornerRadius(dp(16));
        chipBg.setStroke(dp(1), 0x99c6ad76);
        pausedChip.setBackground(chipBg);
        pausedChip.setVisibility(View.GONE);
        pausedChip.setOnClickListener(v -> togglePause());
        FrameLayout.LayoutParams chipLp = new FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT,
            Gravity.TOP | Gravity.CENTER_HORIZONTAL);
        chipLp.topMargin = dp(16);
        overlayRoot.addView(pausedChip, chipLp);

        drawer = new NativeDrawerLayout(
            this,
            overlayRoot,
            "ScholarRecomp",
            "Back or \u25cb to return",
            "ScholarRecomp v" + appVersion,
            "github.com/" + GITHUB_REPO + "\nGPL-2.0-or-later"
        );
        drawer.setListener(new NativeDrawerLayout.Listener() {
            @Override
            public void onDrawerOpened() {
                if (touchOverlay != null) touchOverlay.releaseAll();
                safeSetDrawerOpen(true);
                refreshDrawerDetails();
                applyOverlayVisibility();
            }

            @Override
            public void onDrawerClosed() {
                safeSetDrawerOpen(false);
                applyOverlayVisibility();
                applyImmersiveMode();
            }
        });

        drawer.addSection("Game");
        drawer.addItem("\u25b6", "Back to game", null, () -> drawer.close());
        rowPause = drawer.addItem("\u2016", "Pause game", "", () -> togglePause());
        rowGameSettings = drawer.addItem("\u2699", "Game settings", "", () -> {
            drawer.close();
            showGameSettingsDialog();
        });
        rowVOnline = drawer.addItem("\u2694", "Virtual Online (127.0.0.1)", "", () -> {
            drawer.close();
            showVirtualOnlineDialog();
        });
        drawer.addItem("\u2605", "Trophies", "View unlocked PS4 trophies", () -> {
            drawer.close();
            showTrophiesDialog();
        });
        rowSetup = drawer.addItem("\u2692", "Setup / Native CPU", "", () -> {
            drawer.close();
            promptRestart("Open Setup / Launcher?",
                "Restart into the PKG installer and AOT builder screen?", true);
        });
        drawer.addItem("\u21bb", "Restart game", "Unsaved progress is lost", () -> {
            promptRestart("Restart Dark Souls II?", "Any unsaved progress will be lost.", false);
        });

        drawer.addSection("Graphics");
        rowGraphics = drawer.addItem("\u25c8", "Graphics settings", "", () -> {
            drawer.close();
            showGraphicsDialog();
        });
        rowDriver = drawer.addItem("\u25a3", "GPU driver", "", () -> {
            drawer.close();
            showDriverMenu();
        });

        drawer.addSection("Controls");
        rowTouchToggle = drawer.addItem("\u25ce", "On-screen controller", "", () -> {
            boolean next = !isTouchEnabled();
            uiPrefs().edit().putBoolean(PREF_TOUCH_ENABLED, next).apply();
            if (next) launcherMode = false;
            if (touchOverlay != null) touchOverlay.releaseAll();
            drawer.close();
        });
        drawer.addItem("\u270e", "Edit controller layout", "Drag, pinch, resize or reset", () -> {
            uiPrefs().edit().putBoolean(PREF_TOUCH_ENABLED, true).apply();
            launcherMode = false;
            drawer.close();
            if (touchOverlay != null) {
                touchOverlay.startEditing(this::applyOverlayVisibility);
            }
        });
        rowOpacity = drawer.addItem("\u25d0", "Controller opacity", "", () -> {
            opacityPreviewing = true;
            drawer.close();
            applyOverlayVisibility();
            new ControllerOpacityDialog(this, touchOverlay, () -> {
                opacityPreviewing = false;
                applyOverlayVisibility();
                applyImmersiveMode();
            }).show();
        });
        rowVibration = drawer.addItem("\u224b", "Vibration", "", () -> {
            boolean next = !isVibrationEnabled();
            uiPrefs().edit().putBoolean(PREF_VIBRATION, next).apply();
            safeSetVibration(next);
            refreshDrawerDetails();
        });
        rowRemap = drawer.addItem("\u21c4", "Remap gamepad buttons", "", () -> {
            drawer.close();
            new ButtonRemapDialog(this, PREFS_NAME, spec -> {
                safeSetPadRemap(spec);
                refreshDrawerDetails();
            }, this::applyImmersiveMode).show();
        });

        drawer.addSection("Storage");
        drawer.addItem("\u2913", "Back up saves", "Copy to Download folder", () -> {
            drawer.close();
            backupSaves();
        });
        drawer.addItem("\u2912", "Restore saves", "From a Download backup folder", () -> {
            drawer.close();
            restoreSavesDialog();
        });
        drawer.addItem("\u2715", "Quit game", null, () -> {
            new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                .setTitle("Quit Dark Souls II?")
                .setMessage("Any unsaved progress will be lost.")
                .setNegativeButton("Cancel", null)
                .setPositiveButton("Quit", (d, w) -> {
                    safeSetGamePaused(false);
                    finishAffinity();
                    android.os.Process.killProcess(android.os.Process.myPid());
                })
                .show();
        });

        drawer.addSection("App");
        drawer.addItem("\u21bb", "Check for updates", "Version " + appVersion, () -> {
            drawer.close();
            AppUpdateDialog.check(this, GITHUB_REPO, appVersion, this::applyImmersiveMode);
        });
        drawer.addItem("\u2691", "Report a problem", "Zip logs & settings to Downloads", () -> {
            drawer.close();
            exportProblemReport();
        });
        drawer.addItem("\u2699", "Debug options", "Performance & diagnostic switches", () -> {
            drawer.close();
            showDebugOptionsDialog();
        });

        refreshDrawerDetails();
        applyOverlayVisibility();
    }

    private void togglePause() {
        gamePaused = !gamePaused;
        safeSetGamePaused(gamePaused);
        if (gamePaused && drawer != null && drawer.isOpen()) {
            drawer.close();
        }
        refreshDrawerDetails();
        applyOverlayVisibility();
    }

    private void registerBackHandler() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            backCallback = this::handleBackAction;
            getOnBackInvokedDispatcher().registerOnBackInvokedCallback(
                OnBackInvokedDispatcher.PRIORITY_OVERLAY, backCallback);
        }
    }

    private void handleBackAction() {
        if (touchOverlay != null && touchOverlay.isEditing()) {
            touchOverlay.stopEditing();
            return;
        }
        if (drawer != null) {
            drawer.toggle();
        }
    }

    @Override
    public void onBackPressed() {
        handleBackAction();
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        int code = event.getKeyCode();
        if (code == KeyEvent.KEYCODE_BACK || code == KeyEvent.KEYCODE_BUTTON_MODE) {
            if (event.getAction() == KeyEvent.ACTION_UP) {
                handleBackAction();
            }
            return true;
        }
        return super.dispatchKeyEvent(event);
    }

    private void applyOverlayVisibility() {
        boolean drawerOpen = drawer != null && drawer.isOpen();
        if (touchOverlay != null) {
            boolean show = opacityPreviewing || touchOverlay.isEditing()
                || (!drawerOpen && !launcherMode && !gamePaused && isTouchEnabled());
            touchOverlay.setVisibility(show ? View.VISIBLE : View.INVISIBLE);
        }
        if (pausedChip != null) {
            pausedChip.setVisibility(gamePaused && !drawerOpen ? View.VISIBLE : View.GONE);
        }
    }

    private void refreshDrawerDetails() {
        if (iniFile == null) return;
        Map<String, String> cfg = iniFile.readAll();

        if (rowPause != null) {
            rowPause.setTitle(gamePaused ? "Resume game" : "Pause game");
            rowPause.setDetail(gamePaused ? "Paused (GPU & audio halted)" : "Running");
        }

        boolean vo = parseBool(cfg.get("virtual_online"), true);
        String inv = cfg.getOrDefault("virtual_invaders_percent", "0");
        rowVOnline.setDetail(vo ? ("On \u00b7 Invaders " + inv + "%") : "Off");

        String prompts = cfg.getOrDefault("button_prompts", "ps4");
        String lang = cfg.getOrDefault("text_language", "english");
        rowGameSettings.setDetail(prompts.toUpperCase(Locale.ROOT) + " prompts \u00b7 " + lang);

        File aot = new File(resolveBaseDir(), "game_aot.bin");
        if (aot.isFile() && aot.length() > 0) {
            rowSetup.setDetail(String.format(Locale.ROOT, "Ready \u00b7 %.1f MB AOT", aot.length() / 1048576.0));
        } else {
            rowSetup.setDetail("Setup / rebuild required");
        }

        String cap = cfg.getOrDefault("frame_rate_cap", "0");
        String capLabel = "0".equals(cap) ? "60 FPS" : (cap + " FPS");
        String up = cfg.getOrDefault("upscaler", "off");
        String scene = cfg.getOrDefault("scene_resolution", "1080p");
        rowGraphics.setDetail(scene + " \u00b7 " + up.toUpperCase(Locale.ROOT) + " \u00b7 " + capLabel);

        String drv = driverStore != null ? driverStore.getActiveDriverName() : null;
        rowDriver.setDetail(drv != null ? drv : "Phone's stock Vulkan driver");

        rowTouchToggle.setDetail(isTouchEnabled() ? "On" : "Off");
        if (touchOverlay != null) {
            rowOpacity.setDetail(touchOverlay.getOpacityPercent() + " %");
        }
        if (rowVibration != null) {
            rowVibration.setDetail(isVibrationEnabled() ? "On" : "Off");
        }
        if (rowRemap != null) {
            rowRemap.setDetail(ButtonRemapDialog.summary(uiPrefs()));
        }
    }

    private static boolean parseBool(String v, boolean fallback) {
        if (v == null) return fallback;
        String low = v.trim().toLowerCase(Locale.ROOT);
        if ("1".equals(low) || "true".equals(low) || "on".equals(low) || "yes".equals(low)) return true;
        if ("0".equals(low) || "false".equals(low) || "off".equals(low) || "no".equals(low)) return false;
        return fallback;
    }

    private void applySettingsChanges(Map<String, String> changes, boolean needsRestart) {
        iniFile.writeUpdates(changes);
        safeReloadSettings();
        if (changes.containsKey("frame_rate_cap")) {
            try {
                setPreferredFps(Integer.parseInt(changes.get("frame_rate_cap")));
            } catch (Exception ignored) {}
        }
        refreshDrawerDetails();
        if (needsRestart) {
            promptRestart("Restart required",
                "Some settings take effect after restarting Dark Souls II. Restart now?", false);
        }
    }

    private void showTrophiesDialog() {
        File base = resolveBaseDir();
        final String app0 = new File(base, "app0").getAbsolutePath();
        final String user = new File(base, "user").getAbsolutePath();
        new Thread(() -> {
            String json;
            try {
                json = nativeGetTrophiesJson(app0, user);
            } catch (Throwable t) {
                json = "{\"state\":\"nolist\",\"note\":\"Trophy subsystem unavailable.\"}";
            }
            final String payload = json;
            mainHandler.post(() -> TrophiesDialog.show(this, payload, this::applyImmersiveMode));
        }, "Trophies-load").start();
    }

    private void showVirtualOnlineDialog() {
        Map<String, String> cfg = iniFile.readAll();
        new SettingsDialogBuilder(this, "Virtual Online (127.0.0.1)")
            .addNote("100% local offline simulation of DS2 online features. Most changes apply immediately.")
            .addToggle("virtual_online", "Enable Virtual Online",
                "Local 127.0.0.1 server (restart if turning on from off)",
                parseBool(cfg.get("virtual_online"), true), true)
            .addSection("Async World")
            .addToggle("virtual_online_messages", "Soapstone messages",
                "Curated & player notes with ratings",
                parseBool(cfg.get("virtual_online_messages"), true), false)
            .addToggle("virtual_online_ghosts", "Wandering ghosts",
                "White phantoms moving through Drangleic",
                parseBool(cfg.get("virtual_online_ghosts"), true), false)
            .addToggle("virtual_online_bloodstains", "Bloodstains & replays",
                "Inspectable death echoes",
                parseBool(cfg.get("virtual_online_bloodstains"), true), false)
            .addSection("Virtual Encounters")
            .addChoice("virtual_invaders_percent", "Virtual invaders chance",
                "Hostile Fashion Souls dark spirits",
                new String[]{"0", "25", "50", "75", "100"},
                new String[]{"Off (0%)", "25%", "50%", "75%", "100%"},
                cfg.getOrDefault("virtual_invaders_percent", "0"), false)
            .addChoice("virtual_summon_signs", "Co-op summon signs",
                "White & Gold summon signs near bonfires/bosses",
                new String[]{"0", "1", "2", "3"},
                new String[]{"Off", "Normal", "Frequent", "Crowded"},
                cfg.getOrDefault("virtual_summon_signs", "0"), false)
            .addChoice("virtual_summon_gold_percent", "Heirs of the Sun ratio",
                "Chance co-op signs are Gold Sunbros",
                new String[]{"0", "25", "50", "75", "100"},
                new String[]{"0%", "25%", "50%", "75%", "100%"},
                cfg.getOrDefault("virtual_summon_gold_percent", "50"), false)
            .addChoice("virtual_blue_sentinels", "Blue Sentinels",
                "Friendly blue protectors when invaded",
                new String[]{"0", "1", "2"},
                new String[]{"Off", "Way of Blue only", "Always"},
                cfg.getOrDefault("virtual_blue_sentinels", "0"), false)
            .addChoice("virtual_blue_sentinels_percent", "Blue Sentinels chance",
                "Probability a protector arrives on invasion",
                new String[]{"25", "50", "75", "100"},
                new String[]{"25%", "50%", "75%", "100%"},
                cfg.getOrDefault("virtual_blue_sentinels_percent", "100"), false)
            .addChoice("virtual_duel_signs", "Red duel signs",
                "Red Soapstone / Dragon Eye signs",
                new String[]{"0", "1", "2", "3"},
                new String[]{"Off", "Normal", "Frequent", "Crowded"},
                cfg.getOrDefault("virtual_duel_signs", "0"), false)
            .addToggle("virtual_covenants", "Virtual Covenants",
                "Local Bell Keepers / Rat King / Blue rewards",
                parseBool(cfg.get("virtual_covenants"), false), false)
            .show(this::applySettingsChanges, this::applyImmersiveMode);
    }

    private void showGraphicsDialog() {
        Map<String, String> cfg = iniFile.readAll();
        new SettingsDialogBuilder(this, "Graphics settings")
            .addSection("Performance & Upscaling")
            .addChoice("frame_rate_cap", "Frame rate cap",
                "Live vblank cap + display refresh sync",
                new String[]{"0", "30", "40", "120"},
                new String[]{"60 FPS (default)", "30 FPS", "40 FPS (120 Hz)", "120 FPS"},
                cfg.getOrDefault("frame_rate_cap", "0"), false)
            .addChoice("scene_resolution", "Scene resolution",
                "Internal 3D rendering resolution (live)",
                new String[]{"1080p", "900p", "720p", "600p", "540p"},
                new String[]{"1080p (native)", "900p", "720p", "600p", "540p"},
                cfg.getOrDefault("scene_resolution", "1080p"), false)
            .addChoice("upscaler", "Upscaler",
                "Spatial / temporal upscaling filter (live)",
                new String[]{"off", "fsr1", "gsr2", "fsr3"},
                new String[]{"Off (Bilinear)", "AMD FSR 1.0", "Snapdragon GSR 2", "AMD FSR 3.1"},
                cfg.getOrDefault("upscaler", "off"), false)
            .addToggle("rcas", "Sharpening (RCAS)", "Contrast-adaptive sharpening (live)",
                parseBool(cfg.get("rcas"), true), false)
            .addChoice("rcas_strength", "Sharpening strength", null,
                new String[]{"25", "50", "75", "100"},
                new String[]{"25%", "50%", "75% (default)", "100%"},
                cfg.getOrDefault("rcas_strength", "75"), false)
            .addToggle("smaa", "Anti-aliasing (SMAA)", "Post-process edge smoothing (live)",
                parseBool(cfg.get("smaa"), false), false)
            .addToggle("vsync", "VSync", "Synchronize presentation with display",
                parseBool(cfg.get("vsync"), true), false)
            .addSection("Output & Quality (Restart)")
            .addChoice("render_resolution", "Render resolution",
                "Base framebuffer target (restart)",
                new String[]{"native", "480p", "720p", "1440p", "1800p", "4K"},
                new String[]{"Native (1080p)", "480p", "720p", "1440p", "1800p", "4K"},
                cfg.getOrDefault("render_resolution", "native"), true)
            .addChoice("aspect_ratio", "Aspect ratio",
                "Frame aspect ratio (restart)",
                new String[]{"16:9", "16:10", "21:9", "32:9", "4:3", "5:4"},
                new String[]{"16:9 Original", "16:10", "21:9 Ultrawide", "32:9 Super Ultrawide", "4:3", "5:4"},
                cfg.getOrDefault("aspect_ratio", "16:9"), true)
            .addChoice("anisotropy", "Anisotropic filtering",
                "Texture clarity at oblique angles (restart)",
                new String[]{"0", "2", "4", "8", "16"},
                new String[]{"Game default", "2x", "4x", "8x", "16x"},
                cfg.getOrDefault("anisotropy", "0"), true)
            .addSection("Performance HUD")
            .addToggle("show_fps", "FPS counter", "Show on-screen frame rate overlay (live)",
                parseBool(cfg.get("show_fps"), false), false)
            .addChoice("overlay_corner", "FPS counter corner", null,
                new String[]{"0", "1", "2", "3"},
                new String[]{"Top left", "Top right", "Bottom left", "Bottom right"},
                cfg.getOrDefault("overlay_corner", "1"), false)
            .addChoice("overlay_scale", "FPS counter size", null,
                new String[]{"75", "100", "125", "150", "200"},
                new String[]{"75%", "100% (default)", "125%", "150%", "200%"},
                cfg.getOrDefault("overlay_scale", "100"), false)
            .show(this::applySettingsChanges, this::applyImmersiveMode);
    }

    private void showGameSettingsDialog() {
        Map<String, String> cfg = iniFile.readAll();
        new SettingsDialogBuilder(this, "Game settings")
            .addChoice("button_prompts", "Button prompts",
                "In-game HUD icons (live)",
                new String[]{"ps4", "xbox", "nintendo"},
                new String[]{"PlayStation", "Xbox", "Nintendo"},
                cfg.getOrDefault("button_prompts", "ps4"), false)
            .addChoice("text_language", "Text language",
                "Requires restart",
                new String[]{"english", "french", "italian", "german", "spanish",
                             "polish", "russian", "portuguese", "korean", "chinese", "japanese"},
                new String[]{"English", "French", "Italian", "German", "Spanish",
                             "Polish", "Russian", "Portuguese", "Korean", "Chinese", "Japanese"},
                cfg.getOrDefault("text_language", "english"), true)
            .addToggle("show_launcher", "Show ImGui launcher on boot",
                "Off boots directly into the game (recommended on Android)",
                parseBool(cfg.get("show_launcher"), false), false)
            .show(this::applySettingsChanges, this::applyImmersiveMode);
    }

    private void showDebugOptionsDialog() {
        Map<String, String> env = envFile.readAll();
        new SettingsDialogBuilder(this, "Debug options")
            .addNote("Advanced runtime switches stored in env.txt. All changes apply on restart.")
            .addChoice("DCP_CPU_PLACE", "Mobile CPU core placement",
                "Pins DrawRec to prime core and game threads to middle cores (default On)",
                new String[]{"on", "off", "fast_only"},
                new String[]{"On (recommended)", "Off (OS default)", "Fast core only"},
                env.getOrDefault("DCP_CPU_PLACE", "on"), true)
            .addToggle("DCP_CULL_HIDDEN", "GPU occlusion culling",
                "Measures ZPASS_DONE queries on GPU to skip hidden rooms/props (default On)",
                parseBool(env.get("DCP_CULL_HIDDEN"), true), true)
            .addToggle("DCP_FRAME_HANDOVER", "Non-blocking frame-end",
                "Hands frame submission & GC to DrawRec so GpuComm starts next frame sooner (default On)",
                parseBool(env.get("DCP_FRAME_HANDOVER"), true), true)
            .addToggle("DCP_SPARSE_BDA_TABLE", "Sparse BDA page table",
                "Lazily binds BDA page-table pages on integrated/mobile GPUs to save RAM (default On)",
                parseBool(env.get("DCP_SPARSE_BDA_TABLE"), true), true)
            .addToggle("DCP_HOT_PAGES", "Hot-page write-trap cache",
                "Cuts CPU write faults ~4x during gameplay (default On, 12 MiB cap)",
                parseBool(env.get("DCP_HOT_PAGES"), true), true)
            .addToggle("DCP_RO_MERGE", "Read-only barrier merging",
                "Merges redundant Vulkan image read barriers (default On)",
                parseBool(env.get("DCP_RO_MERGE"), true), true)
            .addToggle("DCP_READBACKS_RELAXED", "Relaxed GPU readbacks (experimental)",
                "Faster in some zones, but may glitch FaceGen character faces (default Off)",
                parseBool(env.get("DCP_READBACKS_RELAXED"), false), true)
            .addChoice("DCP_STAGING_KEEP_OTHER_MB", "Staging buffer keep cap",
                "Limits resident Vulkan staging memory on mobile GPUs",
                new String[]{"16", "32", "64", "128"},
                new String[]{"16 MB (tight)", "32 MB (default)", "64 MB", "128 MB"},
                env.getOrDefault("DCP_STAGING_KEEP_OTHER_MB", "32"), true)
            .addToggle("DCP_LOG_STATS", "Frame statistics in log",
                "Writes per-second FPS & GPU timings to logs/ds2port_*.log",
                parseBool(env.get("DCP_LOG_STATS"), false), true)
            .show((changes, restart) -> {
                envFile.writeUpdates(changes);
                if (restart) {
                    promptRestart("Restart required",
                        "Debug options were saved to env.txt. Restart now to apply?", false);
                }
            }, this::applyImmersiveMode);
    }

    private void showDriverMenu() {
        String active = driverStore.getActiveDriverName();
        String[] options = {
            "Download Turnip driver from GitHub",
            "Install Turnip .zip / .so from device",
            "Use phone's stock Vulkan driver"
        };
        AlertDialog dialog = new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle("GPU driver (" + (active != null ? active : "Stock") + ")")
            .setItems(options, (d, which) -> {
                if (which == 0) {
                    driverStore.showDownloadDialog(this, VulkanDriverStore.DEFAULT_RELEASES_API,
                        this::refreshDrawerDetails, this::applyImmersiveMode);
                } else if (which == 1) {
                    pickDriverFileNative();
                } else if (which == 2) {
                    driverStore.clearCustomDriver();
                    refreshDrawerDetails();
                    promptRestart("Stock driver selected",
                        "Custom driver removed. Restart the game to use the stock Vulkan driver?", false);
                }
            })
            .setNegativeButton("Close", null)
            .create();
        SettingsDialogBuilder.attachPadKeys(dialog);
        dialog.setOnDismissListener(d -> applyImmersiveMode());
        dialog.show();
    }

    private void backupSaves() {
        File savedata = new File(new File(resolveBaseDir(), "user"), "savedata");
        File downloads = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS);
        new Thread(() -> {
            try {
                File dest = SaveArchiveHelper.backupToDirectory(savedata, downloads, "ScholarRecomp");
                mainHandler.post(() -> showMessage("Saves backed up",
                    "Saved a copy to:\n" + dest.getAbsolutePath()));
            } catch (Exception e) {
                mainHandler.post(() -> showMessage("Backup failed",
                    e.getMessage() != null ? e.getMessage() : e.toString()));
            }
        }, "Save-backup").start();
    }

    private void restoreSavesDialog() {
        File downloads = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS);
        List<File> backups = new ArrayList<>();
        File[] children = downloads != null ? downloads.listFiles() : null;
        if (children != null) {
            Arrays.sort(children, (a, b) -> Long.compare(b.lastModified(), a.lastModified()));
            for (File f : children) {
                if (f.isDirectory() && f.getName().startsWith("ScholarRecomp-saves-")
                        && (SaveArchiveHelper.looksLikeSavedata(f)
                            || SaveArchiveHelper.looksLikeSavedata(new File(f, "savedata")))) {
                    backups.add(f);
                }
            }
        }
        if (backups.isEmpty()) {
            showMessage("No backups found",
                "No ScholarRecomp-saves-* folders were found in Downloads.\nUse \"Back up saves\" first.");
            return;
        }
        String[] names = new String[backups.size()];
        for (int i = 0; i < backups.size(); i++) names[i] = backups.get(i).getName();

        AlertDialog picker = new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle("Restore saves from Downloads")
            .setItems(names, (d, which) -> {
                File chosen = backups.get(which);
                new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                    .setTitle("Replace current saves?")
                    .setMessage("Restore " + chosen.getName() + " and restart Dark Souls II?\nCurrent saves will be replaced.")
                    .setNegativeButton("Cancel", null)
                    .setPositiveButton("Restore", (d2, w2) -> {
                        File savedata = new File(new File(resolveBaseDir(), "user"), "savedata");
                        new Thread(() -> {
                            try {
                                SaveArchiveHelper.restoreAtomically(savedata, chosen);
                                mainHandler.post(() -> restartApp(false));
                            } catch (Exception ex) {
                                mainHandler.post(() -> showMessage("Restore failed",
                                    ex.getMessage() != null ? ex.getMessage() : ex.toString()));
                            }
                        }, "Save-restore").start();
                    })
                    .show();
            })
            .setNegativeButton("Cancel", null)
            .create();
        SettingsDialogBuilder.attachPadKeys(picker);
        picker.setOnDismissListener(d -> applyImmersiveMode());
        picker.show();
    }

    private void exportProblemReport() {
        File base = resolveBaseDir();
        File logsDir = new File(base, "logs");
        File downloads = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS);
        String activeDrv = driverStore != null ? driverStore.getActiveDriverName() : null;
        new Thread(() -> {
            try {
                File zip = LogReportHelper.exportReportZip(
                    logsDir, iniFile.getFile(), envFile.getFile(),
                    downloads, "ScholarRecomp", appVersion, activeDrv);
                mainHandler.post(() -> showMessage("Problem report saved",
                    "Logs, settings, and device info were zipped to:\n" + zip.getAbsolutePath()
                    + "\n\nAttach this zip when filing a GitHub issue."));
            } catch (Exception e) {
                mainHandler.post(() -> showMessage("Export failed",
                    e.getMessage() != null ? e.getMessage() : e.toString()));
            }
        }, "Report-export").start();
    }

    private void showMessage(String title, String message) {
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(title)
            .setMessage(message)
            .setPositiveButton("OK", null)
            .setOnDismissListener(d -> applyImmersiveMode())
            .show();
    }

    private void promptRestart(String title, String message) {
        promptRestart(title, message, false);
    }

    private void promptRestart(String title, String message, boolean forceLauncher) {
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle(title)
            .setMessage(message)
            .setNegativeButton("Later", null)
            .setPositiveButton("Restart", (d, w) -> restartApp(forceLauncher))
            .setOnDismissListener(d -> applyImmersiveMode())
            .show();
    }

    private void restartApp(boolean forceLauncher) {
        safeSetGamePaused(false);
        Intent i = new Intent(this, Ds2Activity.class);
        i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
        if (forceLauncher) i.putExtra("force_launcher", true);
        startActivity(i);
        finishAffinity();
        android.os.Process.killProcess(android.os.Process.myPid());
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            applyImmersiveMode();
        } else if (touchOverlay != null) {
            touchOverlay.releaseAll();
        }
    }

    @Override
    protected void onDestroy() {
        safeSetGamePaused(false);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU && backCallback != null) {
            try {
                getOnBackInvokedDispatcher().unregisterOnBackInvokedCallback(backCallback);
            } catch (Exception ignored) {}
        }
        super.onDestroy();
    }

    @Override
    protected String[] getLibraries() {
        /* Single zero-game-code libmain.so containing SDL3, unified TRG+ImGui launcher, AOT builder, and dcpgpu. */
        return new String[] { "main" };
    }

    @Override
    protected String[] getArguments() {
        return new String[] { resolveBaseDir().getAbsolutePath() };
    }
}
