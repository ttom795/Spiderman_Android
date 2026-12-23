/* Raw input for the 64-bit runtime: RegisterRawInputDevices, GetRawInputData,
 * GetRawInputDeviceInfoW, GetRawInputDeviceList.
 *
 * The window layer (user32.c) turns backend mouse and keyboard events into
 * RAWINPUT records here and posts WM_INPUT with the record's handle while a
 * mouse (usage page 1, usage 2) or keyboard (1, 6) is registered. Records live
 * in a ring of 512; a handle stays valid until the ring wraps (Windows frees
 * it after the WM_INPUT is handled, so the game never keeps one longer).
 * Two devices exist: one mouse and one keyboard. x64 layouts:
 *   RAWINPUTHEADER { DWORD dwType, dwSize; HANDLE hDevice; WPARAM wParam; }      24 bytes
 *   RAWMOUSE  { USHORT usFlags; (pad) USHORT usButtonFlags, usButtonData; ULONG ulRawButtons;
 *               LONG lLastX, lLastY; ULONG ulExtraInformation; }                 24 bytes
 *   RAWKEYBOARD { USHORT MakeCode, Flags, Reserved, VKey; UINT Message; ULONG ExtraInformation; } 16 bytes */
#include "win64_shim.h"
#include "user32_int.h"
#include <string.h>
#include <pthread.h>

#define RIM_TYPEMOUSE    0u
#define RIM_TYPEKEYBOARD 1u
#define RID_INPUT        0x10000003u
#define RID_HEADER       0x10000005u
#define RIDI_PREPARSEDDATA 0x20000005u
#define RIDI_DEVICENAME  0x20000007u
#define RIDI_DEVICEINFO  0x2000000bu
#define RIDEV_REMOVE     0x00000001u
#define RIDEV_NOLEGACY   0x00000030u
#define ERROR_INSUFFICIENT_BUFFER 122u
#define ERROR_INVALID_HANDLE_ 6u
#define ERROR_INVALID_PARAMETER_ 87u
#define DEV_MOUSE    ((uint64_t)0x00010041)
#define DEV_KEYBOARD ((uint64_t)0x00010043)

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { int on; HWND target; uint32_t flags; } g_reg[3];   /* [RI_MOUSE], [RI_KEYBOARD] */

#define RING 512
static struct { uint64_t handle; uint32_t type, size; uint8_t data[24]; } g_ring[RING];
static uint32_t g_seq;

int ri_registered(int kind, HWND *target, int *nolegacy) {
    pthread_mutex_lock(&g_lock);
    int on = g_reg[kind].on;
    if (target) *target = g_reg[kind].target;
    if (nolegacy) *nolegacy = on && (g_reg[kind].flags & RIDEV_NOLEGACY) == RIDEV_NOLEGACY;
    pthread_mutex_unlock(&g_lock);
    return on;
}
static uint64_t push(uint32_t type, const void *d, uint32_t n) {
    pthread_mutex_lock(&g_lock);
    uint32_t s = ++g_seq, i = s % RING;
    uint64_t h = 0x00520000ull | ((uint64_t)s << 24) | i;      /* never 0, unique per record */
    g_ring[i].handle = h; g_ring[i].type = type; g_ring[i].size = n;
    memset(g_ring[i].data, 0, sizeof g_ring[i].data); memcpy(g_ring[i].data, d, n);
    pthread_mutex_unlock(&g_lock);
    return h;
}
uint64_t ri_push_mouse(uint16_t flags, uint16_t bf, int16_t bd, int32_t dx, int32_t dy) {
    uint8_t m[24] = {0};
    memcpy(m, &flags, 2); memcpy(m + 4, &bf, 2); memcpy(m + 6, &bd, 2); memcpy(m + 12, &dx, 4); memcpy(m + 16, &dy, 4);
    return push(RIM_TYPEMOUSE, m, 24);
}
uint64_t ri_push_keyboard(uint16_t mk, uint16_t fl, uint16_t vk, uint32_t msg) {
    uint8_t k[16] = {0};
    memcpy(k, &mk, 2); memcpy(k + 2, &fl, 2); memcpy(k + 6, &vk, 2); memcpy(k + 8, &msg, 4);
    return push(RIM_TYPEKEYBOARD, k, 16);
}

BOOL w64_RegisterRawInputDevices(const uint8_t *devs, uint32_t n, uint32_t cb) {
    if (!devs || cb != 16) { w64_set_last_error(ERROR_INVALID_PARAMETER_); return FALSE; }
    pthread_mutex_lock(&g_lock);
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *d = devs + 16 * i;
        uint16_t page, usage; uint32_t flags; uint64_t hwnd;
        memcpy(&page, d, 2); memcpy(&usage, d + 2, 2); memcpy(&flags, d + 4, 4); memcpy(&hwnd, d + 8, 8);
        int kind = page == 1 && usage == 2 ? RI_MOUSE : page == 1 && usage == 6 ? RI_KEYBOARD : 0;
        w64_log("raw input: %s page %u usage %u flags %#x target %#llx", flags & RIDEV_REMOVE ? "remove" : "register",
                page, usage, flags, (unsigned long long)hwnd);
        if (!kind) continue;                       /* gamepads etc.: XInput covers them */
        if (flags & RIDEV_REMOVE) g_reg[kind].on = 0;
        else { g_reg[kind].on = 1; g_reg[kind].target = (HWND)(uintptr_t)hwnd; g_reg[kind].flags = flags; }
    }
    pthread_mutex_unlock(&g_lock);
    return TRUE;
}

