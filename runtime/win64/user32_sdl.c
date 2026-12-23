/* SDL2 backend for the window layer (Android; hosts with -DU32_SDL).
 * One SDL window (Vulkan-capable, fullscreen on Android) for the game's main
 * window; keyboard, mouse, focus and lifecycle events; game controllers and
 * raw joysticks in four pad slots (same rules as the 32-bit runtime's input.c:
 * pads SDL can't map are opened as raw joysticks, buttonless devices such as
 * the accelerometer are ignored). */
#include "user32_be.h"
#if U32_USE_SDL
#if __has_include(<SDL.h>)
#include <SDL.h>
#else
#include <SDL2/SDL.h>
#endif
#if __has_include(<SDL_vulkan.h>)
#include <SDL_vulkan.h>
#else
#include <SDL2/SDL_vulkan.h>
#endif
#include <stdlib.h>
#include <stdio.h>

static int g_inited;
static SDL_Window *g_win;
static int g_cw = 1066, g_ch = 480;       /* client size the game sees */
static SDL_GameController *g_pads[4];
static SDL_Joystick *g_rawjoy[4];

void be_init(void) {
    if (g_inited) return;
    g_inited = 1;
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
    SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMECONTROLLER | SDL_INIT_JOYSTICK | SDL_INIT_HAPTIC);
}
/* dxvk asks SDL for Vulkan's instance extensions when the game creates its DXGI factory, which the
 * game does before it creates its window; SDL answers only once its Vulkan loader is in. */
void be_vulkan_ready(void) {
    static int done;
    if (done) return;
    be_init();
    if (SDL_Vulkan_LoadLibrary(NULL) == 0) done = 1;
    else fprintf(stderr, "[rt64] SDL_Vulkan_LoadLibrary failed: %s\n", SDL_GetError());
}
void be_set_client_size(int w, int h) { if (w > 0 && h > 0) { g_cw = w; g_ch = h; } }
uint32_t be_ticks_ms(void) { return SDL_GetTicks(); }

void *be_window_create(int w, int h, const char *title) {
    be_init();
    if (g_win) return NULL;                       /* one backend window: the main one */
    Uint32 fl = SDL_WINDOW_VULKAN | SDL_WINDOW_HIDDEN | SDL_WINDOW_ALLOW_HIGHDPI;
#ifdef __ANDROID__
    fl |= SDL_WINDOW_FULLSCREEN;
#else
    fl |= SDL_WINDOW_RESIZABLE;
#endif
    g_win = SDL_CreateWindow(title && *title ? title : "Spider-Man", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                             w > 0 ? w : g_cw, h > 0 ? h : g_ch, fl);
    return g_win;
}
void be_window_destroy(void *w) { if (w && w == g_win) { SDL_DestroyWindow(g_win); g_win = NULL; } }
void be_window_show(void *w, int s) { if (w) { if (s) SDL_ShowWindow(w); else SDL_HideWindow(w); } }
void be_window_title(void *w, const char *t) { if (w && t) SDL_SetWindowTitle(w, t); }
/* SDL shows an Android dialog and waits for OK (called on the game thread that raised it) */
void be_message_box(const char *t, const char *m) { SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, t ? t : "", m ? m : "", NULL); }

/* window pixels -> client coordinates (the drawable can differ from the render size) */
static void to_client(int x, int y, int *ox, int *oy) {
    int ww = g_cw, wh = g_ch;
    if (g_win) SDL_GetWindowSize(g_win, &ww, &wh);
    *ox = ww > 0 ? (int)((int64_t)x * g_cw / ww) : x;
    *oy = wh > 0 ? (int)((int64_t)y * g_ch / wh) : y;
}

void w64_log(const char *fmt, ...);
static void pad_added(int which) {
    for (int i = 0; i < 4; i++) if (!g_pads[i] && !g_rawjoy[i]) {
        g_pads[i] = SDL_GameControllerOpen(which);
        w64_log("input: controller %d \"%s\" connected (SDL)", i, g_pads[i] ? SDL_GameControllerName(g_pads[i]) : "?");
        return;
    }
}
static void joy_added(int which) {
    if (SDL_IsGameController(which)) return;      /* handled as a controller */
    SDL_Joystick *j = SDL_JoystickOpen(which);
    if (j && SDL_JoystickNumButtons(j) < 1) { SDL_JoystickClose(j); return; }   /* a sensor, not a pad */
    if (!j) return;
    for (int i = 0; i < 4; i++) if (!g_pads[i] && !g_rawjoy[i]) { g_rawjoy[i] = j; w64_log("input: joystick %d \"%s\" connected (SDL)", i, SDL_JoystickName(j)); return; }
    SDL_JoystickClose(j);
}

