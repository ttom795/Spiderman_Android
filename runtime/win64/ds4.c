/* A virtual DualShock 4 (USB, VID 054C PID 09CC) for the game's libScePad.
 *
 * With "EnableLibScePad" = 1 (the game's default) the game reads controllers
 * through Sony's libScePad, which finds pads with SetupAPI (HID interface
 * class), opens them with CreateFileW on the interface path, checks them with
 * HidD_GetAttributes / HidP_GetCaps / HidD_GetFeature, and then reads 64-byte
 * USB input reports with ReadFile (WriteFile: rumble and light bar). Seen as a
 * PS4 pad, the game shows PlayStation button prompts and uses the touchpad
 * button for the map.
 *
 * This file answers those calls for one pad. The device handle is a SEQPACKET
 * socket (k32_file.c ds4 path, "stream" file object): a thread here sends one
 * report every 4 ms, built from the same state the XInput layer gives (the
 * phone's controller), so a
 * ReadFile returns one report each, as from a real HID device. Output reports
 * the game writes are read back here and turned into rumble.
 *
 * SetupDi calls for other device classes (the display adapter query) still
 * fail as before. Every first call of each function is logged ("ds4: ..."). */
#include "win64_shim.h"
#include "rt64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>

#define ERROR_NO_MORE_ITEMS 259u
#define ERROR_INSUFFICIENT_BUFFER 122u
#define ERROR_INVALID_DATA 13u
#define ERROR_NOT_SUPPORTED_ 50u
#define HIDP_STATUS_SUCCESS ((LONG)0x00110000)
#define HIDP_STATUS_INVALID_PREPARSED_DATA ((LONG)0xC0110001)

void rt64_pad_state(uint8_t *state);                           /* xinput.c: XInput-style state of pad 0 */
void be_pad_rumble(int i, uint16_t lo, uint16_t hi);           /* user32 backend */

static const GUID HID_GUID = {0x4D1E55B2, 0xF16F, 0x11CF, {0x88,0xCB,0x00,0x11,0x11,0x00,0x00,0x30}};
static const char DS4_PATH[] = "\\\\?\\hid#vid_054c&pid_09cc&mi_03#7&2d3a8f1c&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}";
static const char DS4_INSTANCE[] = "HID\\VID_054C&PID_09CC&MI_03\\7&2D3A8F1C&0&0000";
#define DS4_SET ((HANDLE)(uintptr_t)0xD54D5E70ull)       /* the one device-info set we hand out */
#define DS4_PREPARSED ((void *)(uintptr_t)0xD54D5E78ull)

static int ds4_wanted(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("RT64_DS4"); v = !(e && *e == '0'); }
    return v;
}
#define FIRST(name, ...) do { static int seen_; if (!seen_) { seen_ = 1; w64_log("ds4: " name, ##__VA_ARGS__); } } while (0)

static int guid_eq(const GUID *a, const GUID *b) { return a && b && !memcmp(a, b, sizeof *a); }
static size_t put_w(WCHAR *dst, size_t cap, const char *s) {   /* chars written incl NUL (cap 0: just count) */
    size_t n = strlen(s) + 1;
    if (dst && cap) { size_t m = n < cap ? n : cap; for (size_t i = 0; i < m; i++) dst[i] = (WCHAR)(unsigned char)s[i]; dst[m - 1] = 0; }
    return n;
}

