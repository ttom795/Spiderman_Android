package com.tj.spidermandroid;

import android.Manifest;
import android.app.Activity;
import android.content.ActivityNotFoundException;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.graphics.Color;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.storage.StorageManager;
import android.os.storage.StorageVolume;
import android.provider.DocumentsContract;
import android.provider.Settings;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.io.File;

/**
 * What opens when the app starts: Android's own folder picker, for the game folder, then the game. The folder is
 * remembered, so later starts go straight to the game; holding the app icon offers "Change game folder".
 *
 * Before the game starts it checks, in this order: the APK's signature, storage access, the folder's files, the GPU
 * driver (GpuDriver) and Vulkan 1.3. This screen only shows anything when one of those needs the user.
 */
public class StartActivity extends Activity {
    private static final String ACTION_CHOOSE = "com.tj.spidermandroid.CHOOSE_FOLDER";
    private static final int REQ_FOLDER = 1, REQ_STORAGE = 2;
    private static final String[] STORAGE = { Manifest.permission.READ_EXTERNAL_STORAGE, Manifest.permission.WRITE_EXTERNAL_STORAGE };

    private TextView message;
    private Button first, second;
    private String folder;                  // chosen now, or remembered; null = not chosen yet
    private boolean choose;                 // show the picker even though a folder is remembered
    private boolean waiting;                // the picker or the permission popup is open
    private boolean storageRefused;
    private boolean blocked, busy;

    // runtime/startup/startup.c
    private static native int nBegin(Context app);
    private static native String nCredit();
    private static native String nCheckFolder(String folder);
    private static native String nCheckVulkan(String driverDir, String driverLib);
    private static native void nReport(String folder);

