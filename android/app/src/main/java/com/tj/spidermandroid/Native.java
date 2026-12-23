package com.tj.spidermandroid;

/** The running game's native side (runtime/win64/jni64.c in libmain.so): controller events and the figures for
 *  the FPS counter. libmain is loaded by SDLActivity first. */
final class Native {
    private static boolean loaded;

    private Native() { }

    /** Call once the libraries are loaded. Refuses (ends the process) when the APK is not signed by the key it was built with. */
    static synchronized void init() {
        if (loaded) return;
        try {
            nInit();
            loaded = true;
        } catch (Throwable t) {
            loaded = false;
        }
    }

    /** Writes a line to the log. */
    static void note(String s) {
        if (!loaded) return;
        try { nNote(s); } catch (Throwable t) { /* ignore */ }
    }

    /** A controller button straight from Android (xinput.c u32_pad_raw_key). */
    static void padKey(int code, boolean down) {
        if (!loaded) return;
        try { nPadKey(code, down ? 1 : 0); } catch (Throwable t) { /* ignore */ }
    }

    /** Controller sticks/triggers straight from Android (xinput.c u32_pad_raw_axes). */
    static void padAxes(float lx, float ly, float rx, float ry, float lt, float rt) {
        if (!loaded) return;
        try { nPadAxes(lx, ly, rx, ry, lt, rt); } catch (Throwable t) { /* ignore */ }
    }

    /** Frames presented so far: device Present count (high 32 bits), swap-chain Present (low). */
    static long presentCounts() {
        if (!loaded) return 0;
        try { return nPresentCounts(); } catch (Throwable t) { return 0; }
    }

    /** The game's live GPU (Vulkan) memory in bytes, -1 if unknown. */
    static long gpuBytes() {
        if (!loaded) return -1;
        try { return nGpuBytes(); } catch (Throwable t) { return -1; }
    }

    /** Bytes the page file takes on storage (allocated blocks), 0 when there is none, -1 if unknown. */
    static long pageFileBytes() {
        if (!loaded) return -1;
        try { return nPageFileBytes(); } catch (Throwable t) { return -1; }
    }

    /** One-time model size pass: 0..1000, -1 when it is not running. */
    static int prepProgress() {
        if (!loaded) return -1;
        try { return nPrepProgress(); } catch (Throwable t) { return -1; }
    }

    private static native void nInit();
    private static native void nNote(String s);
    private static native void nPadKey(int code, int down);
    private static native void nPadAxes(float lx, float ly, float rx, float ry, float lt, float rt);
    private static native long nPresentCounts();
    private static native int nPrepProgress();
    private static native long nGpuBytes();
    private static native long nPageFileBytes();
}
