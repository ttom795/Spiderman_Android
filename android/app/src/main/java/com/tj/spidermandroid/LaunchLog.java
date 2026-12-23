package com.tj.spidermandroid;

import android.app.Activity;
import android.content.Context;
import android.os.Build;
import android.os.SystemClock;
import android.system.Os;
import android.system.OsConstants;
import java.io.File;
import java.io.FileOutputStream;
import java.nio.charset.StandardCharsets;

/**
 * Launch log, Java side.
 *
 * log.txt is created when the app starts, from Java, before libmain.so is loaded ({@link #boot}, called by
 * StartActivity), so a phone that dies while loading the native library still leaves a log. The file is
 * &lt;game&gt;/port/log.txt once a game folder is remembered; when that folder is unknown or cannot be written,
 * Android/data/com.tj.spidermandroid/files/log.txt, then the private files dir. The chosen path is written to
 * &lt;files&gt;/log_path.txt so the native side (start_log.c) appends to the same file. Every line is opened,
 * written, fsync'd and closed on its own: it is on disk before the next step runs.
 * The game activity and SDL's Java code append "[java]" lines; native main() appends after them.
 */
public final class LaunchLog {
    private static File sFile;
    private static File sFallback;   // Android/data/<pkg>/files/log.txt (no permission needed)
    private static final long T0 = SystemClock.elapsedRealtime();

    private LaunchLog() { }

    private static boolean write(File f, String s, boolean append) {
        try {
            File d = f.getParentFile();
            if (d != null) d.mkdirs();
            try (FileOutputStream o = new FileOutputStream(f, append)) {
                o.write(s.getBytes(StandardCharsets.UTF_8));
                o.flush();
                try { o.getFD().sync(); } catch (Throwable ignored) { }
            }
            return true;
        } catch (Throwable t) {
            return false;
        }
    }

    private static String stamp(String tag) {
        return "[" + tag + " +" + (SystemClock.elapsedRealtime() - T0) + "ms " + Thread.currentThread().getName() + "] ";
    }

    private static File extFallback(Context c) {
        try { File d = c.getExternalFilesDir(null); if (d != null) return new File(d, "log.txt"); } catch (Throwable ignored) { }
        return new File(c.getFilesDir(), "log.txt");
    }

    /** App start (StartActivity.onCreate, before libmain.so loads): start a new log.txt (no log_prev.txt since 0.50.45). */
    public static synchronized void boot(Activity a) {
        sFallback = extFallback(a);
        String folder = StartActivity.savedFolder(a);
        java.util.ArrayList<File> cand = new java.util.ArrayList<>();
        if (folder != null) cand.add(new File(new File(folder, "port"), "log.txt"));
        cand.add(sFallback);
        cand.add(new File(a.getFilesDir(), "log.txt"));
        String head = stamp("boot") + "==== Spider-Man Recompiled " + BuildConfig.VERSION_NAME + " (build " + BuildConfig.VERSION_CODE
                + ") log: app process started ====\n";
        sFile = null;
        for (File f : cand) {
            new File(f.getParentFile(), "log_prev.txt").delete();   /* leftover from 0.50.41-0.50.44 */
            if (write(f, head, false)) { sFile = f; break; }
        }
        if (sFile == null) return;
        write(new File(a.getFilesDir(), "log_path.txt"), sFile.getAbsolutePath() + "\n", false);
        line("boot", "log file: " + sFile.getAbsolutePath() + (folder == null ? " (no game folder chosen yet)"
                : sFile.getAbsolutePath().startsWith(folder) ? "" : " (game folder " + folder + " could not be written)"));
        line("boot", "device: " + Build.MANUFACTURER + " " + Build.MODEL + " (" + Build.DEVICE + "), SoC "
                + (Build.VERSION.SDK_INT >= 31 ? Build.SOC_MANUFACTURER + " " + Build.SOC_MODEL : Build.HARDWARE)
                + ", Android " + Build.VERSION.RELEASE + " (API " + Build.VERSION.SDK_INT + "), ABIs "
                + String.join(",", Build.SUPPORTED_ABIS));
        try { line("boot", "page size " + Os.sysconf(OsConstants._SC_PAGESIZE) + ", build " + Build.FINGERPRINT); } catch (Throwable ignored) { }
        try {
            File lib = new File(a.getApplicationInfo().nativeLibraryDir, "libmain.so");
            line("boot", "native libraries: " + a.getApplicationInfo().nativeLibraryDir + " (libmain.so "
                    + (lib.exists() ? lib.length() + " bytes" : "MISSING") + ")");
            Runtime rt = Runtime.getRuntime();
            line("boot", "Java heap max " + (rt.maxMemory() >> 20) + " MB");
        } catch (Throwable ignored) {
        }
        lastExits(a);
        startTimes(a);
    }

