/* user32_be.h: the backend under user32.c / xinput.c (internal to the window layer).
 * Two implementations, chosen at build time:
 *   user32_sdl.c       SDL2 (Android, and hosts built with -DU32_SDL)
 *   user32_headless.c  no windows, no events (host test builds without SDL)
 * U32_USE_SDL is the switch both files test. */
#pragma once
#include <stdint.h>

#if defined(__ANDROID__) || defined(U32_SDL)
#define U32_USE_SDL 1
#else
#define U32_USE_SDL 0
#endif

enum {
    UE_NONE, UE_QUIT,
    UE_KEY,          /* down, hid (USB HID usage = SDL scancode), repeat */
    UE_MOUSEMOVE,    /* x, y (window pixels, already scaled to the client size), dx, dy (relative) */
    UE_MOUSEBTN,     /* down, button 1 left 2 middle 3 right 4 X1 5 X2, x, y */
    UE_WHEEL,        /* wheel (+1 up per notch), hwheel */
    UE_FOCUS,        /* down = 1 gained, 0 lost */
    UE_ACTIVE,       /* down = 1 app foreground, 0 background (Android lifecycle) */
};
typedef struct {
    int type, down, hid, repeat;
    int x, y, dx, dy, button, wheel, hwheel;
} U32Event;

void     be_init(void);
int      be_poll(U32Event *e);          /* 1 = one event out */
void    *be_window_create(int w, int h, const char *title_utf8);   /* NULL if the backend has no windows */
void     be_window_destroy(void *win);
void     be_window_show(void *win, int show);
void     be_window_title(void *win, const char *title_utf8);
/* a blocking message box on the phone's screen (0.1.42: the game's error popups) */
void     be_message_box(const char *title_utf8, const char *text_utf8);
void     be_set_client_size(int w, int h);   /* mouse coordinates are scaled to this size */
uint32_t be_ticks_ms(void);

/* game controllers (pad slots 0..3) */
int      be_pad_present(int idx);
void     be_pad_axes(int idx, int ax[6]);   /* lx ly rx ry lt rt, SDL ranges (Y negative = up, triggers 0..32767) */
/* Is the button an Android keycode stands for held? -1: this pad can't tell. */
int      be_pad_key(int idx, int android_keycode);
void     be_pad_rumble(int idx, uint16_t lo, uint16_t hi);
