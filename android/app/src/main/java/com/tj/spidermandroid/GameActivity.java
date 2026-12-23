package com.tj.spidermandroid;

import android.app.ActivityManager;
import android.app.ApplicationExitInfo;
import android.content.Context;
import android.graphics.Color;
import android.hardware.display.DisplayManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.view.Display;
import android.view.KeyEvent;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.RelativeLayout;
import java.io.File;
import java.io.FileWriter;
import java.util.Date;
import java.util.List;
import org.libsdl.app.SDLActivity;

/** The game: SDL's activity with the Spider-Man libraries, controller events, the GPU driver environment, the FPS
 *  counter and the launch log. StartActivity starts it with the extras "game" (the checked game folder) and
 *  "driver_dir" / "driver_lib" (the GPU driver from the zip in that folder, empty for the system's). */
public class GameActivity extends SDLActivity {
    /** The game is running in this process: StartActivity goes straight back to it. */
    static volatile boolean sRunning;

    @Override
    protected String[] getLibraries() {
        return new String[] { "SDL2", "dxvk_d3d11", "main" };
    }

    /* argv[1] = game folder */
    @Override
    protected String[] getArguments() {
        String game = getIntent().getStringExtra("game");
        return game == null ? new String[0] : new String[] { game };
    }

    private StatsView stats;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        LaunchLog.fallback(this);
        LaunchLog.open(getIntent() != null ? getIntent().getStringExtra("game") : null);
        LaunchLog.line("game activity onCreate (" + (savedInstanceState != null ? "re-created by Android" : "new") + ")");
        sRunning = true;
        saveLastExit();
        setDriverEnv();
        windowTweaks();
        super.onCreate(savedInstanceState);
        if (mBrokenLibraries || mLayout == null) return;
        // StartActivity runs the copy-protection checks; libmain's nInit additionally
        // self-verifies the APK signing certificate (jni64.c).
        Native.init();
        stats = new StatsView(this);
        mLayout.addView(stats, new RelativeLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
    }

    /* 0.25: the frame cap is a plain limiter (d3d12_bridge.c FRAME_CAP),
     * so nothing here switches display modes any more. */
    private void windowTweaks() {
        try {
            WindowManager.LayoutParams lp = getWindow().getAttributes();
            lp.layoutInDisplayCutoutMode = Build.VERSION.SDK_INT >= 30
                    ? WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS
                    : WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
            pinRefreshRate(lp);
            getWindow().setAttributes(lp);
            getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
            watchRefreshRate();

            // Lay out edge-to-edge from the very first frame. SDLActivity only
            // applies its immersive / hide-navigation flags on a later window-
            // focus change, so without this the SDL surface is first measured at
            // the smaller (navigation-bar-inset) size. On a non-16:9 screen that
            // leaves a black bar along the bottom that covers part of the game,
            // and it only clears once an app switch (exit +
            // resume) forces a relayout at the full display size. Requesting the
            // LAYOUT_FULLSCREEN | LAYOUT_HIDE_NAVIGATION flags here (windowTweaks
            // runs before super.onCreate() builds the SDL layout/surface) makes
            // the first layout already span the whole display, so the bar never
            // appears. SDL re-applies the same flag set on focus change, so this
            // is idempotent, not a conflict.
            getWindow().addFlags(WindowManager.LayoutParams.FLAG_FULLSCREEN);
            hideSystemBars();
        } catch (Throwable ignored) {
        }
    }

    /* Ask for the display's highest refresh rate at the current resolution.
     * Without a request, phones with adaptive refresh (LTPO / "smooth display")
     * pick the rate from their own content heuristics. With vsync off they can
     * settle on a low rate while the game still presents 30+ times a second:
     * the FPS counter reads 30, but the screen only shows ~10 new frames.
     * Screen recording or leaving the app makes the phone pick the rate again,
     * which is why those cleared it. */
    private void pinRefreshRate(WindowManager.LayoutParams lp) {
        try {
            Display d = getWindowManager().getDefaultDisplay();
            Display.Mode cur = d.getMode(), best = cur;
            for (Display.Mode m : d.getSupportedModes())
                if (m.getPhysicalWidth() == cur.getPhysicalWidth()
                        && m.getPhysicalHeight() == cur.getPhysicalHeight()
                        && m.getRefreshRate() > best.getRefreshRate() + 0.5f)
                    best = m;
            lp.preferredDisplayModeId = best.getModeId();
            if (Build.VERSION.SDK_INT >= 30) lp.preferredRefreshRate = best.getRefreshRate();
            LaunchLog.line("display: " + cur.getRefreshRate() + " Hz now, asking for mode "
                    + best.getModeId() + " (" + best.getRefreshRate() + " Hz)");
        } catch (Throwable ignored) {
        }
    }