int be_poll(U32Event *e) {
    be_init();
    SDL_Event s;
    while (SDL_PollEvent(&s)) {
        *e = (U32Event){0};
        switch (s.type) {
        case SDL_QUIT: e->type = UE_QUIT; return 1;
        case SDL_KEYDOWN: case SDL_KEYUP:
            e->type = UE_KEY; e->down = s.type == SDL_KEYDOWN; e->hid = (int)s.key.keysym.scancode;
            e->repeat = s.key.repeat; return 1;
        case SDL_MOUSEMOTION:
            e->type = UE_MOUSEMOVE; to_client(s.motion.x, s.motion.y, &e->x, &e->y);
            e->dx = s.motion.xrel; e->dy = s.motion.yrel; return 1;
        case SDL_MOUSEBUTTONDOWN: case SDL_MOUSEBUTTONUP:
            e->type = UE_MOUSEBTN; e->down = s.type == SDL_MOUSEBUTTONDOWN;
            e->button = s.button.button == SDL_BUTTON_LEFT ? 1 : s.button.button == SDL_BUTTON_MIDDLE ? 2 :
                        s.button.button == SDL_BUTTON_RIGHT ? 3 : s.button.button == SDL_BUTTON_X1 ? 4 : 5;
            to_client(s.button.x, s.button.y, &e->x, &e->y); return 1;
        case SDL_MOUSEWHEEL:
            e->type = UE_WHEEL; e->wheel = s.wheel.y; e->hwheel = s.wheel.x; return 1;
        case SDL_WINDOWEVENT:
            if (s.window.event == SDL_WINDOWEVENT_FOCUS_GAINED || s.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
                e->type = UE_FOCUS; e->down = s.window.event == SDL_WINDOWEVENT_FOCUS_GAINED; return 1;
            }
            if (s.window.event == SDL_WINDOWEVENT_CLOSE) { e->type = UE_QUIT; return 1; }
            break;
        case SDL_APP_WILLENTERBACKGROUND: e->type = UE_ACTIVE; e->down = 0; return 1;
        case SDL_APP_DIDENTERFOREGROUND:  e->type = UE_ACTIVE; e->down = 1; return 1;
        case SDL_CONTROLLERDEVICEADDED: pad_added(s.cdevice.which); break;
        case SDL_CONTROLLERDEVICEREMOVED:
            for (int i = 0; i < 4; i++)
                if (g_pads[i] && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pads[i])) == s.cdevice.which) {
                    SDL_GameControllerClose(g_pads[i]); g_pads[i] = NULL;
                }
            break;
        case SDL_JOYDEVICEADDED: joy_added(s.jdevice.which); break;
        case SDL_JOYDEVICEREMOVED:
            for (int i = 0; i < 4; i++)
                if (g_rawjoy[i] && SDL_JoystickInstanceID(g_rawjoy[i]) == s.jdevice.which) {
                    SDL_JoystickClose(g_rawjoy[i]); g_rawjoy[i] = NULL;
                }
            break;
        default: break;
        }
    }
    return 0;
}

int be_pad_present(int i) { return i >= 0 && i < 4 && (g_pads[i] || g_rawjoy[i]); }

