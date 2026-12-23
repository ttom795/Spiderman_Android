/* XInput for the 64-bit runtime: XInputGetState / SetState / GetCapabilities
 * (XInput1_4, 1_3 and 9_1_0, all loaded at run time by the game), backed by
 * the window layer's pad slots (SDL controllers and raw joysticks) and raw
 * Android pad events.
 *   - A/B and X/Y are swapped (SWAP_FACE_BUTTONS);
 *   - pad 0 is always connected; pads 1-3 when present;
 *   - the packet number changes whenever the reported state does. */
#include "win64_shim.h"
#include "user32.h"
#include "user32_be.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ERROR_DEVICE_NOT_CONNECTED 1167u
#define SWAP_FACE_BUTTONS 1     /* Nintendo layout: A<->B, X<->Y */

static uint32_t g_packet = 1;

/* ---- raw Android pad events (GameActivity) ---- */
static volatile uint8_t g_rawkey[320];
static volatile float g_rawax[6];
static volatile int g_raw_seen;

void u32_pad_raw_key(int code, int down) {
    if (code < 0) { for (int i = 0; i < 320; i++) g_rawkey[i] = 0; for (int i = 0; i < 6; i++) g_rawax[i] = 0; g_packet++; return; }
    if (code > 0 && code < 320) { g_rawkey[code] = (uint8_t)(down != 0); g_raw_seen = 1; g_packet++; }
}
void u32_pad_raw_axes(float lx, float ly, float rx, float ry, float lt, float rt) {
    g_rawax[0] = lx; g_rawax[1] = ly; g_rawax[2] = rx; g_rawax[3] = ry; g_rawax[4] = lt; g_rawax[5] = rt;
    g_raw_seen = 1; g_packet++;
}
static int rawax16(int i) {
    float v = g_rawax[i];
    if (v > 1.0f) v = 1.0f; else if (v < -1.0f) v = -1.0f;
    return (int)(v * 32767.0f);
}

/* ---- button table: source (Android keycode, or SRC_LT / SRC_RT), XInput bit, trigger 1/2 ---- */
enum { SRC_LT = 1000, SRC_RT };
static const struct { int src; uint16_t bit; int trig; } PAD_ACT[] = {
    { 96, 0x1000, 0 }, { 97, 0x2000, 0 }, { 99, 0x4000, 0 }, { 100, 0x8000, 0 },   /* A B X Y (first four: swapped in pairs) */
    { 102, 0x100, 0 }, { 103, 0x200, 0 }, { SRC_LT, 0, 1 }, { SRC_RT, 0, 2 },
    { 108, 0x10, 0 }, { 109, 0x20, 0 }, { 106, 0x40, 0 }, { 107, 0x80, 0 },
    { 19, 0x1, 0 }, { 20, 0x2, 0 }, { 21, 0x4, 0 }, { 22, 0x8, 0 },
};

static int connected(uint32_t i) { return i == 0 || (i < 4 && be_pad_present((int)i)); }