    /* Log refresh-rate changes while the game runs (first 40), so a log shows
     * whether the phone dropped the rate when the game stuttered. */
    private int mRateLogs;
    private float mLastRate;
    private void watchRefreshRate() {
        try {
            final DisplayManager dm = (DisplayManager) getSystemService(Context.DISPLAY_SERVICE);
            mLastRate = getWindowManager().getDefaultDisplay().getRefreshRate();
            dm.registerDisplayListener(new DisplayManager.DisplayListener() {
                @Override public void onDisplayAdded(int id) {}
                @Override public void onDisplayRemoved(int id) {}
                @Override public void onDisplayChanged(int id) {
                    if (id != Display.DEFAULT_DISPLAY || mRateLogs >= 40) return;
                    Display d = dm.getDisplay(id);
                    if (d == null) return;
                    float r = d.getRefreshRate();
                    if (Math.abs(r - mLastRate) < 0.5f) return;
                    mLastRate = r; mRateLogs++;
                    LaunchLog.line("display: refresh rate now " + r + " Hz");
                }
            }, new Handler(Looper.getMainLooper()));
        } catch (Throwable ignored) {
        }
    }

    /* Hide the status and navigation bars (immersive). The game draws under
     * the whole screen, so a nav bar left showing is the black bar along the
     * bottom with the game continuing underneath it. The flags set in onCreate
     * are cleared whenever the bars show again (a toast, any focus change), and SDL itself does not re-apply them on
     * focus, so this runs again on resume and on every focus gain. */
    private void hideSystemBars() {
        try {
            View decor = getWindow().getDecorView();
            // The old Holo fullscreen theme paints the navigation bar area BLACK,
            // so whenever Android keeps that area (the gesture handle), it shows
            // as a black strip with the white line. Make the bar transparent and
            // stop Android adding its own contrast scrim, so the game shows
            // through even then.
            getWindow().addFlags(WindowManager.LayoutParams.FLAG_DRAWS_SYSTEM_BAR_BACKGROUNDS);
            getWindow().clearFlags(WindowManager.LayoutParams.FLAG_TRANSLUCENT_NAVIGATION);
            getWindow().setNavigationBarColor(Color.TRANSPARENT);
            getWindow().setStatusBarColor(Color.TRANSPARENT);
            if (Build.VERSION.SDK_INT >= 29) {
                getWindow().setNavigationBarContrastEnforced(false);
                getWindow().setStatusBarContrastEnforced(false);
            }
            if (Build.VERSION.SDK_INT >= 28) {
                getWindow().setNavigationBarDividerColor(Color.TRANSPARENT);
            }
            if (Build.VERSION.SDK_INT >= 30) {
                getWindow().setDecorFitsSystemWindows(false);
                android.view.WindowInsetsController ic = decor.getWindowInsetsController();
                if (ic != null) {
                    ic.hide(android.view.WindowInsets.Type.systemBars());
                    ic.setSystemBarsBehavior(android.view.WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
                }
            }
            decor.setSystemUiVisibility(
                    View.SYSTEM_UI_FLAG_FULLSCREEN |
                    View.SYSTEM_UI_FLAG_HIDE_NAVIGATION |
                    View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY |
                    View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN |
                    View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION |
                    View.SYSTEM_UI_FLAG_LAYOUT_STABLE);
        } catch (Throwable ignored) {
        }
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            hideSystemBars();
            // The bars are drawn over a transparent window now, so there is no
            // delayed re-hide / bar re-capture any more (it flashed the bars).
            View decor = getWindow().getDecorView();
            decor.postDelayed(this::checkSurfaceCoversScreen, 1200);
            decor.postDelayed(this::checkSurfaceCoversScreen, 3500);
        }
    }

