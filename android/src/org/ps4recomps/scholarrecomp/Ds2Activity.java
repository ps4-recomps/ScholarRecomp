package org.ps4recomps.scholarrecomp;

import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.provider.OpenableColumns;
import android.system.Os;
import android.util.Log;
import android.view.Display;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import org.libsdl.app.SDLActivity;

public class Ds2Activity extends SDLActivity {
    private static final String TAG = "DS2SotFS";
    private static final int REQ_PICK_PKG = 2001;
    private static final int REQ_PICK_DRIVER = 2002;

    private static native void nativeOnPkgPicked(int fd);
    private static native void nativeOnDriverPicked(String name, String err);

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
        if (requestCode == REQ_PICK_DRIVER) {
            if (resultCode != RESULT_OK || data == null || data.getData() == null) {
                nativeOnDriverPicked("", "");
                return;
            }
            final Uri uri = data.getData();
            new Thread(() -> {
                try {
                    File ext = getExternalFilesDir(null);
                    if (ext == null) ext = getFilesDir();
                    File drvDir = new File(ext, "driver");
                    if (!drvDir.exists()) drvDir.mkdirs();
                    File[] old = drvDir.listFiles();
                    if (old != null) {
                        for (File f : old) {
                            if (f.isFile() && f.getName().endsWith(".so")) f.delete();
                        }
                    }
                    String name = queryDisplayName(uri);
                    String installed = null;
                    try (InputStream is = getContentResolver().openInputStream(uri)) {
                        if (is == null) throw new IllegalStateException("Cannot read file");
                        if (name.toLowerCase().endsWith(".zip")) {
                            try (ZipInputStream zis = new ZipInputStream(is)) {
                                ZipEntry ze;
                                byte[] buf = new byte[65536];
                                while ((ze = zis.getNextEntry()) != null) {
                                    if (!ze.isDirectory() && ze.getName().endsWith(".so")) {
                                        String baseName = new File(ze.getName()).getName();
                                        File out = new File(drvDir, baseName);
                                        try (FileOutputStream fos = new FileOutputStream(out)) {
                                            int n;
                                            while ((n = zis.read(buf)) > 0) fos.write(buf, 0, n);
                                        }
                                        installed = baseName;
                                        break;
                                    }
                                }
                            }
                        } else if (name.toLowerCase().endsWith(".so")) {
                            File out = new File(drvDir, name);
                            byte[] buf = new byte[65536];
                            try (FileOutputStream fos = new FileOutputStream(out)) {
                                int n;
                                while ((n = is.read(buf)) > 0) fos.write(buf, 0, n);
                            }
                            installed = name;
                        }
                    }
                    if (installed == null) {
                        nativeOnDriverPicked("", "No .so driver found in selected file");
                    } else {
                        nativeOnDriverPicked(installed, "");
                    }
                } catch (Exception e) {
                    Log.e(TAG, "Driver install failed", e);
                    nativeOnDriverPicked("", e.getMessage() != null ? e.getMessage() : "Install failed");
                }
            }).start();
            return;
        }
        super.onActivityResult(requestCode, resultCode, data);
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
        File ext = getExternalFilesDir(null);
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
        } catch (Exception ignored) {}
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        applyImmersiveMode();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            applyImmersiveMode();
        }
    }

    @Override
    protected String[] getLibraries() {
        /* Single zero-game-code libmain.so containing SDL3, unified TRG+ImGui launcher, AOT builder, and dcpgpu. */
        return new String[] { "main" };
    }

    @Override
    protected String[] getArguments() {
        File ext = getExternalFilesDir(null);
        if (ext == null) {
            ext = getFilesDir();
        }
        if (!ext.exists()) {
            ext.mkdirs();
        }
        return new String[] { ext.getAbsolutePath() };
    }
}