void be_pad_axes(int i, int ax[6]) {
    for (int k = 0; k < 6; k++) ax[k] = 0;
    if (i < 0 || i > 3) return;
    SDL_GameController *p = g_pads[i];
    if (p) {
        static const SDL_GameControllerAxis A[6] = { SDL_CONTROLLER_AXIS_LEFTX, SDL_CONTROLLER_AXIS_LEFTY,
            SDL_CONTROLLER_AXIS_RIGHTX, SDL_CONTROLLER_AXIS_RIGHTY, SDL_CONTROLLER_AXIS_TRIGGERLEFT, SDL_CONTROLLER_AXIS_TRIGGERRIGHT };
        for (int k = 0; k < 6; k++) ax[k] = SDL_GameControllerGetAxis(p, A[k]);
    } else if (g_rawjoy[i]) {
        SDL_Joystick *j = g_rawjoy[i]; int na = SDL_JoystickNumAxes(j);
        for (int k = 0; k < 4 && k < na; k++) ax[k] = SDL_JoystickGetAxis(j, k);
        /* analog triggers as axes 4/5 (resting low): only a clear press counts */
        if (na > 4) { int v = SDL_JoystickGetAxis(j, 4); if (v > 8000) ax[4] = v; }
        if (na > 5) { int v = SDL_JoystickGetAxis(j, 5); if (v > 8000) ax[5] = v; }
    }
}

/* the joystick button index SDL's Android backend gives an Android keycode (keycode_to_SDL) */
static int keycode_to_sdlbtn(int kc) {
    switch (kc) {
    case 96: return 0; case 97: return 1; case 99: return 2; case 100: return 3;
    case 102: return 9; case 103: return 10; case 106: return 7; case 107: return 8;
    case 82: case 108: return 6; case 4: case 109: return 4; case 110: return 5;
    case 104: return 15; case 105: return 16; case 98: return 17; case 101: return 18;
    case 19: return 11; case 20: return 12; case 21: return 13; case 22: return 14; case 23: return 0;
    default: return kc >= 188 && kc <= 203 ? 20 + (kc - 188) : -1;
    }
}
int be_pad_key(int i, int kc) {
    if (i < 0 || i > 3) return -1;
    SDL_GameController *p = g_pads[i];
    if (p) {
        int gb = -1;
        switch (kc) {
        case 96: case 23: gb = SDL_CONTROLLER_BUTTON_A; break;
        case 97:  gb = SDL_CONTROLLER_BUTTON_B; break;
        case 99:  gb = SDL_CONTROLLER_BUTTON_X; break;
        case 100: gb = SDL_CONTROLLER_BUTTON_Y; break;
        case 102: gb = SDL_CONTROLLER_BUTTON_LEFTSHOULDER; break;
        case 103: gb = SDL_CONTROLLER_BUTTON_RIGHTSHOULDER; break;
        case 106: gb = SDL_CONTROLLER_BUTTON_LEFTSTICK; break;
        case 107: gb = SDL_CONTROLLER_BUTTON_RIGHTSTICK; break;
        case 82: case 108: gb = SDL_CONTROLLER_BUTTON_START; break;
        case 4: case 109: gb = SDL_CONTROLLER_BUTTON_BACK; break;
        case 110: gb = SDL_CONTROLLER_BUTTON_GUIDE; break;
        case 19: gb = SDL_CONTROLLER_BUTTON_DPAD_UP; break;
        case 20: gb = SDL_CONTROLLER_BUTTON_DPAD_DOWN; break;
        case 21: gb = SDL_CONTROLLER_BUTTON_DPAD_LEFT; break;
        case 22: gb = SDL_CONTROLLER_BUTTON_DPAD_RIGHT; break;
        case 104: return SDL_GameControllerGetAxis(p, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 8000;
        case 105: return SDL_GameControllerGetAxis(p, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 8000;
        default: {
            SDL_Joystick *pj = SDL_GameControllerGetJoystick(p); int bn = keycode_to_sdlbtn(kc);
            return pj && bn >= 0 && bn < SDL_JoystickNumButtons(pj) && SDL_JoystickGetButton(pj, bn);
        }
        }
        return SDL_GameControllerGetButton(p, (SDL_GameControllerButton)gb);
    }
    if (g_rawjoy[i]) {
        int bn = keycode_to_sdlbtn(kc);
        return bn >= 0 && bn < SDL_JoystickNumButtons(g_rawjoy[i]) && SDL_JoystickGetButton(g_rawjoy[i], bn);
    }
    return -1;
}
void be_pad_rumble(int i, uint16_t lo, uint16_t hi) {
    if (i < 0 || i > 3) return;
    if (g_pads[i]) SDL_GameControllerRumble(g_pads[i], lo, hi, 200);
    else if (g_rawjoy[i]) SDL_JoystickRumble(g_rawjoy[i], lo, hi, 200);
}
#endif