    static String savedFolder(Context c) { return c.getSharedPreferences("start", 0).getString("folder", null); }

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        if (GameActivity.sRunning) {        // the icon was tapped while the game runs: back to it
            startActivity(new Intent(this, GameActivity.class));
            finish();
            return;
        }
        if (state == null) LaunchLog.boot(this);
        else LaunchLog.fallback(this);
        LaunchLog.line("start screen onCreate (" + (state != null ? "re-created by Android" : "new") + "): loading libmain.so");
        buildViews();
        int sig;
        try {
            System.loadLibrary("main");
            sig = nBegin(getApplicationContext());
        } catch (Throwable t) {
            LaunchLog.line("LOADING libmain.so FAILED: " + t);
            blocked = true;
            show("The game's code could not be loaded on this device.\n" + t.getMessage(), null, null, null, null);
            return;
        }
        ((TextView) findViewById(android.R.id.summary)).setText(nCredit());
        if (sig == 0) {
            blocked = true;
            show("This copy has been modified\n\nThis APK was changed or re-signed by someone other than the author.\n"
                    + "Your saves and game files are not touched.", null, null, null, null);
            return;
        }
        folder = savedFolder(this);
        choose = folder == null || ACTION_CHOOSE.equals(getIntent().getAction());
        if (state != null) {
            waiting = state.getBoolean("waiting");
            choose = state.getBoolean("choose", choose);
        }
    }

    @Override
    protected void onSaveInstanceState(Bundle out) {
        super.onSaveInstanceState(out);
        out.putBoolean("waiting", waiting);
        out.putBoolean("choose", choose);
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (!isFinishing()) next();
    }

    /** The next step that is still missing. */
    private void next() {
        if (blocked || busy || waiting) return;
        if (!hasStorage()) {
            if (storageRefused) showStorageNeeded();
            else askStorage();
        } else if (choose) {
            pickFolder();
        } else {
            check();
        }
    }

    // ------------------------------------------------------------------ storage access

    private boolean hasStorage() {
        for (String p : STORAGE) if (checkSelfPermission(p) != PackageManager.PERMISSION_GRANTED) return false;
        return true;
    }

    private void askStorage() {
        waiting = true;
        requestPermissions(STORAGE, REQ_STORAGE);
    }

    @Override
    public void onRequestPermissionsResult(int req, String[] perms, int[] results) {
        super.onRequestPermissionsResult(req, perms, results);
        if (req != REQ_STORAGE) return;
        waiting = false;
        storageRefused = !hasStorage();
        LaunchLog.line("storage access: " + (storageRefused ? "OFF" : "on"));
        next();
    }

    private void showStorageNeeded() {
        show("The game needs storage access to read your game folder.", "Allow storage access", v -> {
            if (shouldShowRequestPermissionRationale(STORAGE[0])) { askStorage(); return; }
            // Android no longer shows the popup after a second refusal: App info > Permissions
            startActivity(new Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS, Uri.parse("package:" + getPackageName())));
        }, null, null);
    }

    // ------------------------------------------------------------------ game folder

    private void pickFolder() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
        try {
            startActivityForResult(i, REQ_FOLDER);
            waiting = true;
            show("Choose the folder that holds Spider-Man.exe.", null, null, null, null);
        } catch (ActivityNotFoundException e) {
            LaunchLog.line("folder picker: " + e);
            show("This device has no folder picker (Android's Files app is missing or disabled).", "Try again", v -> pickFolder(), null, null);
        }
    }

    @Override
    protected void onActivityResult(int req, int result, Intent data) {
        super.onActivityResult(req, result, data);
        if (req != REQ_FOLDER) return;
        waiting = false;                    // onResume follows and goes on from here
        choose = false;
        Uri tree = result == RESULT_OK && data != null ? data.getData() : null;
        if (tree == null) {                 // closed without choosing
            if (folder != null) return;     // the remembered one stays
            busy = true;
            showChoose("Choose the folder that holds Spider-Man.exe.");
            return;
        }
        String path = pathOf(tree);
        LaunchLog.line("folder picker: " + tree + " -> " + path);
        if (path == null) {
            busy = true;
            showChoose("That folder is not on this device's storage, an SD card or a USB drive. Choose another one.");
            return;
        }
        folder = path;
    }

    private void showChoose(String text) {
        show(text, "Choose game folder", v -> { busy = false; pickFolder(); }, null, null);
    }

    /** The real path of a folder from the picker ("primary:Games/Spider-Man", "1234-ABCD:Spider-Man"), or null. */
    private String pathOf(Uri tree) {
        try {
            String id = DocumentsContract.getTreeDocumentId(tree);
            int k = id.indexOf(':');
            String vol = k < 0 ? id : id.substring(0, k), rel = k < 0 ? "" : id.substring(k + 1);
            if (vol.equals("raw")) return existing(new File(rel));                 // the Downloads entry
            File root = null;
            if (vol.equals("primary")) root = Environment.getExternalStorageDirectory();
            else if (vol.equals("home")) root = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOCUMENTS);
            else {
                if (Build.VERSION.SDK_INT >= 30)
                    for (StorageVolume v : ((StorageManager) getSystemService(STORAGE_SERVICE)).getStorageVolumes())
                        if (vol.equalsIgnoreCase(v.getUuid())) root = v.getDirectory();
                if (root == null) root = new File("/storage", vol);
            }
            return existing(rel.isEmpty() ? root : new File(root, rel));
        } catch (Exception e) {
            LaunchLog.line("folder picker: could not read " + tree + ": " + e);
            return null;
        }
    }

    private static String existing(File f) { return f.isDirectory() ? f.getPath() : null; }

    // ------------------------------------------------------------------ checks, then the game

    private void check() {
        busy = true;
        final String dir = folder;
        show("Checking the game files...", null, null, null, null);
        new Thread(() -> {
            String bad = nCheckFolder(dir);
            if (bad != null && Build.VERSION.SDK_INT >= 30 && !Environment.isExternalStorageManager()
                    && (bad.contains("cannot be written") || new File(dir).list() == null)) {
                LaunchLog.line("the folder needs Android's all files access");
                runOnUiThread(this::showAllFilesNeeded);
                return;
            }
            if (bad != null) { problem("The game can't start from this folder: " + bad + ".\n\n" + dir); return; }
            getSharedPreferences("start", 0).edit().putString("folder", dir).commit();
            nReport(dir);
            LaunchLog.open(dir);
            GpuDriver d;
            try {
                d = GpuDriver.prepare(this, dir);
            } catch (Exception e) {
                LaunchLog.line("GPU driver: " + e);
                problem("The game can't start: " + e.getMessage() + ".");
                return;
            }
            String vk = nCheckVulkan(d.dir, d.lib);
            if (vk != null) {
                String has = vk.isEmpty() ? "could not be used" : "only has Vulkan " + vk;
                problem(d.lib.isEmpty()
                        ? "The game needs Vulkan 1.3, and this phone's own GPU driver " + has + ".\n\nPut a GPU driver zip "
                          + "(for Adreno, a Turnip driver) in the game folder, next to Spider-Man.exe, then press Try again."
                        : "The game needs Vulkan 1.3, and the GPU driver zip in the game folder " + has + " on this phone. "
                          + "Put a different driver zip in the game folder, then press Try again.");
                return;
            }
            runOnUiThread(() -> startGame(dir, d));
        }, "start checks").start();
    }

    /** Some phones only let an app write to an SD card with the "All files access" switch on. */
    private void showAllFilesNeeded() {
        show("Android does not let the game write to this folder yet. Turn on \"Allow access to manage all files\" for this app, "
                + "then press Try again.", "Open the setting", v -> {
            Uri app = Uri.parse("package:" + getPackageName());
            try { startActivity(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION, app)); }
            catch (ActivityNotFoundException e) { startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION)); }
        }, "Try again", v -> check());
    }

    private void problem(String text) {
        LaunchLog.line("not started: " + text.replace('\n', ' '));
        runOnUiThread(() -> show(text, "Try again", v -> check(), "Choose game folder", v -> { busy = false; pickFolder(); }));
    }

    private void startGame(String dir, GpuDriver d) {
        if (isFinishing() || isDestroyed()) return;
        LaunchLog.line("starting the game activity");
        startActivity(new Intent(this, GameActivity.class).putExtra("game", dir).putExtra("driver_dir", d.dir).putExtra("driver_lib", d.lib));
        finish();
        overridePendingTransition(0, 0);
    }

    // ------------------------------------------------------------------ the screen

    private void buildViews() {
        int pad = dp(24);
        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);
        root.setPadding(pad, pad, pad, pad);
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        col.setGravity(Gravity.CENTER_HORIZONTAL);
        message = text(18);
        message.setGravity(Gravity.CENTER);
        col.addView(message);
        first = button(col);
        second = button(col);
        root.addView(col, new FrameLayout.LayoutParams(-1, -2, Gravity.CENTER));
        TextView credit = text(12);
        credit.setId(android.R.id.summary);
        root.addView(credit, new FrameLayout.LayoutParams(-2, -2, Gravity.BOTTOM | Gravity.START));
        setContentView(root);
        show("", null, null, null, null);
    }

    private TextView text(int sp) {
        TextView t = new TextView(this);
        t.setTextColor(0xFFF2EEE4);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        return t;
    }

    private Button button(LinearLayout col) {
        Button b = new Button(this, null, 0, android.R.style.Widget_DeviceDefault_Button);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-2, -2);
        lp.topMargin = dp(16);
        col.addView(b, lp);
        return b;
    }

    private int dp(int v) { return Math.round(v * getResources().getDisplayMetrics().density); }

    private void show(String text, String a, View.OnClickListener onA, String b, View.OnClickListener onB) {
        message.setText(text);
        set(first, a, onA);
        set(second, b, onB);
        if (a != null) first.requestFocus();   // a controller can press it straight away
    }

    private static void set(Button v, String label, View.OnClickListener on) {
        v.setVisibility(label == null ? View.GONE : View.VISIBLE);
        v.setText(label);
        v.setOnClickListener(on);
    }
}