    /**
     * 2026-12-02: why the previous runs of the app ended, from Android itself (ApplicationExitInfo, Android 11+),
     * written at every app open. The game activity only recorded this once the game had started again (into
     * port/last_exit.txt), so a game that closed before any of its own code ran left nothing.
     * Opening the app again after such a close puts the reason (crash, native crash and signal, killed
     * for memory, exit) in this log.txt, and the crash report Android kept is saved next to it as
     * last_crash_N.pb (native tombstone, protobuf) or last_crash_N.txt (Java stack / ANR trace).
     */
    /**
     * How long the previous starts took, from Android 15's start records (ApplicationStartInfo,
     * API 35; read by reflection because the app compiles against SDK 34): from the tap
     * (LAUNCH) to the process fork, the app's onCreate and the first frame, in ms.
     */
    private static void startTimes(Activity a) {
        if (Build.VERSION.SDK_INT < 35 || sFile == null) return;
        try {
            android.app.ActivityManager am = (android.app.ActivityManager) a.getSystemService(Context.ACTIVITY_SERVICE);
            Object l = am.getClass().getMethod("getHistoricalProcessStartReasons", int.class).invoke(am, 3);
            if (!(l instanceof java.util.List) || ((java.util.List<?>) l).isEmpty()) return;
            String[] names = { "launch", "fork", "app created", "app onCreate", "bind app", "first frame", "surface", "reportFullyDrawn" };
            for (Object si : (java.util.List<?>) l) {
                java.util.Map<?, ?> ts = (java.util.Map<?, ?>) si.getClass().getMethod("getStartupTimestamps").invoke(si);
                Object st = si.getClass().getMethod("getStartType").invoke(si);
                if (ts == null || ts.isEmpty()) continue;
                Long t0 = (Long) ts.get(0);                               /* START_TIMESTAMP_LAUNCH, ns */
                StringBuilder b = new StringBuilder("previous start (type " + st + "):");
                java.util.TreeMap<Integer, Long> sorted = new java.util.TreeMap<>();
                for (java.util.Map.Entry<?, ?> e : ts.entrySet()) sorted.put((Integer) e.getKey(), (Long) e.getValue());
                for (java.util.Map.Entry<Integer, Long> e : sorted.entrySet()) {
                    int k = e.getKey();
                    String n = k >= 0 && k < names.length ? names[k] : "#" + k;
                    b.append(' ').append(n).append(' ').append(t0 != null ? (e.getValue() - t0) / 1000000 + "ms" : "?");
                }
                line("boot", b.toString());
            }
        } catch (Throwable t) {
            line("boot", "start timing: not available (" + t.getClass().getSimpleName() + ")");
        }
    }

