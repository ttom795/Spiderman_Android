package com.tj.spidermandroid;

import android.content.Context;
import android.content.SharedPreferences;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.Collections;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;
import org.json.JSONObject;

/**
 * The GPU driver. The user puts its zip (for example a Turnip build, an adrenotools package with a meta.json that
 * names the library) in the game folder, next to Spider-Man.exe. It is unpacked once into the app's own storage,
 * because Android only loads libraries from there, and again when the zip changes. Without a zip the phone's own
 * driver is used.
 */
final class GpuDriver {
    /** Folder of the unpacked driver (ends with '/') and its library; both "" for the phone's own driver. */
    final String dir, lib;

    private GpuDriver(String dir, String lib) { this.dir = dir; this.lib = lib; }

    static final GpuDriver SYSTEM = new GpuDriver("", "");

    private static final long MAX_FILE = 256L << 20;

    /** The driver for this game folder. Throws with a readable message when a driver zip is there but unusable. */
    static GpuDriver prepare(Context c, String gameFolder) throws IOException {
        File zip = null;
        File[] files = new File(gameFolder).listFiles();
        if (files != null) for (File f : files) {
            String n = f.getName().toLowerCase(java.util.Locale.ROOT);
            if (!f.isFile() || n.startsWith(".") || !(n.endsWith(".zip") || n.endsWith(".adpkg"))) continue;
            if (!isDriver(f)) { LaunchLog.line("GPU driver: " + f.getName() + " is not a driver zip (no meta.json with a libraryName); skipped"); continue; }
            if (zip == null || f.lastModified() > zip.lastModified()) zip = f;   // several: the newest
        }
        if (zip == null) { LaunchLog.line("GPU driver: no driver zip in the game folder; using the phone's own driver"); return SYSTEM; }

        File home = new File(c.getFilesDir(), "driver");
        String key = zip.getName() + "|" + zip.length() + "|" + zip.lastModified();
        SharedPreferences p = c.getSharedPreferences("driver", 0);
        String lib = p.getString("lib", "");
        if (key.equals(p.getString("zip", "")) && !lib.isEmpty() && new File(home, lib).isFile()) {
            LaunchLog.line("GPU driver: " + zip.getName() + " (" + lib + "), already unpacked");
            return new GpuDriver(home.getPath() + "/", lib);
        }
        p.edit().clear().commit();
        lib = unpack(zip, home);
        p.edit().putString("zip", key).putString("lib", lib).commit();
        LaunchLog.line("GPU driver: unpacked " + zip.getName() + " (" + lib + ")");
        return new GpuDriver(home.getPath() + "/", lib);
    }

    private static String base(ZipEntry e) { String n = e.getName(); return n.substring(n.lastIndexOf('/') + 1); }

    /** The library name in the zip's meta.json, or null. */
    private static String libraryName(ZipFile z) throws IOException {
        for (ZipEntry e : Collections.list(z.entries())) {
            if (e.isDirectory() || !base(e).equals("meta.json") || e.getSize() > 65536) continue;
            ByteArrayOutputStream o = new ByteArrayOutputStream();
            try (InputStream in = z.getInputStream(e)) { copy(in, o, 65536); }
            try {
                String lib = new JSONObject(o.toString("UTF-8")).optString("libraryName", "");
                return lib.isEmpty() || lib.contains("/") || lib.startsWith(".") ? null : lib;
            } catch (org.json.JSONException x) {
                return null;
            }
        }
        return null;
    }

    private static boolean isDriver(File f) {
        try (ZipFile z = new ZipFile(f)) { return libraryName(z) != null; }
        catch (Exception e) { LaunchLog.line("GPU driver: could not read " + f.getName() + ": " + e); return false; }
    }

    /** Every file of the zip, without its folders, into a fresh dir. Returns the library's name. */
    private static String unpack(File zip, File dir) throws IOException {
        clear(dir);
        if (!dir.mkdirs() && !dir.isDirectory()) throw new IOException("no room to unpack the GPU driver");
        String lib;
        try (ZipFile z = new ZipFile(zip)) {
            lib = libraryName(z);
            for (ZipEntry e : Collections.list(z.entries())) {
                String n = base(e);
                if (e.isDirectory() || n.isEmpty() || n.startsWith(".")) continue;
                try (InputStream in = z.getInputStream(e); OutputStream out = new FileOutputStream(new File(dir, n))) { copy(in, out, MAX_FILE); }
            }
        } catch (IOException e) {
            clear(dir);
            throw new IOException("the GPU driver zip " + zip.getName() + " could not be unpacked (" + e.getMessage() + ")");
        }
        if (lib == null || !new File(dir, lib).isFile()) {
            clear(dir);
            throw new IOException("the GPU driver zip " + zip.getName() + " does not contain the library it names" + (lib != null ? " (" + lib + ")" : ""));
        }
        return lib;
    }

    private static void copy(InputStream in, OutputStream out, long max) throws IOException {
        byte[] b = new byte[65536];
        long total = 0;
        for (int n; (n = in.read(b)) > 0; ) {
            if ((total += n) > max) throw new IOException("file too large");
            out.write(b, 0, n);
        }
    }

    private static void clear(File dir) {
        File[] l = dir.listFiles();
        if (l != null) for (File f : l) f.delete();
        dir.delete();
    }
}