static void fill_state(int idx, uint8_t *g) {
    uint16_t b = 0; uint8_t lt = 0, rt = 0; int16_t lx = 0, ly = 0, rx = 0, ry = 0;
    int pad = be_pad_present(idx), raw = idx == 0 && g_raw_seen;
    if (pad || raw) {
        int a6[6]; be_pad_axes(idx, a6);
        int alx = a6[0], aly = a6[1], arx = a6[2], ary = a6[3], alt = a6[4], art = a6[5];
        if (raw) { int *ax[6] = {&alx, &aly, &arx, &ary, &alt, &art};
                   for (int i = 0; i < 6; i++) { int v = rawax16(i); if (abs(v) > abs(*ax[i])) *ax[i] = v; } }
        for (int a = 0; a < (int)(sizeof PAD_ACT / sizeof PAD_ACT[0]); a++) {
            if (PAD_ACT[a].trig) {
                int v = PAD_ACT[a].trig == 1 ? alt : art; uint8_t t = (uint8_t)(v > 0 ? v >> 7 : 0);
                if (PAD_ACT[a].trig == 1) { if (t > lt) lt = t; } else { if (t > rt) rt = t; }
                continue;
            }
            int src = PAD_ACT[SWAP_FACE_BUTTONS && a < 4 ? a ^ 1 : a].src;
            int on = pad && be_pad_key(idx, src) > 0;
            if (!on && raw) on = g_rawkey[src];
            if (on) b |= PAD_ACT[a].bit;
        }
        lx = (int16_t)alx; ly = (int16_t)~aly; rx = (int16_t)arx; ry = (int16_t)~ary;   /* XInput: Y+ = up */
    }
    static uint16_t last_b[4]; static int16_t last_ax[4][4]; static uint8_t last_t[4][2];
    int k = idx & 3;
    if (b != last_b[k] || lx != last_ax[k][0] || ly != last_ax[k][1] || rx != last_ax[k][2] || ry != last_ax[k][3] ||
        lt != last_t[k][0] || rt != last_t[k][1]) {
        last_b[k] = b; last_ax[k][0] = lx; last_ax[k][1] = ly; last_ax[k][2] = rx; last_ax[k][3] = ry;
        last_t[k][0] = lt; last_t[k][1] = rt; g_packet++;
    }
    { static int seen; if (!seen && (b || lt || rt)) { seen = 1; w64_log("input: first controller button reaches pad %d (buttons %#x)", idx, b); } }
    /* XINPUT_STATE: dwPacketNumber, XINPUT_GAMEPAD { wButtons, bLeftTrigger, bRightTrigger, sThumbLX, LY, RX, RY } */
    uint32_t pk = g_packet; memcpy(g, &pk, 4); memcpy(g + 4, &b, 2); g[6] = lt; g[7] = rt;
    memcpy(g + 8, &lx, 2); memcpy(g + 10, &ly, 2); memcpy(g + 12, &rx, 2); memcpy(g + 14, &ry, 2);
}

/* With the virtual DualShock 4 (ds4.c, always on unless RT64_DS4=0) the game must see no XInput pads:
 * it polls XInput next to libScePad, and the same button arriving on XInput pad 0 and on the DS4
 * made it swap its main controller back and forth (0.1.33: "Gamepad for main player: 0 / 4", prompts
 * flicking between white and red PlayStation and keyboard). ds4.c reads the state through
 * rt64_pad_state() instead. */
static int xinput_hidden(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("RT64_DS4"); v = !(e && *e == '0'); }
    return v;
}
void rt64_pad_state(uint8_t *state) { fill_state(0, state); }
DWORD w64_XInputGetState(DWORD user, uint8_t *state) {
    if (xinput_hidden()) return ERROR_DEVICE_NOT_CONNECTED;
    if (!connected(user)) return ERROR_DEVICE_NOT_CONNECTED;
    if (!state) return 87;
    fill_state((int)user, state);
    return ERROR_SUCCESS;
}
DWORD w64_XInputSetState(DWORD user, uint8_t *vib) {
    if (xinput_hidden() || !connected(user)) return ERROR_DEVICE_NOT_CONNECTED;
    if (vib) { uint16_t lo, hi; memcpy(&lo, vib, 2); memcpy(&hi, vib + 2, 2); be_pad_rumble((int)user, lo, hi); }
    return ERROR_SUCCESS;
}
DWORD w64_XInputGetCapabilities(DWORD user, DWORD flags, uint8_t *caps) {
    (void)flags;
    if (xinput_hidden() || !connected(user)) return ERROR_DEVICE_NOT_CONNECTED;
    if (!caps) return 87;
    memset(caps, 0, 20);
    caps[0] = 1; caps[1] = 1;                          /* XINPUT_DEVTYPE_GAMEPAD, XINPUT_DEVSUBTYPE_GAMEPAD */
    uint16_t v; v = 0xF3FF; memcpy(caps + 4, &v, 2);   /* every button */
    caps[6] = caps[7] = 0xFF;
    v = 0xFFC0; for (int i = 0; i < 4; i++) memcpy(caps + 8 + 2 * i, &v, 2);
    v = 0xFF; memcpy(caps + 16, &v, 2); memcpy(caps + 18, &v, 2);   /* both motors */
    return ERROR_SUCCESS;
}

#define X3(dll) W64_SHIM(dll, XInputGetState), W64_SHIM(dll, XInputSetState), W64_SHIM(dll, XInputGetCapabilities)
const W64Shim w64_xinput_shims[] = {
    X3("XInput1_4.dll"), X3("XInput1_3.dll"), X3("XInput9_1_0.dll"),
    { NULL, NULL, NULL }
};
void rt64_register_shims(const W64Shim *table, int prio) __attribute__((weak));
static void __attribute__((constructor(21))) reg(void) { if (rt64_register_shims) rt64_register_shims(w64_xinput_shims, 20); }
