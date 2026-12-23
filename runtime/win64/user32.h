/* user32.h: the window / input layer of the 64-bit runtime (user32*.c,
 * rawinput.c, xinput.c), for the other parts of the runtime.
 *
 * Windows: every HWND is a runtime handle (0x10010, 0x10020, ...). The game's
 * main window (the first top-level window shown, or the first one DXGI asks
 * about) also gets the one real backend window (SDL2 on Android and on hosts
 * built with U32_SDL; none in the headless host build). The DXGI layer turns
 * the HWND the game hands it into that SDL_Window with u32_backend_window()
 * before giving it to dxvk-native's SDL WSI. Helper, message-only and child
 * windows never get a backend window. Client area = the size the game gave the window, which
 * the registry seeds to the render size (LB_RENDER_SIZE); the
 * screen ("monitor") is reported at that same size.
 *
 * Input: SDL keyboard/mouse -> WM_KEY*, WM_CHAR, WM_*BUTTON*, WM_MOUSEMOVE,
 * WM_MOUSEWHEEL and, for registered raw-input devices, WM_INPUT. SDL game
 * controllers and raw Android pad events -> XInputGetState (xinput.c, with the
 * Nintendo A/B and X/Y swap). */
#pragma once
#include <stdint.h>
#include "win64_shim.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- for the D3D11/DXGI layer ---- */
/* The backend window behind hwnd (an SDL_Window *), or NULL (helper window, headless build). */
void *u32_backend_window(HWND hwnd);
/* Client size of hwnd; 0 if hwnd is not a window. */
int   u32_client_size(HWND hwnd, int *w, int *h);
/* The game's main (first visible top-level) window, or NULL before it exists. */
HWND  u32_main_window(void);
int   u32_is_window(HWND hwnd);
/* The size the game sees as the screen (render size from LB_RENDER_SIZE; default 1066x480). */
void  u32_screen_size(int *w, int *h);

/* ---- for the JNI bridge ---- */
/* Raw Android gamepad events (GameActivity forwards keys and axes; code < 0 releases everything). */
void  u32_pad_raw_key(int android_keycode, int down);
void  u32_pad_raw_axes(float lx, float ly, float rx, float ry, float lt, float rt);

/* ---- for the app lifecycle (Android pause/resume) ---- */
/* App to background (0) / foreground (1): WM_ACTIVATEAPP + focus messages to the main window. */
void  u32_app_active(int active);

#ifdef __cplusplus
}
#endif