uint32_t w64_GetRawInputData(uint64_t h, uint32_t cmd, uint8_t *data, uint32_t *pcb, uint32_t cbhdr) {
    if (cbhdr != 24 || !pcb || (cmd != RID_INPUT && cmd != RID_HEADER)) { w64_set_last_error(ERROR_INVALID_PARAMETER_); return (uint32_t)-1; }
    pthread_mutex_lock(&g_lock);
    uint32_t i = (uint32_t)(h & 0xFFFF) % RING;
    if (g_ring[i].handle != h || !h) { pthread_mutex_unlock(&g_lock); w64_set_last_error(ERROR_INVALID_HANDLE_); return (uint32_t)-1; }
    uint32_t total = 24 + g_ring[i].size, need = cmd == RID_HEADER ? 24 : total;
    if (!data) { *pcb = need; pthread_mutex_unlock(&g_lock); return 0; }
    if (*pcb < need) { *pcb = need; pthread_mutex_unlock(&g_lock); w64_set_last_error(ERROR_INSUFFICIENT_BUFFER); return (uint32_t)-1; }
    uint64_t dev = g_ring[i].type == RIM_TYPEMOUSE ? DEV_MOUSE : DEV_KEYBOARD, wp = 0;   /* RIM_INPUT */
    memcpy(data, &g_ring[i].type, 4); memcpy(data + 4, &total, 4); memcpy(data + 8, &dev, 8); memcpy(data + 16, &wp, 8);
    if (cmd == RID_INPUT) memcpy(data + 24, g_ring[i].data, g_ring[i].size);
    pthread_mutex_unlock(&g_lock);
    return need;
}

/* RAWINPUTDEVICELIST { HANDLE hDevice; DWORD dwType; } = 16 bytes */
uint32_t w64_GetRawInputDeviceList(uint8_t *list, uint32_t *pn, uint32_t cb) {
    if (!pn || cb != 16) { w64_set_last_error(ERROR_INVALID_PARAMETER_); return (uint32_t)-1; }
    if (!list) { *pn = 2; return 0; }
    if (*pn < 2) { *pn = 2; w64_set_last_error(ERROR_INSUFFICIENT_BUFFER); return (uint32_t)-1; }
    uint64_t m = DEV_MOUSE, k = DEV_KEYBOARD; uint32_t tm = RIM_TYPEMOUSE, tk = RIM_TYPEKEYBOARD;
    memset(list, 0, 32);
    memcpy(list, &m, 8); memcpy(list + 8, &tm, 4); memcpy(list + 16, &k, 8); memcpy(list + 24, &tk, 4);
    return 2;
}

/* sizes: DEVICENAME in characters, the rest in bytes */
uint32_t w64_GetRawInputDeviceInfoW(uint64_t dev, uint32_t cmd, void *data, uint32_t *pcb) {
    if (!pcb) { w64_set_last_error(ERROR_INVALID_PARAMETER_); return (uint32_t)-1; }
    int mouse = dev == DEV_MOUSE;
    if (!mouse && dev != DEV_KEYBOARD) { w64_set_last_error(ERROR_INVALID_HANDLE_); return (uint32_t)-1; }
    if (cmd == RIDI_DEVICENAME) {
        const char *nm = mouse ? "\\\\?\\HID#VID_045E&PID_0001#1&0&0000#{378de44c-56ef-11d1-bc8c-00a0c91405dd}"
                               : "\\\\?\\HID#VID_045E&PID_0002#1&0&0000#{884b96c3-56ef-11d1-bc8c-00a0c91405dd}";
        uint32_t n = (uint32_t)strlen(nm) + 1;
        if (!data || *pcb < n) { uint32_t had = *pcb; *pcb = n; if (!data) return 0; (void)had; w64_set_last_error(ERROR_INSUFFICIENT_BUFFER); return (uint32_t)-1; }
        WCHAR *w = data; for (uint32_t i = 0; i < n; i++) w[i] = (unsigned char)nm[i];
        return n - 1;
    }
    if (cmd == RIDI_DEVICEINFO) {
        /* RID_DEVICE_INFO { DWORD cbSize, dwType; union { mouse: dwId, dwNumberOfButtons, dwSampleRate, fHasHorizontalWheel;
         *   keyboard: dwType, dwSubType, dwKeyboardMode, dwNumberOfFunctionKeys, dwNumberOfIndicators, dwNumberOfKeysTotal } } = 32 */
        if (!data) { *pcb = 32; return 0; }
        if (*pcb < 32) { *pcb = 32; w64_set_last_error(ERROR_INSUFFICIENT_BUFFER); return (uint32_t)-1; }
        uint32_t v[8] = { 32, mouse ? RIM_TYPEMOUSE : RIM_TYPEKEYBOARD };
        if (mouse) { v[2] = 256; v[3] = 5; v[4] = 0; v[5] = 1; }
        else { v[2] = 81; v[3] = 0; v[4] = 1; v[5] = 12; v[6] = 3; v[7] = 101; }
        memcpy(data, v, 32);
        return 32;
    }
    if (cmd == RIDI_PREPARSEDDATA) { *pcb = 0; return 0; }   /* not a HID device to the game */
    w64_set_last_error(ERROR_INVALID_PARAMETER_);
    return (uint32_t)-1;
}

const W64Shim w64_rawinput_shims[] = {
    W64_SHIM("USER32.dll", RegisterRawInputDevices), W64_SHIM("USER32.dll", GetRawInputData),
    W64_SHIM("USER32.dll", GetRawInputDeviceList),   W64_SHIM("USER32.dll", GetRawInputDeviceInfoW),
    { NULL, NULL, NULL }
};
void rt64_register_shims(const W64Shim *table, int prio) __attribute__((weak));
static void __attribute__((constructor(21))) reg(void) { if (rt64_register_shims) rt64_register_shims(w64_rawinput_shims, 20); }
