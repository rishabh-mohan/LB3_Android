package com.rishabh.lb3;

import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.os.Build;
import android.os.Bundle;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;
import android.view.Display;
import android.view.View;
import android.view.Window;
import android.view.WindowManager;

import org.libsdl.app.SDLActivity;

import java.io.File;

/**
 * Clean-room SDL2 launcher activity for lb3-clean.
 * Exports runtime paths and Perf/Eco flavor settings to native code before
 * native libraries load, and configures fullscreen cutout/refresh-rate policy.
 */
public class GameActivity extends SDLActivity {

    private static final String TAG = "LB3_ACTIVITY";

    @Override
    protected String[] getLibraries() {
        return new String[] {
            "vk_loader",
            "SDL2",
            "dxvk_d3d9",
            "lb3clean"
        };
    }

    @Override
    protected String getMainSharedObject() {
        return getContext().getApplicationInfo().nativeLibraryDir + "/liblb3clean.so";
    }

    @Override
    public void setOrientationBis(int w, int h, boolean resizable, String hint) {
        // Keep game locked strictly to sensorLandscape; prevent SDL_WINDOW_RESIZABLE /
        // empty hint from promoting Activity to SCREEN_ORIENTATION_FULL_USER (portrait).
        setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE);
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        exportRuntimeEnvironment();
        super.onCreate(savedInstanceState);
        configureWindow();
        setWindowStyle(true);
        applyImmersiveMode();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            applyImmersiveMode();
        }
    }

    private void exportRuntimeEnvironment() {
        String nativeDir = getApplicationInfo().nativeLibraryDir;
        if (nativeDir != null && !nativeDir.endsWith("/")) {
            nativeDir = nativeDir + "/";
        }

        File extDir = getExternalFilesDir(null);
        if (extDir == null) {
            extDir = getFilesDir();
        }
        if (extDir != null && !extDir.exists()) {
            //noinspection ResultOfMethodCallIgnored
            extDir.mkdirs();
        }

        File cacheDir = getCacheDir();

        setEnvSafe("LB3_NATIVE_LIB_DIR", nativeDir);
        setEnvSafe("LB3_EXT_FILES_DIR", extDir != null ? extDir.getAbsolutePath() : "");
        setEnvSafe("LB3_CACHE_DIR", cacheDir != null ? cacheDir.getAbsolutePath() : "");
        setEnvSafe("LB3_ECO_MODE", BuildConfig.ECO_MODE ? "1" : "0");
        setEnvSafe("LB3_ECO_ACTIVE", BuildConfig.ECO_MODE ? "1" : "0");
        setEnvSafe("LB3_DEFAULT_FPS_CAP", String.valueOf(BuildConfig.DEFAULT_FPS_CAP));

        Intent intent = getIntent();
        if (intent != null) {
            if (intent.getBooleanExtra("debug_hud", false)) {
                setEnvSafe("LB3_DEBUG_HUD", "1");
                setEnvSafe("LB3_SHOW_FPS", "1");
            }
            if (intent.getBooleanExtra("debug_scenes", false)) {
                setEnvSafe("LB3_DEBUG_SCENES", "1");
            }
            if (intent.getBooleanExtra("debug_rec", false)) {
                setEnvSafe("LB3_DEBUG_REC", "1");
            }
            int capOverride = intent.getIntExtra("fps_cap", -1);
            if (capOverride >= 0) {
                setEnvSafe("LB3_FPS_CAP", String.valueOf(capOverride));
            }
        }
    }

    private static void setEnvSafe(String name, String value) {
        if (value == null) {
            return;
        }
        try {
            Os.setenv(name, value, true);
        } catch (ErrnoException e) {
            Log.w(TAG, "Failed to set environment variable " + name, e);
        }
    }

    private void configureWindow() {
        Window window = getWindow();
        if (window == null) {
            return;
        }

        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        WindowManager.LayoutParams lp = window.getAttributes();
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            lp.layoutInDisplayCutoutMode =
                WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
        }
        lp.preferredRefreshRate = selectPreferredRefreshRate();
        window.setAttributes(lp);
    }

    @SuppressWarnings("deprecation")
    private float selectPreferredRefreshRate() {
        // Eco mode targets 30 FPS which paces evenly at 60 Hz with low display power.
        if (BuildConfig.ECO_MODE) {
            return 60.0f;
        }

        Display display = (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R)
            ? getDisplay()
            : getWindowManager().getDefaultDisplay();
        if (display == null) {
            return 60.0f;
        }

        float bestRate = display.getRefreshRate();
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
            Display.Mode current = display.getMode();
            int curW = current != null ? current.getPhysicalWidth() : 0;
            int curH = current != null ? current.getPhysicalHeight() : 0;
            for (Display.Mode mode : display.getSupportedModes()) {
                if ((curW == 0 || (mode.getPhysicalWidth() == curW && mode.getPhysicalHeight() == curH))
                        && mode.getRefreshRate() > bestRate) {
                    bestRate = mode.getRefreshRate();
                }
            }
        }
        return bestRate >= 59.0f ? bestRate : 60.0f;
    }

    @SuppressWarnings("deprecation")
    private void applyImmersiveMode() {
        Window window = getWindow();
        if (window == null) {
            return;
        }
        View decor = window.getDecorView();
        if (decor == null) {
            return;
        }
        decor.setSystemUiVisibility(
            View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
            | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
            | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
            | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
            | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
            | View.SYSTEM_UI_FLAG_FULLSCREEN
        );
    }
}
