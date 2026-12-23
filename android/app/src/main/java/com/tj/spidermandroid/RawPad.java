package com.tj.spidermandroid;

import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;

/**
 * A physical controller's sticks, triggers and d-pad hat, forwarded straight to the game's pad state
 * (xinput.c u32_pad_raw_axes / u32_pad_raw_key).
 * 0.2.4, from the port kit's 2-input fix: the axis ids for the right stick and triggers are chosen from
 * the device's reported ranges (a PS4 DualShock 4 without a key layout file can report the right stick on
 * RX/RY and the triggers on Z/RZ, or the other way round), triggers resting at -1 are rescaled to 0..1,
 * and only one device drives the axes at a time (another takes over once it is pushed), so a resting
 * second controller or the DS4's motion-sensor device can't hold them at 0.
 */
final class RawPad {
    private RawPad() { }

    private static int axDev = -1;               // device whose axes the game gets
    private static int layoutDev = -1;
    private static int axRX, axRY, axLT, axRT;   // axis ids for right stick and triggers, -1 = none
    private static float hatX, hatY;

    static void axes(MotionEvent ev) {
        if (ev.getActionMasked() != MotionEvent.ACTION_MOVE) return;
        InputDevice d = ev.getDevice();
        if (d == null || d.isVirtual() || !isPad(d)) return;
        int id = ev.getDeviceId();
        if (id != layoutDev) { layout(d); layoutDev = id; }
        float lx = ev.getAxisValue(MotionEvent.AXIS_X), ly = ev.getAxisValue(MotionEvent.AXIS_Y);
        float rx = axRX >= 0 ? ev.getAxisValue(axRX) : 0, ry = axRY >= 0 ? ev.getAxisValue(axRY) : 0;
        float lt = trigger(d, ev, axLT), rt = trigger(d, ev, axRT);
        float hx = ev.getAxisValue(MotionEvent.AXIS_HAT_X), hy = ev.getAxisValue(MotionEvent.AXIS_HAT_Y);
        if (id != axDev) {
            boolean pushed = Math.abs(lx) > 0.5f || Math.abs(ly) > 0.5f || Math.abs(rx) > 0.5f || Math.abs(ry) > 0.5f
                    || lt > 0.5f || rt > 0.5f || Math.abs(hx) > 0.5f || Math.abs(hy) > 0.5f;
            if (!pushed && axDev >= 0 && InputDevice.getDevice(axDev) != null) return;
            axDev = id;
        }
        Native.padAxes(lx, ly, rx, ry, lt, rt);
        // a d-pad that reports as a hat axis
        if (hx != hatX) {
            Native.padKey(KeyEvent.KEYCODE_DPAD_LEFT, hx < -0.5f);
            Native.padKey(KeyEvent.KEYCODE_DPAD_RIGHT, hx > 0.5f);
            hatX = hx;
        }
        if (hy != hatY) {
            Native.padKey(KeyEvent.KEYCODE_DPAD_UP, hy < -0.5f);
            Native.padKey(KeyEvent.KEYCODE_DPAD_DOWN, hy > 0.5f);
            hatY = hy;
        }
    }

    /** Game in the background: every raw key, stick and trigger lets go (nothing stays held). */
    static void release() {
        hatX = hatY = 0;
        Native.padKey(-1, false);
    }

    /** A controller, not a sensor or touchpad that also reports joystick axes. */
    private static boolean isPad(InputDevice d) {
        int src = d.getSources();
        if ((src & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD) return true;
        if ((src & InputDevice.SOURCE_DPAD) == InputDevice.SOURCE_DPAD) return true;
        return d.getMotionRange(MotionEvent.AXIS_HAT_X) != null;
    }

    private static boolean has(InputDevice d, int axis) { return d.getMotionRange(axis, InputDevice.SOURCE_JOYSTICK) != null; }

    /** An axis that rests at its minimum of 0 or more: a trigger, not a stick half. */
    private static boolean oneSided(InputDevice d, int axis) {
        InputDevice.MotionRange r = d.getMotionRange(axis, InputDevice.SOURCE_JOYSTICK);
        return r != null && r.getMin() >= 0f;
    }

    private static void layout(InputDevice d) {
        boolean zr = has(d, MotionEvent.AXIS_Z) && has(d, MotionEvent.AXIS_RZ);
        boolean rxy = has(d, MotionEvent.AXIS_RX) && has(d, MotionEvent.AXIS_RY);
        boolean zrTrig = zr && oneSided(d, MotionEvent.AXIS_Z) && oneSided(d, MotionEvent.AXIS_RZ);
        boolean rxyTrig = rxy && oneSided(d, MotionEvent.AXIS_RX) && oneSided(d, MotionEvent.AXIS_RY);
        boolean trig = has(d, MotionEvent.AXIS_LTRIGGER) || has(d, MotionEvent.AXIS_BRAKE);
        axRX = axRY = axLT = axRT = -1;
        if (zr && !zrTrig && (trig || !rxy || rxyTrig)) { axRX = MotionEvent.AXIS_Z; axRY = MotionEvent.AXIS_RZ; }
        else if (rxy && !rxyTrig) { axRX = MotionEvent.AXIS_RX; axRY = MotionEvent.AXIS_RY; }
        else if (zr) { axRX = MotionEvent.AXIS_Z; axRY = MotionEvent.AXIS_RZ; }
        if (has(d, MotionEvent.AXIS_LTRIGGER)) axLT = MotionEvent.AXIS_LTRIGGER;
        else if (has(d, MotionEvent.AXIS_BRAKE)) axLT = MotionEvent.AXIS_BRAKE;
        if (has(d, MotionEvent.AXIS_RTRIGGER)) axRT = MotionEvent.AXIS_RTRIGGER;
        else if (has(d, MotionEvent.AXIS_GAS)) axRT = MotionEvent.AXIS_GAS;
        if (axLT < 0 && axRT < 0) {   // no trigger axes: the pair the right stick didn't take
            if (axRX == MotionEvent.AXIS_Z && rxy) { axLT = MotionEvent.AXIS_RX; axRT = MotionEvent.AXIS_RY; }
            else if (axRX == MotionEvent.AXIS_RX && zr) { axLT = MotionEvent.AXIS_Z; axRT = MotionEvent.AXIS_RZ; }
        }
    }

    /** A trigger as 0..1, also for one whose range is -1..1 (resting at -1). */
    private static float trigger(InputDevice d, MotionEvent ev, int axis) {
        if (axis < 0) return 0;
        float v = ev.getAxisValue(axis);
        if (axis == MotionEvent.AXIS_LTRIGGER) v = Math.max(v, ev.getAxisValue(MotionEvent.AXIS_BRAKE));
        if (axis == MotionEvent.AXIS_RTRIGGER) v = Math.max(v, ev.getAxisValue(MotionEvent.AXIS_GAS));
        InputDevice.MotionRange r = d.getMotionRange(axis, InputDevice.SOURCE_JOYSTICK);
        if (r != null && r.getMin() < 0f && r.getRange() > 0f) v = (v - r.getMin()) / r.getRange();
        return v < 0 ? 0 : v > 1 ? 1 : v;
    }
}