    /* The bottom-bar fix. On first launch the game's drawing surface can stay
     * at the size it was given while the navigation bar was still
     * reserved, leaving a black strip (with the gesture line) along the bottom;
     * leaving the app and coming back always cleared it, because that rebuilds
     * the surface at the full size. Here: if the surface is smaller than the
     * real screen, lay the window out again and, if that doesn't grow it,
     * rebuild the surface once (the same thing an app switch does; the screen
     * blinks once). Sizes are written to the log either way. */
    private int surfaceFixes;
    private void checkSurfaceCoversScreen() {
        try {
            if (mSurface == null || !hasWindowFocus()) return;
            View decor = getWindow().getDecorView();
            android.graphics.Point real = new android.graphics.Point();
            getWindowManager().getDefaultDisplay().getRealSize(real);
            int sw = mSurface.getWidth(), sh = mSurface.getHeight();
            int[] at = new int[2];
            mSurface.getLocationOnScreen(at);
            boolean short_ = sw > 0 && sh > 0 && (at[0] + sw < real.x - 4 || at[1] + sh < real.y - 4);
            String bars = "";
            boolean navShown = false;
            if (Build.VERSION.SDK_INT >= 30 && decor.getRootWindowInsets() != null) {
                android.view.WindowInsets wi = decor.getRootWindowInsets();
                navShown = wi.isVisible(android.view.WindowInsets.Type.navigationBars());
                android.graphics.Insets ni = wi.getInsetsIgnoringVisibility(android.view.WindowInsets.Type.navigationBars());
                bars = ", nav bar " + (navShown ? "SHOWN" : "hidden") + " (size " + ni.left + "/" + ni.top + "/" + ni.right + "/" + ni.bottom + ")"
                        + ", status bar " + (wi.isVisible(android.view.WindowInsets.Type.statusBars()) ? "SHOWN" : "hidden");
            }
            // What the hardware really is, as opposed to the bounds Android gives
            // this app (getRealSize reports the app's bounds when Android has
            // boxed it in): the display's physical mode and the largest window
            // this app could have.
            String phys = "";
            try {
                Display dsp = getWindowManager().getDefaultDisplay();
                Display.Mode m = dsp.getMode();
                phys = ", display #" + dsp.getDisplayId() + " physical " + m.getPhysicalWidth() + "x" + m.getPhysicalHeight();
                if (Build.VERSION.SDK_INT >= 30) {
                    android.graphics.Rect mx = getWindowManager().getMaximumWindowMetrics().getBounds();
                    android.graphics.Rect cur = getWindowManager().getCurrentWindowMetrics().getBounds();
                    phys += ", max window " + mx.width() + "x" + mx.height() + ", current window " + cur.toShortString();
                }
                if (Build.VERSION.SDK_INT >= 24) phys += isInMultiWindowMode() ? ", MULTI-WINDOW" : "";
            } catch (Throwable ignored) {
            }
            Native.note("screen " + real.x + "x" + real.y + phys + ", window " + decor.getWidth() + "x" + decor.getHeight()
                    + ", game surface " + sw + "x" + sh + " at " + at[0] + "," + at[1] + bars
                    + ", ui flags 0x" + Integer.toHexString(decor.getSystemUiVisibility())
                    + (short_ ? " (short: rebuilding)" : " (covers the screen)"));
            if (!short_ || surfaceFixes >= 2) return;
            surfaceFixes++;
            hideSystemBars();
            decor.requestLayout();
            if (mLayout != null) mLayout.requestLayout();
            final SurfaceView sv = mSurface;
            decor.postDelayed(() -> {
                try {
                    if (sv.getHeight() >= real.y - 4 && sv.getWidth() >= real.x - 4) return;  // relayout was enough
                    sv.setVisibility(View.GONE);
                    sv.postDelayed(() -> sv.setVisibility(View.VISIBLE), 120);
                } catch (Throwable ignored) {
                }
            }, 250);
        } catch (Throwable ignored) {
        }
    }

    @Override
    protected void onResume() {
        super.onResume();
        hideSystemBars();
        if (stats != null) stats.start();
    }

    @Override
    protected void onPause() {
        if (stats != null) stats.stop();
        RawPad.release();
        super.onPause();
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        // Every controller button also goes straight to the game's pad state
        // so a pad SDL
        // doesn't pick up still works. Not consumed: SDL gets it too.
        if (isPadKey(event) && event.getRepeatCount() == 0) {
            int a = event.getAction();
            if (a == KeyEvent.ACTION_DOWN) Native.padKey(event.getKeyCode(), true);
            else if (a == KeyEvent.ACTION_UP) Native.padKey(event.getKeyCode(), false);
        }
        return super.dispatchKeyEvent(event);
    }