/* ---------------------------------------------------------------- SetupAPI */
static HANDLE w64_SetupDiGetClassDevsW(const GUID *g, LPCWSTR enumr, HWND w, DWORD flags) {
    (void)enumr; (void)w;
    if (ds4_wanted() && guid_eq(g, &HID_GUID)) { FIRST("SetupDiGetClassDevsW(HID, flags %#x) -> one DualShock 4", flags); return DS4_SET; }
    FIRST("SetupDiGetClassDevsW(other class %08x) -> failed", g ? g->Data1 : 0);
    w64_set_last_error(ERROR_NOT_SUPPORTED_);
    return (HANDLE)(intptr_t)-1;
}
static BOOL w64_SetupDiDestroyDeviceInfoList(HANDLE h) { (void)h; return TRUE; }
/* SP_DEVICE_INTERFACE_DATA { DWORD cbSize; GUID InterfaceClassGuid; DWORD Flags; ULONG_PTR Reserved; } (32 bytes) */
static BOOL w64_SetupDiEnumDeviceInterfaces(HANDLE set, void *devinfo, const GUID *g, DWORD index, uint8_t *data) {
    (void)devinfo;
    FIRST("SetupDiEnumDeviceInterfaces(index %u)", index);
    if (set != DS4_SET || index > 0 || (g && !guid_eq(g, &HID_GUID)) || !data) { w64_set_last_error(ERROR_NO_MORE_ITEMS); return FALSE; }
    memcpy(data + 4, &HID_GUID, 16);
    DWORD fl = 1; memcpy(data + 20, &fl, 4);              /* SPINT_ACTIVE */
    uint64_t r = 1; memcpy(data + 24, &r, 8);
    return TRUE;
}
/* SP_DEVINFO_DATA { DWORD cbSize; GUID ClassGuid; DWORD DevInst; ULONG_PTR Reserved; } (32 bytes) */
static void fill_devinfo(uint8_t *d) {
    static const GUID HIDCLASS = {0x745A17A0, 0x74D3, 0x11D0, {0xB6,0xFE,0x00,0xA0,0xC9,0x0F,0x57,0xDA}};
    memcpy(d + 4, &HIDCLASS, 16);
    DWORD inst = 1; memcpy(d + 20, &inst, 4);
    uint64_t r = 1; memcpy(d + 24, &r, 8);
}
static BOOL w64_SetupDiGetDeviceInterfaceDetailW(HANDLE set, void *ifdata, uint8_t *detail, DWORD size, DWORD *required, uint8_t *devinfo) {
    (void)ifdata;
    FIRST("SetupDiGetDeviceInterfaceDetailW(size %u)", size);
    if (set != DS4_SET) { w64_set_last_error(ERROR_NO_MORE_ITEMS); return FALSE; }
    DWORD need = 4 + (DWORD)(strlen(DS4_PATH) + 1) * 2;
    if (need < 8) need = 8;
    if (required) *required = need;
    if (devinfo) fill_devinfo(devinfo);
    if (!detail || size < need) { w64_set_last_error(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    put_w((WCHAR *)(detail + 4), (size - 4) / 2, DS4_PATH);
    return TRUE;
}
static BOOL w64_SetupDiEnumDeviceInfo(HANDLE set, DWORD index, uint8_t *devinfo) {
    FIRST("SetupDiEnumDeviceInfo(index %u)", index);
    if (set != DS4_SET || index > 0 || !devinfo) { w64_set_last_error(ERROR_NO_MORE_ITEMS); return FALSE; }
    fill_devinfo(devinfo);
    return TRUE;
}
static BOOL w64_SetupDiGetDeviceInstanceIdW(HANDLE set, void *devinfo, WCHAR *buf, DWORD size, DWORD *required) {
    (void)devinfo;
    FIRST("SetupDiGetDeviceInstanceIdW");
    if (set != DS4_SET) { w64_set_last_error(ERROR_NO_MORE_ITEMS); return FALSE; }
    DWORD need = (DWORD)strlen(DS4_INSTANCE) + 1;
    if (required) *required = need;
    if (!buf || size < need) { w64_set_last_error(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    put_w(buf, size, DS4_INSTANCE);
    return TRUE;
}
/* Registry properties: strings (REG_SZ / REG_MULTI_SZ) for the ones a pad lookup asks about. */
static BOOL w64_SetupDiGetDeviceRegistryPropertyW(HANDLE set, void *devinfo, DWORD prop, DWORD *type, uint8_t *buf, DWORD size, DWORD *required) {
    (void)devinfo;
    static int logged[64];
    if (prop < 64 && !logged[prop]) { logged[prop] = 1; w64_log("ds4: SetupDiGetDeviceRegistryPropertyW(property %u)", prop); }
    if (set != DS4_SET) { w64_set_last_error(ERROR_NO_MORE_ITEMS); return FALSE; }
    const char *s = NULL; int multi = 0;
    switch (prop) {
    case 0: s = "Wireless Controller"; break;                            /* SPDRP_DEVICEDESC */
    case 1: s = "HID\\VID_054C&PID_09CC&REV_0100&MI_03"; multi = 1; break; /* SPDRP_HARDWAREID */
    case 2: s = "HID\\VID_054C&PID_09CC&MI_03"; multi = 1; break;        /* SPDRP_COMPATIBLEIDS */
    case 5: s = "HIDClass"; break;                                       /* SPDRP_CLASS */
    case 7: s = "Sony Interactive Entertainment"; break;                 /* SPDRP_MFG (index 11 below too) */
    case 11: s = "Sony Interactive Entertainment"; break;
    case 12: s = "Wireless Controller"; break;                           /* SPDRP_FRIENDLYNAME */
    case 14: s = "\\Device\\00000042"; break;                            /* SPDRP_PHYSICAL_DEVICE_OBJECT_NAME */
    case 36: s = "{6c1f4cb0-4a8d-11ee-8c90-0242ac120002}"; break;      /* SPDRP_BASE_CONTAINERID */
    default: w64_set_last_error(ERROR_INVALID_DATA); return FALSE;
    }
    DWORD need = (DWORD)(strlen(s) + 1 + multi) * 2;
    if (type) *type = multi ? 7 : 1;
    if (required) *required = need;
    if (!buf || size < need) { w64_set_last_error(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    put_w((WCHAR *)buf, size / 2, s);
    if (multi) ((WCHAR *)buf)[strlen(s) + 1] = 0;
    return TRUE;
}
static BOOL w64_SetupDiGetDeviceInterfacePropertyW(HANDLE set, void *ifdata, const void *key, DWORD *type, void *buf, DWORD size, DWORD *required, DWORD flags) {
    (void)set; (void)ifdata; (void)key; (void)type; (void)buf; (void)size; (void)required; (void)flags;
    FIRST("SetupDiGetDeviceInterfacePropertyW -> not found");
    w64_set_last_error(1168u /* ERROR_NOT_FOUND */);
    return FALSE;
}
static BOOL w64_SetupDiOpenDeviceInterfaceW(HANDLE set, LPCWSTR path, DWORD flags, uint8_t *data) {
    (void)path; (void)flags;
    FIRST("SetupDiOpenDeviceInterfaceW");
    if (set != DS4_SET || !data) { w64_set_last_error(ERROR_NO_MORE_ITEMS); return FALSE; }
    memcpy(data + 4, &HID_GUID, 16);
    DWORD fl = 1; memcpy(data + 20, &fl, 4);
    return TRUE;
}

/* ---------------------------------------------------------------- HID.DLL */
static void w64_HidD_GetHidGuid(GUID *g) { if (g) *g = HID_GUID; }
/* HIDD_ATTRIBUTES { ULONG Size; USHORT VendorID, ProductID, VersionNumber; } */
static BOOL w64_HidD_GetAttributes(HANDLE h, uint8_t *a) {
    (void)h;
    FIRST("HidD_GetAttributes -> 054C:09CC");
    if (!a) return FALSE;
    uint16_t v[3] = { 0x054C, 0x09CC, 0x0100 };
    memcpy(a + 4, v, 6);
    return TRUE;
}
static BOOL w64_HidD_GetPreparsedData(HANDLE h, void **pp) { (void)h; FIRST("HidD_GetPreparsedData"); if (pp) *pp = DS4_PREPARSED; return pp != NULL; }
static BOOL w64_HidD_FreePreparsedData(void *p) { (void)p; return TRUE; }
/* Value caps of a USB DualShock 4 (its report descriptor, flattened): inputs are the four sticks,
 * the two triggers, the hat and the vendor block after them; output is report 0x05 (rumble, light
 * bar); features are the vendor reports (0x02 IMU calibration, 0x12 pairing, 0xA3 firmware ...). */
typedef struct { uint16_t page, usage; uint8_t id; uint16_t bits, count; int32_t lmax; int null; } VCap;
static const VCap IN_CAPS[] = {
    { 0x01, 0x30, 1, 8, 1, 255, 0 }, { 0x01, 0x31, 1, 8, 1, 255, 0 }, { 0x01, 0x32, 1, 8, 1, 255, 0 },
    { 0x01, 0x35, 1, 8, 1, 255, 0 }, { 0x01, 0x39, 1, 4, 1, 7, 1 }, { 0xFF00, 0x20, 1, 6, 1, 127, 0 },
    { 0x01, 0x33, 1, 8, 1, 255, 0 }, { 0x01, 0x34, 1, 8, 1, 255, 0 }, { 0xFF00, 0x21, 1, 8, 54, 255, 0 },
};
static const VCap OUT_CAPS[] = { { 0xFF00, 0x22, 0x05, 8, 31, 255, 0 } };
static const struct { uint8_t id; uint16_t count; } FEAT[] = {
    {0x02,36},{0x04,46},{0x08,3},{0x10,4},{0x11,2},{0x12,15},{0x13,22},{0x14,16},{0x15,44},
    {0x80,6},{0x81,6},{0x82,5},{0x83,1},{0x84,4},{0x85,6},{0x86,6},{0x87,35},{0x88,34},{0x89,2},
    {0x90,5},{0x91,3},{0x92,3},{0x93,12},{0xA0,6},{0xA1,1},{0xA2,1},{0xA3,48},{0xA4,13},{0xA5,21},
    {0xA6,21},{0xA7,1},{0xA8,1},{0xA9,8},{0xAA,1},{0xAB,57},{0xAC,57},{0xAD,11},{0xAE,1},{0xAF,2},
    {0xB0,63},{0xF0,63},{0xF1,63},{0xF2,15},
};
#define NIN (int)(sizeof IN_CAPS / sizeof *IN_CAPS)
#define NOUT (int)(sizeof OUT_CAPS / sizeof *OUT_CAPS)
#define NFEAT (int)(sizeof FEAT / sizeof *FEAT)
/* usage page / usage of each feature report, as in the DS4 descriptor: 0x02-0x11 on 0xFF00,
 * 0x12/0x13 on 0xFF02, 0x14/0x15 on 0xFF05, 0x80 and up on 0xFF80 */
static VCap feat_cap(int i) {
    uint8_t id = FEAT[i].id; uint16_t page = 0xFF00, usage;
    static const uint8_t low[] = { 0x02, 0x04, 0x08, 0x10, 0x11 }; static const uint8_t lowu[] = { 0x24, 0x23, 0x25, 0x26, 0x27 };
    usage = 0x20;
    for (int k = 0; k < 5; k++) if (low[k] == id) usage = lowu[k];
    if (id == 0x12 || id == 0x13) { page = 0xFF02; usage = id == 0x12 ? 0x21 : 0x22; }
    else if (id == 0x14 || id == 0x15) { page = 0xFF05; usage = id == 0x14 ? 0x20 : 0x21; }
    else if (id >= 0x80 && id <= 0x89) { page = 0xFF80; usage = (uint16_t)(0x20 + (id - 0x80)); }
    else if (id >= 0x90 && id <= 0x93) { page = 0xFF80; usage = (uint16_t)(0x30 + (id - 0x90)); }
    else if (id >= 0xA0 && id <= 0xA6) { page = 0xFF80; usage = (uint16_t)(0x40 + (id - 0xA0)); }
    else if (id >= 0xF0 && id <= 0xF2) { page = 0xFF80; usage = (uint16_t)(0x47 + (id - 0xF0)); }
    else if (id >= 0xA7) { page = 0xFF80; usage = (uint16_t)(0x4A + (id - 0xA7)); }
    VCap c = { page, usage, id, 8, FEAT[i].count, 255, 0 };
    return c;
}
/* HIDP_VALUE_CAPS, 72 bytes */
static void put_vcap(uint8_t *v, const VCap *c, uint16_t index) {
    memset(v, 0, 72);
    memcpy(v + 0, &c->page, 2); v[2] = c->id;
    uint16_t bf = 2; memcpy(v + 4, &bf, 2);               /* Data,Var,Abs */
    uint16_t lu = 0x05, lp = 0x01; memcpy(v + 8, &lu, 2); memcpy(v + 10, &lp, 2);
    v[15] = 1;                                            /* IsAbsolute */
    v[16] = (uint8_t)c->null;                             /* HasNull */
    memcpy(v + 18, &c->bits, 2); memcpy(v + 20, &c->count, 2);
    int32_t lmax = c->lmax, zero = 0; memcpy(v + 40, &zero, 4); memcpy(v + 44, &lmax, 4);
    int32_t pmax = c->null ? 315 : 0; memcpy(v + 48, &zero, 4); memcpy(v + 52, &pmax, 4);
    memcpy(v + 56, &c->usage, 2);                          /* NotRange.Usage */
    memcpy(v + 68, &index, 2);                             /* NotRange.DataIndex */
}
/* HIDP_CAPS: Usage, UsagePage, Input/Output/FeatureReportByteLength, Reserved[17], then the counts. */
static LONG w64_HidP_GetCaps(void *pp, uint16_t *caps) {
    FIRST("HidP_GetCaps -> gamepad, reports 64/32/64");
    if (pp != DS4_PREPARSED || !caps) return HIDP_STATUS_INVALID_PREPARSED_DATA;
    memset(caps, 0, 64);
    caps[0] = 0x05; caps[1] = 0x01;                      /* Usage gamepad, UsagePage generic desktop */
    caps[2] = 64; caps[3] = 32; caps[4] = 64;            /* USB DualShock 4 report sizes */
    caps[22] = 1;                                        /* NumberLinkCollectionNodes */
    caps[23] = 1; caps[24] = NIN; caps[25] = NIN + 14;   /* input button caps (14 buttons), value caps, data indices */
    caps[26] = 0; caps[27] = NOUT; caps[28] = NOUT;
    caps[29] = 0; caps[30] = NFEAT; caps[31] = NFEAT;
    return HIDP_STATUS_SUCCESS;
}
static LONG w64_HidP_GetValueCaps(int type, uint8_t *vc, uint16_t *len, void *pp) {
    static int logged[3];
    if (type >= 0 && type < 3 && !logged[type]) { logged[type] = 1; w64_log("ds4: HidP_GetValueCaps(type %d, room for %u)", type, len ? *len : 0); }
    if (pp != DS4_PREPARSED || !len) return HIDP_STATUS_INVALID_PREPARSED_DATA;
    int n = type == 0 ? NIN : type == 1 ? NOUT : type == 2 ? NFEAT : 0;
    int room = *len, k = n < room ? n : room;
    for (int i = 0; i < k && vc; i++) {
        if (type == 0) put_vcap(vc + 72 * i, &IN_CAPS[i], (uint16_t)(14 + i));
        else if (type == 1) put_vcap(vc + 72 * i, &OUT_CAPS[i], (uint16_t)i);
        else { VCap c = feat_cap(i); put_vcap(vc + 72 * i, &c, (uint16_t)i); }
    }
    *len = (uint16_t)k;
    return room < n ? (LONG)0xC0110007 /* HIDP_STATUS_BUFFER_TOO_SMALL */ : HIDP_STATUS_SUCCESS;
}
/* Feature reports: 0x02 IMU calibration, 0x12 pairing info (MAC), 0xA3 firmware info. */
static BOOL w64_HidD_GetFeature(HANDLE h, uint8_t *buf, DWORD n) {
    (void)h;
    if (!buf || !n) return FALSE;
    uint8_t id = buf[0];
    static int logged[256];
    if (!logged[id]) { logged[id] = 1; w64_log("ds4: HidD_GetFeature(report %#x, %u bytes)", id, n); }
    memset(buf + 1, 0, n - 1);
    if (id == 0x02 && n >= 37) {
        int16_t v[17] = { 0, 0, 0, 8887, -8887, 8887, -8887, 8887, -8887, 540, 540, 8192, -8192, 8192, -8192, 8192, -8192 };
        memcpy(buf + 1, v, sizeof v);
    } else if (id == 0x12 && n >= 16) {
        static const uint8_t mac[6] = { 0x42, 0x13, 0x37, 0x54, 0x4D, 0x00 };
        memcpy(buf + 1, mac, 6);
        buf[7] = 0x08; buf[8] = 0x25; buf[9] = 0x00;
    } else if (id == 0xA3 && n >= 49) {
        /* libScePad (f_1435BC6D0) keeps little-endian fields at 33 (u16), 35 (u16, hardware version:
         * a pad below 0x3100 is refused and re-probed every 0.5 s — the prompt flicker in 0.1.31/32),
         * 37 (u32), 41 (u16), 43 (u16, firmware version), 45 (u32). Values of a late CUH-ZCT2. */
        memcpy(buf + 1, "Sep 21 2018", 11); memcpy(buf + 17, "04:50:51", 8);
        static const uint8_t tail[16] = { 0x01, 0x00, 0x00, 0xB4, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x07, 0xA0, 0x10, 0x20, 0x00, 0xA0 };
        memcpy(buf + 33, tail, 16);
    } else if (id == 0x81 && n >= 7) {
        static const uint8_t mac[6] = { 0x00, 0x4D, 0x54, 0x37, 0x13, 0x42 };
        memcpy(buf + 1, mac, 6);
    }
    return TRUE;
}
static BOOL w64_HidD_SetFeature(HANDLE h, void *buf, DWORD n) { (void)h; (void)buf; FIRST("HidD_SetFeature(%u bytes)", n); return TRUE; }
static BOOL put_str(WCHAR *buf, DWORD bytes, const char *s) {
    if (!buf || bytes < 2) return FALSE;
    put_w(buf, bytes / 2, s);
    return TRUE;
}
static BOOL w64_HidD_GetManufacturerString(HANDLE h, WCHAR *buf, DWORD n) { (void)h; return put_str(buf, n, "Sony Interactive Entertainment"); }
static BOOL w64_HidD_GetProductString(HANDLE h, WCHAR *buf, DWORD n) { (void)h; return put_str(buf, n, "Wireless Controller"); }
static BOOL w64_HidD_GetSerialNumberString(HANDLE h, WCHAR *buf, DWORD n) { (void)h; return put_str(buf, n, "42133754 4d00"); }

/* ------------------------------------------------------------ the device */
/* XINPUT_GAMEPAD buttons */
enum { XU = 0x1, XD = 0x2, XL = 0x4, XR = 0x8, XSTART = 0x10, XBACK = 0x20, XLS = 0x40, XRS = 0x80,
       XLB = 0x100, XRB = 0x200, XGUIDE = 0x400, XA = 0x1000, XB = 0x2000, XX = 0x4000, XY = 0x8000 };
static uint8_t stick8(int16_t v, int invert) {
    int x = v / 256 + 128;
    if (invert) x = 255 - x;
    return (uint8_t)(x < 0 ? 0 : x > 255 ? 255 : x);
}
/* USB input report 0x01 from the XInput-style state (the same sources the XInput layer reads). */
static void build_report(uint8_t r[64], uint8_t counter, uint16_t ts) {
    uint8_t st[16] = {0};
    rt64_pad_state(st);
    uint16_t b; int16_t lx, ly, rx, ry;
    memcpy(&b, st + 4, 2);
    /* Short taps are held for at least 150 ms: the game samples the pad once per frame, and at
     * 15-25 fps (or across a hitch) a quick tap fell between two frames and was missed (0.1.37). */
    {
        static uint64_t until[16]; static uint16_t latched;
        struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
        uint64_t ms = (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
        for (int k = 0; k < 16; k++) {
            uint16_t m = (uint16_t)(1u << k);
            if ((b & m) && !(latched & m)) until[k] = ms + 150;      /* new press */
            if (b & m) latched |= m;
            else if (latched & m) { if (ms >= until[k]) latched &= (uint16_t)~m; }
        }
        b |= latched;
    } memcpy(&lx, st + 8, 2); memcpy(&ly, st + 10, 2); memcpy(&rx, st + 12, 2); memcpy(&ry, st + 14, 2);
    uint8_t lt = st[6], rt = st[7];
    memset(r, 0, 64);
    r[0] = 0x01;
    r[1] = stick8(lx, 0); r[2] = stick8(ly, 1); r[3] = stick8(rx, 0); r[4] = stick8(ry, 1);   /* DS4: Y down = 255 */
    int u = !!(b & XU), d = !!(b & XD), l = !!(b & XL), rr = !!(b & XR);
    int hat = 8;
    if (u && rr) hat = 1; else if (d && rr) hat = 3; else if (d && l) hat = 5; else if (u && l) hat = 7;
    else if (u) hat = 0; else if (rr) hat = 2; else if (d) hat = 4; else if (l) hat = 6;
    r[5] = (uint8_t)hat | (b & XX ? 0x10 : 0) | (b & XA ? 0x20 : 0) | (b & XB ? 0x40 : 0) | (b & XY ? 0x80 : 0);
    r[6] = (b & XLB ? 0x01 : 0) | (b & XRB ? 0x02 : 0) | (lt > 30 ? 0x04 : 0) | (rt > 30 ? 0x08 : 0) |
           (b & XSTART ? 0x20 : 0) | (b & XLS ? 0x40 : 0) | (b & XRS ? 0x80 : 0);
    /* Back/Select = touchpad click (the map on PS4); Guide = PS button */
    r[7] = (uint8_t)((b & XGUIDE ? 0x01 : 0) | (b & XBACK ? 0x02 : 0) | (counter << 2));
    r[8] = lt; r[9] = rt;
    memcpy(r + 10, &ts, 2);
    r[12] = 0x20;
    int16_t accel_y = 8192;                               /* lying flat, gravity on one axis */
    memcpy(r + 21, &accel_y, 2);
    r[30] = 0x1B;                                         /* cable connected, battery full */
    r[33] = 0; r[35] = 0x80; r[39] = 0x80;                /* no touches */
}

static void *producer(void *arg) {
    int fd = (int)(intptr_t)arg;
    uint8_t r[64], counter = 0; uint16_t ts = 0;
    uint16_t last_b = 0; int logged_input = 0;
    struct timespec next; clock_gettime(CLOCK_MONOTONIC, &next);
    for (;;) {
        build_report(r, counter, ts);
        counter = (uint8_t)((counter + 1) & 0x3F); ts = (uint16_t)(ts + 188);   /* 5.33 us units: 4 ms */
        if (!logged_input && (r[5] != 0x08 || r[6] || (r[7] & 3))) {
            logged_input = 1; w64_log("ds4: first button press reaches the game's pad (report bytes %02x %02x %02x)", r[5], r[6], r[7]);
        }
        (void)last_b;
        if (send(fd, r, sizeof r, MSG_DONTWAIT | MSG_NOSIGNAL) < 0 && errno != EAGAIN && errno != EWOULDBLOCK) break;
        /* output reports from the game (rumble at bytes 4/5 of report 0x05) */
        uint8_t o[64];
        ssize_t n;
        while ((n = recv(fd, o, sizeof o, MSG_DONTWAIT)) > 0) {
            if (o[0] == 0x05 && n >= 6) be_pad_rumble(0, (uint16_t)(o[5] * 257), (uint16_t)(o[4] * 257));
        }
        if (n == 0) break;                                /* the game closed the handle */
        next.tv_nsec += 4000000; if (next.tv_nsec >= 1000000000) { next.tv_nsec -= 1000000000; next.tv_sec++; }
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL) == EINTR) {}
    }
    close(fd);
    w64_log("ds4: device handle closed");
    return NULL;
}
/* k32_file.c: CreateFileW on a HID interface path. Returns the game's end of a SEQPACKET socket
 * (one report per read), or -1 when the path is not our pad. */
int rt64_ds4_open(const char *path) {
    if (!ds4_wanted() || strncasecmp(path, "\\\\?\\hid#vid_054c&pid_09cc", 25)) return -1;
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) < 0) { w64_log("ds4: socketpair failed (errno %d)", errno); return -1; }
    int small = 64 * 16;                                  /* a few reports queued at most: stays current */
    setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &small, sizeof small);
    pthread_t t;
    if (pthread_create(&t, NULL, producer, (void *)(intptr_t)sv[1])) { close(sv[0]); close(sv[1]); return -1; }
    pthread_detach(t);
    w64_log("ds4: game opened the DualShock 4 (reports every 4 ms from the phone's controller)");
    return sv[0];
}

#define F(dll, fn) { dll, #fn, (W64Fn)w64_##fn }
static const W64Shim ds4_shims[] = {
    F("SETUPAPI.dll", SetupDiGetClassDevsW), F("SETUPAPI.dll", SetupDiDestroyDeviceInfoList),
    F("SETUPAPI.dll", SetupDiEnumDeviceInterfaces), F("SETUPAPI.dll", SetupDiGetDeviceInterfaceDetailW),
    F("SETUPAPI.dll", SetupDiEnumDeviceInfo), F("SETUPAPI.dll", SetupDiGetDeviceInstanceIdW),
    F("SETUPAPI.dll", SetupDiGetDeviceRegistryPropertyW), F("SETUPAPI.dll", SetupDiGetDeviceInterfacePropertyW),
    F("SETUPAPI.dll", SetupDiOpenDeviceInterfaceW),
    F("HID.DLL", HidD_GetHidGuid), F("HID.DLL", HidD_GetAttributes), F("HID.DLL", HidD_GetPreparsedData),
    F("HID.DLL", HidD_FreePreparsedData), F("HID.DLL", HidP_GetCaps), F("HID.DLL", HidP_GetValueCaps),
    F("HID.DLL", HidD_GetFeature), F("HID.DLL", HidD_SetFeature), F("HID.DLL", HidD_GetManufacturerString),
    F("HID.DLL", HidD_GetProductString), F("HID.DLL", HidD_GetSerialNumberString),
    { NULL, NULL, NULL }
};
#undef F
static void __attribute__((constructor)) ds4_register(void) { rt64_register_shims(ds4_shims, RT64_PRIO_REAL); }