    private static void lastExits(Activity a) {
        if (Build.VERSION.SDK_INT < 30 || sFile == null) return;
        try {
            android.app.ActivityManager am = (android.app.ActivityManager) a.getSystemService(Context.ACTIVITY_SERVICE);
            java.util.List<android.app.ApplicationExitInfo> l = am.getHistoricalProcessExitReasons(null, 0, 3);
            if (l == null || l.isEmpty()) { line("boot", "previous runs: none recorded by Android"); return; }
            int k = 0;
            for (android.app.ApplicationExitInfo e : l) {
                int r = e.getReason();
                line("boot", "previous run ended " + new java.util.Date(e.getTimestamp()) + ": " + reason(r)
                        + " (status/signal " + e.getStatus() + ", process " + e.getProcessName() + ", pid " + e.getPid()
                        + ", rss " + (e.getRss() >> 10) + " MB" + (e.getDescription() != null ? ", " + e.getDescription() : "")
                        + ")");
                if (r != android.app.ApplicationExitInfo.REASON_CRASH_NATIVE && r != android.app.ApplicationExitInfo.REASON_CRASH
                        && r != android.app.ApplicationExitInfo.REASON_ANR) continue;
                File out = new File(sFile.getParentFile(), "last_crash_" + k
                        + (r == android.app.ApplicationExitInfo.REASON_CRASH_NATIVE ? ".pb" : ".txt"));
                try (java.io.InputStream in = e.getTraceInputStream()) {
                    if (in == null) continue;
                    try (FileOutputStream o = new FileOutputStream(out)) {
                        byte[] b = new byte[65536];
                        int n;
                        while ((n = in.read(b)) > 0) o.write(b, 0, n);
                    }
                    line("boot", "  crash report saved as " + out.getAbsolutePath());
                    k++;
                } catch (Throwable t) {
                    line("boot", "  crash report could not be saved: " + t);
                }
            }
        } catch (Throwable t) {
            line("boot", "previous runs: could not be read (" + t + ")");
        }
    }

    private static String reason(int r) {
        switch (r) {
        case android.app.ApplicationExitInfo.REASON_CRASH_NATIVE: return "NATIVE CRASH";
        case android.app.ApplicationExitInfo.REASON_CRASH: return "JAVA CRASH";
        case android.app.ApplicationExitInfo.REASON_ANR: return "NOT RESPONDING (ANR)";
        case android.app.ApplicationExitInfo.REASON_SIGNALED: return "killed by a signal";
        case android.app.ApplicationExitInfo.REASON_LOW_MEMORY: return "killed for low memory";
        case android.app.ApplicationExitInfo.REASON_EXCESSIVE_RESOURCE_USAGE: return "killed for resource use";
        case android.app.ApplicationExitInfo.REASON_EXIT_SELF: return "the app exited itself";
        case android.app.ApplicationExitInfo.REASON_USER_REQUESTED: return "stopped by the user";
        case android.app.ApplicationExitInfo.REASON_USER_STOPPED: return "force-stopped by the user";
        case android.app.ApplicationExitInfo.REASON_INITIALIZATION_FAILURE: return "start-up failure";
        case android.app.ApplicationExitInfo.REASON_PERMISSION_CHANGE: return "killed after a permission change";
        case android.app.ApplicationExitInfo.REASON_DEPENDENCY_DIED: return "a dependency died";
        case android.app.ApplicationExitInfo.REASON_OTHER: return "other (system)";
        default: return "reason code " + r;
        }
    }

    /** gameDir: the folder holding Spider-Man.exe; null keeps whatever file the process already logs to. */
    public static synchronized void open(String gameDir) {
        if (gameDir == null) return;
        File f = new File(new File(gameDir, "port"), "log.txt");
        f.getParentFile().mkdirs();
        sFile = f;
    }

    /** Fallback for a process that never ran boot() (an activity re-created by Android). */
    public static synchronized void fallback(Context c) { if (sFallback == null) sFallback = extFallback(c); }

    private static void line(String tag, String what) {
        String s = stamp(tag) + what + "\n";
        if (sFile != null && write(sFile, s, true)) return;
        if (sFallback != null && !sFallback.equals(sFile)) {
            String note = sFile != null ? stamp(tag) + "(could not write " + sFile + "; logging here instead)\n" : "";
            if (write(sFallback, note + s, true)) sFile = sFallback;
        }
    }

    public static synchronized void line(String what) { line("java", what); }
}