    private static boolean isPadKey(KeyEvent e) {
        int src = e.getSource(), k = e.getKeyCode();
        boolean padSrc = (src & android.view.InputDevice.SOURCE_GAMEPAD) == android.view.InputDevice.SOURCE_GAMEPAD
                || (src & android.view.InputDevice.SOURCE_JOYSTICK) == android.view.InputDevice.SOURCE_JOYSTICK;
        if (KeyEvent.isGamepadButton(k)) return true;
        return padSrc && k != KeyEvent.KEYCODE_BACK;   // d-pad keys etc. from a pad
    }

    @Override
    public boolean dispatchGenericMotionEvent(android.view.MotionEvent ev) {
        if ((ev.getSource() & android.view.InputDevice.SOURCE_CLASS_JOYSTICK) != 0) RawPad.axes(ev);
        return super.dispatchGenericMotionEvent(ev);
    }

    /* The GPU driver from the zip in the game folder: DXVK reads these before
     * it loads Vulkan, and loads the driver through adrenotools. */
    private void setDriverEnv() {
        String dir = getIntent().getStringExtra("driver_dir"), lib = getIntent().getStringExtra("driver_lib");
        try {
            android.system.Os.setenv("LB_DRIVER_DIR", dir == null ? "" : dir, true);
            android.system.Os.setenv("LB_DRIVER_LIB", lib == null ? "" : lib, true);
            android.system.Os.setenv("LB_HOOK_DIR", getApplicationInfo().nativeLibraryDir + "/", true);
            File tmp = new File(getCacheDir(), "driver_tmp");
            tmp.mkdirs();
            android.system.Os.setenv("LB_DRIVER_TMP", tmp.getPath() + "/", true);
            // compiled pipelines kept across launches (dxvk_pipecache.cpp)
            File shaders = new File(getFilesDir(), "shadercache");
            shaders.mkdirs();
            android.system.Os.setenv("LB_PIPECACHE_DIR", shaders.getPath(), true);
        } catch (Exception ignored) {
        }
    }

    @Override
    protected void onDestroy() {
        sRunning = false;
        super.onDestroy();
    }

    /* Why the previous run ended (crash, low memory kill, ...), kept in
     * files/last_exit.txt since log.txt is replaced on every launch. */
    private void saveLastExit() {
        if (Build.VERSION.SDK_INT < 30) return;
        try {
            ActivityManager am = (ActivityManager) getSystemService(ACTIVITY_SERVICE);
            List<ApplicationExitInfo> l = am.getHistoricalProcessExitReasons(null, 0, 3);
            String game = getIntent().getStringExtra("game");
            File dir = game != null ? new File(game, "port") : null;
            if (dir != null) dir.mkdirs();
            if (l.isEmpty() || dir == null) return;
            try (FileWriter w = new FileWriter(new File(dir, "last_exit.txt"))) {
                for (ApplicationExitInfo e : l) {
                    w.write(new Date(e.getTimestamp()) + ": reason " + reasonName(e.getReason())
                            + " status " + e.getStatus() + " importance " + e.getImportance()
                            + " pss " + e.getPss() / 1024 + "MB rss " + e.getRss() / 1024 + "MB"
                            + " desc " + e.getDescription() + "\n");
                }
                ActivityManager.MemoryInfo mi = new ActivityManager.MemoryInfo();
                am.getMemoryInfo(mi);
                w.write("device RAM " + mi.totalMem / (1 << 20) + "MB, available now " + mi.availMem / (1 << 20)
                        + "MB, low-memory threshold " + mi.threshold / (1 << 20) + "MB\n");
            }
        } catch (Exception ignored) {
        }
    }

    private static String reasonName(int r) {
        switch (r) {
        case ApplicationExitInfo.REASON_LOW_MEMORY: return "LOW_MEMORY";
        case ApplicationExitInfo.REASON_CRASH: return "CRASH_JAVA";
        case ApplicationExitInfo.REASON_CRASH_NATIVE: return "CRASH_NATIVE";
        case ApplicationExitInfo.REASON_SIGNALED: return "SIGNALED";
        case ApplicationExitInfo.REASON_ANR: return "ANR";
        case ApplicationExitInfo.REASON_EXIT_SELF: return "EXIT_SELF";
        case ApplicationExitInfo.REASON_USER_REQUESTED: return "USER_REQUESTED";
        case ApplicationExitInfo.REASON_EXCESSIVE_RESOURCE_USAGE: return "EXCESSIVE_RESOURCE_USAGE";
        case ApplicationExitInfo.REASON_OTHER: return "OTHER";
        default: return "code " + r;
        }
    }
}
