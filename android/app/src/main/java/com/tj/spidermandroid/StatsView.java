package com.tj.spidermandroid;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.view.View;
import android.view.WindowInsets;

/**
 * The FPS counter at the top left (frames per second, CPU, GPU and RAM, see Stats), and the progress bar of the
 * one-time model pass on the first start. Display only: it takes no input. The figures are read twice a second
 * and redrawn only when one changes.
 */
final class StatsView extends View {
    private static final String[] EMPTY = { "-- FPS", "CPU --", "GPU --", "RAM: --", "RAMa: --", "RAMb: --" };
    // the counter's centre, as a share of the screen; kept inside the cut-out / rounded-corner safe area
    private static final float X = 0.055f, Y = 0.125f;

    private final Handler ui = new Handler(Looper.getMainLooper());
    private final Paint text = new Paint(Paint.ANTI_ALIAS_FLAG), fill = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final RectF rf = new RectF();
    private final float dp;
    private final Stats stats = new Stats();
    private String[] lines = EMPTY;
    private int prep = -1;                       // model pass: 0..1000, -1 when it is not running
    private int safeL, safeT, safeR, safeB;

    private final Runnable statsTick = new Runnable() {
        @Override public void run() {
            String[] s = stats.sample();
            if (s != null && !java.util.Arrays.equals(s, lines)) {
                lines = s;
                invalidate();
            }
            ui.postDelayed(this, 500);
        }
    };
    private final Runnable prepTick = new Runnable() {
        @Override public void run() {
            int p = Native.prepProgress();
            if (p != prep) { prep = p; invalidate(); }
            ui.postDelayed(this, 1000);
        }
    };

    StatsView(Context c) {
        super(c);
        dp = c.getResources().getDisplayMetrics().density;
        setFocusable(false);
        setClickable(false);
        text.setTextAlign(Paint.Align.LEFT);
        text.setTypeface(Typeface.create(Typeface.MONOSPACE, Typeface.BOLD));
        fill.setStyle(Paint.Style.FILL);
    }

    void start() {
        stop();
        stats.reset();
        ui.post(statsTick);
        ui.post(prepTick);
    }

    void stop() {
        ui.removeCallbacks(statsTick);
        ui.removeCallbacks(prepTick);
    }

    @Override
    protected void onLayout(boolean changed, int l, int t, int r, int b) {
        super.onLayout(changed, l, t, r, b);
        readSafeArea();
    }

    /** Camera cut-out and rounded/curved corners, so the counter never sits under them. */
    private void readSafeArea() {
        int m = (int) (6 * dp), sl = m, st = m, sr = m, sb = m;
        try {
            WindowInsets in = getRootWindowInsets();
            if (in != null && in.getDisplayCutout() != null) {
                android.view.DisplayCutout dc = in.getDisplayCutout();
                sl += dc.getSafeInsetLeft();
                st += dc.getSafeInsetTop();
                sr += dc.getSafeInsetRight();
                sb += dc.getSafeInsetBottom();
            }
            if (in != null && Build.VERSION.SDK_INT >= 31) {
                int rc = 0;
                int[] pos = {android.view.RoundedCorner.POSITION_TOP_LEFT, android.view.RoundedCorner.POSITION_TOP_RIGHT,
                        android.view.RoundedCorner.POSITION_BOTTOM_LEFT, android.view.RoundedCorner.POSITION_BOTTOM_RIGHT};
                for (int k : pos) {
                    android.view.RoundedCorner c = in.getRoundedCorner(k);
                    if (c != null) rc = Math.max(rc, c.getRadius());
                }
                int extra = (int) (rc * 0.3f);   // clear of the curve where it meets a straight edge
                sl += extra; sr += extra; st += extra / 2; sb += extra / 2;
            }
        } catch (Throwable th) {
            // older Android: margins only
        }
        safeL = sl; safeT = st; safeR = sr; safeB = sb;
    }

    @Override
    protected void onDraw(Canvas cv) {
        if (prep >= 0) drawPrep(cv);
        drawStats(cv);
    }

    private void drawPrep(Canvas cv) {
        String t = "Preparing models (first start only): " + (prep / 10) + "%";
        text.setTextSize(Math.max(11 * dp, Math.min(getWidth(), getHeight()) * 0.03f));
        float ts = text.getTextSize(), pad = ts * 0.5f, tw = text.measureText(t);
        float w = Math.max(tw + 2 * pad, getWidth() * 0.4f), bh = ts * 0.35f, h = ts * 1.4f + bh + pad * 1.5f;
        float x = getWidth() / 2f, y = safeT + pad + h / 2;
        rf.set(x - w / 2, y - h / 2, x + w / 2, y + h / 2);
        fill.setColor(0xA60B0B0D);
        cv.drawRoundRect(rf, pad, pad, fill);
        text.setColor(0xFFF2EEE4);
        cv.drawText(t, x - tw / 2, rf.top + pad + ts, text);
        float bx = rf.left + pad, bw = w - 2 * pad, by = rf.bottom - pad - bh;
        rf.set(bx, by, bx + bw, by + bh);
        fill.setColor(0x40FFFFFF);
        cv.drawRoundRect(rf, bh / 2, bh / 2, fill);
        rf.set(bx, by, bx + bw * prep / 1000f, by + bh);
        fill.setColor(0xFFF2EEE4);
        cv.drawRoundRect(rf, bh / 2, bh / 2, fill);
    }

    private void drawStats(Canvas cv) {
        text.setTextSize(12.76f * dp);
        float ts = text.getTextSize(), pad = ts * 0.45f, line = ts * 1.3f, tw = text.measureText("RAMa: 0000mb");
        for (String l : lines) tw = Math.max(tw, text.measureText(l));
        float w = tw + 2 * pad, h = line * lines.length + pad;
        float x = Math.max(safeL + w / 2, Math.min(getWidth() - safeR - w / 2, X * getWidth()));
        float y = Math.max(safeT + h / 2, Math.min(getHeight() - safeB - h / 2, Y * getHeight()));
        rf.set(x - w / 2, y - h / 2, x + w / 2, y + h / 2);
        fill.setColor(0x7E0B0B0D);
        cv.drawRoundRect(rf, pad * 1.3f, pad * 1.3f, fill);
        text.setColor(0xE6F2EEE4);
        for (int i = 0; i < lines.length; i++) cv.drawText(lines[i], rf.left + pad, rf.top + pad / 2 + line * (i + 0.75f), text);
    }
}
