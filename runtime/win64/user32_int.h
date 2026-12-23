/* user32_int.h: shared between user32.c and rawinput.c (internal). */
#pragma once
#include <stdint.h>
#include "win64_shim.h"

/* raw input (rawinput.c) */
#define RI_MOUSE    1
#define RI_KEYBOARD 2
/* registered for this kind? target window (may be NULL: focus window), legacy messages suppressed? */
int      ri_registered(int kind, HWND *target, int *nolegacy);
/* store one record; returns the HRAWINPUT handle for WM_INPUT's lParam */
uint64_t ri_push_mouse(uint16_t flags, uint16_t button_flags, int16_t button_data, int32_t dx, int32_t dy);
uint64_t ri_push_keyboard(uint16_t make_code, uint16_t flags, uint16_t vkey, uint32_t message);
