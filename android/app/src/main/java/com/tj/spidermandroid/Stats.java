package com.tj.spidermandroid;

import android.os.SystemClock;

/**
 * The performance figures shown by the FPS counter (StatsView): frames presented per second, the busiest
 * thread's CPU use (one core = 100%: the game is limited by its main thread), the GPU's busy percentage (kgsl,
 * where the device exposes it) and the device memory in use (all apps, GPU memory included) as a share of RAM. FPS is the average
 * over the last ~2 s (5 samples), generated frames (frame generation) included.
 * sample() is called about twice a second; it returns null until two samples exist.
 */
final class Stats {
    private int dev0, sc0;
    private long t0;
    // FPS over the last ~2 s of samples (frames presented, generated frames included), not one 0.5 s step
    private static final int HIST = 5;
    private final long[] histT = new long[HIST];
    private final int[] histF = new int[HIST];
    private int histN, histI;
    private final long memTotal = memTotal();
    private final long clk = clkTck();
    private final java.util.HashMap<Integer, Long> threadTicks = new java.util.HashMap<>();

    void reset() { t0 = 0; histN = 0; histI = 0; threadTicks.clear(); }

    /** { "60 FPS", "CPU 85%", "GPU 99%", "RAM: 31%", "RAMa: 1125mb", "RAMb: 750mb" }, or null on the first call after reset(). */
    String[] sample() {
        long pc = Native.presentCounts();
        int dev = (int) (pc >>> 32), sc = (int) pc;
        long now = SystemClock.uptimeMillis();
        long ct = busiestThreadTicks();
        String[] out = null;
        // frames so far by the busier counter (device or swap-chain presents)
        int frames = Math.max(dev, sc);
        histT[histI] = now; histF[histI] = frames; histI = (histI + 1) % HIST; if (histN < HIST) histN++;
        if (t0 != 0 && now > t0) {
            float secs = (now - t0) / 1000f;
            int oldest = (histI - histN + HIST) % HIST;
            long dt = now - histT[oldest];
            int fps = dt > 0 ? Math.round((frames - histF[oldest]) * 1000f / dt) : 0;
            int cpu = ct >= 0 ? Math.min(100, Math.round(100f * ct / clk / secs)) : -1;
            int gpu = gpuBusy(), ram = ramPercent();
            // 0.1.121 (TJ): RAM: device share; RAMa: what the game really holds in RAM (its resident pages, page-file
            // pages that are in memory included, plus its GPU memory, which is RAM on a phone); RAMb: how much of the
            // game's memory the page file holds on storage (the file's allocated size)
            long rss = rssBytes(), gpuB = Native.gpuBytes(), pfB = Native.pageFileBytes();
            out = new String[] { fps + " FPS", "CPU " + pct(cpu), "GPU " + pct(gpu), "RAM: " + pct(ram),
                                 "RAMa: " + (rss >= 0 ? ((rss + Math.max(0, gpuB)) >> 20) + "mb" : "--"),
                                 "RAMb: " + (pfB >= 0 ? (pfB >> 20) + "mb" : "--") };
        }
        t0 = now; dev0 = dev; sc0 = sc;
        return out;
    }

    private static String pct(int v) { return v >= 0 ? v + "%" : "--"; }

    /** This process's resident memory (VmRSS) in bytes, -1 if unreadable. */
    private static long rssBytes() {
        try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader("/proc/self/status"))) {
            for (String l; (l = r.readLine()) != null; )
                if (l.startsWith("VmRSS:")) return Long.parseLong(l.replaceAll("[^0-9]", "")) * 1024;
        } catch (Throwable ignored) { }
        return -1;
    }

    /** Device RAM in bytes (MemTotal), 0 if unreadable. */
    private static long memTotal() {
        try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader("/proc/meminfo"))) {
            for (String l; (l = r.readLine()) != null; )
                if (l.startsWith("MemTotal:")) return Long.parseLong(l.replaceAll("[^0-9]", "")) * 1024;
        } catch (Throwable ignored) { }
        return 0;
    }

    /** Device memory in use (MemTotal - MemAvailable) as a percentage, -1 if unreadable. This is what
     *  Android's low-memory killer watches; the game's GPU memory is the same RAM on a phone but is not in
     *  the process's resident size, so a per-process figure badly understated it. */
    private int ramPercent() {
        long total = 0, avail = -1;
        try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader("/proc/meminfo"))) {
            for (String l; (l = r.readLine()) != null; ) {
                if (l.startsWith("MemTotal:")) total = Long.parseLong(l.replaceAll("[^0-9]", ""));
                else if (l.startsWith("MemAvailable:")) avail = Long.parseLong(l.replaceAll("[^0-9]", ""));
                if (total > 0 && avail >= 0) break;
            }
        } catch (Throwable t) { return -1; }
        if (total <= 0 || avail < 0) return -1;
        return (int) Math.min(100, Math.round(100.0 * (total - avail) / total));
    }

    private static long clkTck() {
        try { return android.system.Os.sysconf(android.system.OsConstants._SC_CLK_TCK); } catch (Throwable t) { return 100; }
    }

    /** Busiest thread's CPU time since the last call, in clock ticks; -1 if unreadable. */
    private long busiestThreadTicks() {
        long best = 0;
        java.io.File[] tasks = new java.io.File("/proc/self/task").listFiles();
        if (tasks == null) return -1;
        java.util.HashMap<Integer, Long> seen = new java.util.HashMap<>();
        for (java.io.File t : tasks) {
            try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader(new java.io.File(t, "stat")))) {
                String l = r.readLine(); int e = l.lastIndexOf(')'); String[] f = l.substring(e + 2).split(" ");
                long v = Long.parseLong(f[11]) + Long.parseLong(f[12]);   // utime + stime
                int tid = Integer.parseInt(t.getName());
                Long prev = threadTicks.get(tid);
                if (prev != null && v - prev > best) best = v - prev;
                seen.put(tid, v);
            } catch (Throwable ignored) { }
        }
        threadTicks.clear(); threadTicks.putAll(seen);
        return best;
    }

    /** Adreno/kgsl GPU busy percentage, -1 if the device does not expose it to apps. */
    private static int gpuBusy() {
        String[] paths = {"/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage", "/sys/class/kgsl/kgsl-3d0/gpubusy",
                          "/sys/kernel/gpu/gpu_busy"};
        for (String p : paths) {
            try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader(p))) {
                String l = r.readLine(); if (l == null) continue; l = l.trim().replace("%", "");
                String[] f = l.split("\\s+");
                if (f.length >= 2) {   // gpubusy: "busy total"
                    long b = Long.parseLong(f[0]), t = Long.parseLong(f[1]);
                    if (t > 0) return (int) Math.min(100, Math.round(100.0 * b / t));
                    continue;
                }
                return Math.max(0, Math.min(100, Integer.parseInt(f[0])));
            } catch (Throwable ignored) { }
        }
        return -1;
    }
}
