/* steam_api64.dll offline: no Steam client. SteamAPI_Init must return true
 * (else "Failed to initialize Steam. Make sure your Steam client is running"
 * and the game quits), and SteamAPI_RestartAppIfNecessary must return false.
 * AppID 1817070 (0x1bb9ee, also hard-coded in the exe).
 *
 * The SDK in this build (SteamUser021/023, SteamApps008, SteamUtils010,
 * SteamFriends017, SteamInput006, SteamController008, STEAMUSERSTATS012,
 * STEAMREMOTESTORAGE016, STEAMSCREENSHOTS003) reaches interfaces through
 * SteamInternal_ContextInit + SteamInternal_FindOrCreateUserInterface: each
 * accessor keeps a 3-pointer block {init_fn, counter, storage}; ContextInit
 * calls init_fn(&storage) once and returns &storage. init_fn is guest code,
 * so it is called through the runtime's guest-call entry.
 *
 * Interfaces are fake objects: a vtable of STEAM_SLOTS entries, each a
 * default stub that logs its slot once and returns 0, with the few methods
 * the boot path needs filled in by slot number. Slot numbers come from the
 * Steamworks headers of that interface version; the ones marked VERIFY should
 * be confirmed against the first log run (an unexpected slot shows up as
 * "steam: <iface>#<slot>"). Steam Cloud (ISteamRemoteStorage) ports from
 * runtime/marvel_shims.c (files in <save>/steamcloud). */
#include "win64_shim.h"
#include "rt64.h"
#include <stdlib.h>
#include <stdio.h>

#define STEAM_APPID 1817070u
#define STEAM_SLOTS 96


static uintptr_t g_ctx_counter = 1;
static void *w64_SteamInternal_ContextInit(void **block) {
    /* block[0] = init fn (guest), block[1] = counter, block[2..] = storage */
    if ((uintptr_t)block[1] != g_ctx_counter) {
        uint64_t arg = (uint64_t)(uintptr_t)&block[2];
        rt64_call_guest((uint64_t)(uintptr_t)block[0], 1, &arg);   /* the guest init fn, rcx = storage */
        block[1] = (void *)g_ctx_counter;
    }
    return &block[2];
}

typedef uint64_t (*SlotFn)(void *self, uint64_t a, uint64_t b, uint64_t c);
/* Interface methods are reached from lifted code through the object's vtable, so
 * each slot holds a thunk VA (rt64_thunk_of) of a shim registered under the
 * pseudo-module "steam_vt" (never LoadLibrary'd), like xaudio2.c's vtables. */
#define VT_DLL "steam_vt"
typedef struct { const char *ver; void **vt; void *obj[1]; } FakeIface;

/* ---- default slot: one generated function per slot so the log names it */
#define DEFSLOT(n) static uint64_t slot_##n(void *self, uint64_t a, uint64_t b, uint64_t c) { \
    (void)a; (void)b; (void)c; FakeIface *fi = *(FakeIface **)((char *)self + sizeof(void *)); \
    static int once; if (!once) { once = 1; w64_log("steam: %s#%d (default 0)", fi ? fi->ver : "?", n); } return 0; }
#define D8(b) DEFSLOT(b##0) DEFSLOT(b##1) DEFSLOT(b##2) DEFSLOT(b##3) DEFSLOT(b##4) DEFSLOT(b##5) DEFSLOT(b##6) DEFSLOT(b##7)
DEFSLOT(0) DEFSLOT(1) DEFSLOT(2) DEFSLOT(3) DEFSLOT(4) DEFSLOT(5) DEFSLOT(6) DEFSLOT(7) DEFSLOT(8) DEFSLOT(9)
D8(1) DEFSLOT(18) DEFSLOT(19) D8(2) DEFSLOT(28) DEFSLOT(29) D8(3) DEFSLOT(38) DEFSLOT(39) D8(4) DEFSLOT(48) DEFSLOT(49)
D8(5) DEFSLOT(58) DEFSLOT(59) D8(6) DEFSLOT(68) DEFSLOT(69) D8(7) DEFSLOT(78) DEFSLOT(79) D8(8) DEFSLOT(88) DEFSLOT(89)
DEFSLOT(90) DEFSLOT(91) DEFSLOT(92) DEFSLOT(93) DEFSLOT(94) DEFSLOT(95)
/* ---- methods the boot path needs */
static uint64_t ret_true(void *s, uint64_t a, uint64_t b, uint64_t c) { (void)s; (void)a; (void)b; (void)c; return 1; }
static uint64_t ret_false(void *s, uint64_t a, uint64_t b, uint64_t c) { (void)s; (void)a; (void)b; (void)c; return 0; }
static uint64_t ret_appid(void *s, uint64_t a, uint64_t b, uint64_t c) { (void)s; (void)a; (void)b; (void)c; return STEAM_APPID; }
static uint64_t ret_hsteamuser(void *s, uint64_t a, uint64_t b, uint64_t c) { (void)s; (void)a; (void)b; (void)c; return 1; }
/* CSteamID of an individual account in the public universe: (1<<56)|(1<<52)|(1<<32)|accountid */
/* CSteamID is a class: an MSVC member function returns it through a hidden pointer (rdx),
 * and returns that pointer. */
static uint64_t ret_steamid(void *s, uint64_t a, uint64_t b, uint64_t c) {
    (void)s; (void)b; (void)c;
    if (a) *(uint64_t *)(uintptr_t)a = 0x0110000100000001ull;
    return a;
}
static uint64_t ret_english(void *s, uint64_t a, uint64_t b, uint64_t c) { (void)s; (void)a; (void)b; (void)c; return (uint64_t)(uintptr_t)"english"; }
static uint64_t ret_universe(void *s, uint64_t a, uint64_t b, uint64_t c) { (void)s; (void)a; (void)b; (void)c; return 1; /* k_EUniversePublic */ }
static uint64_t ret_persona(void *s, uint64_t a, uint64_t b, uint64_t c) { (void)s; (void)a; (void)b; (void)c; return (uint64_t)(uintptr_t)"Player"; }

typedef struct { int slot; const char *name; } SlotImpl;
typedef struct { const char *ver; const SlotImpl *impl; } IfaceDef;
static const SlotImpl USER_IMPL[] = { {0, "ret_hsteamuser"}, {1, "ret_true" /* BLoggedOn */}, {2, "ret_steamid" /* GetSteamID */}, {-1, NULL} };
static const SlotImpl APPS_IMPL[] = { {0, "ret_true" /* BIsSubscribed */}, {1, "ret_false" /* BIsLowViolence */},
    {2, "ret_false"}, {3, "ret_false"}, {4, "ret_english" /* GetCurrentGameLanguage */}, {5, "ret_english" /* GetAvailableGameLanguages VERIFY */},
    {6, "ret_true" /* BIsSubscribedApp */}, {7, "ret_true" /* BIsDlcInstalled VERIFY */}, {-1, NULL} };
static const SlotImpl UTILS_IMPL[] = { {2, "ret_universe" /* GetConnectedUniverse VERIFY */}, {9, "ret_appid" /* GetAppID VERIFY */}, {-1, NULL} };
static const SlotImpl FRIENDS_IMPL[] = { {0, "ret_persona" /* GetPersonaName */}, {-1, NULL} };
static const SlotImpl NONE_IMPL[] = { {-1, NULL} };
static const IfaceDef IFACES[] = {
    {"SteamUser021", USER_IMPL}, {"SteamUser023", USER_IMPL}, {"STEAMAPPS_INTERFACE_VERSION008", APPS_IMPL},
    {"SteamUtils010", UTILS_IMPL}, {"SteamFriends017", FRIENDS_IMPL}, {"SteamInput006", NONE_IMPL},
    {"SteamController008", NONE_IMPL}, {"STEAMUSERSTATS_INTERFACE_VERSION012", NONE_IMPL},
    {"STEAMREMOTESTORAGE_INTERFACE_VERSION016", NONE_IMPL /* port marvel_shims.c cloud methods */},
    {"STEAMSCREENSHOTS_INTERFACE_VERSION003", NONE_IMPL},
};

/* The object is {vtable*, FakeIface*} so default slots can name the interface.
 * Object, vtable and record live in guest memory (rt64_heap_alloc), never malloc. */
static void *make_iface(const char *ver) {
    static struct { char ver[64]; void **obj; } cache[32]; static int n;
    for (int i = 0; i < n; i++) if (!strcmp(cache[i].ver, ver)) return cache[i].obj;
    const SlotImpl *impl = NONE_IMPL;
    for (unsigned i = 0; i < sizeof IFACES / sizeof IFACES[0]; i++) if (!strcmp(IFACES[i].ver, ver)) impl = IFACES[i].impl;
    uint64_t *vt = rt64_heap_alloc(NULL, 8 /* HEAP_ZERO_MEMORY */, STEAM_SLOTS * sizeof(uint64_t));
    for (int i = 0; i < STEAM_SLOTS; i++) { char nm[16]; snprintf(nm, sizeof nm, "slot_%d", i); vt[i] = rt64_thunk_of(VT_DLL, nm); }
    for (const SlotImpl *s = impl; s->slot >= 0; s++) vt[s->slot] = rt64_thunk_of(VT_DLL, s->name);
    FakeIface *fi = rt64_heap_alloc(NULL, 8, sizeof *fi + 64);
    char *v = (char *)(fi + 1); snprintf(v, 64, "%s", ver); fi->ver = v; fi->vt = (void **)vt;
    void **obj = rt64_heap_alloc(NULL, 8, 2 * sizeof(void *)); obj[0] = vt; obj[1] = fi;
    if (n < 32) { snprintf(cache[n].ver, sizeof cache[n].ver, "%s", ver); cache[n].obj = obj; n++; }
    w64_log("steam: interface %s", ver);
    return obj;
}
static void *w64_SteamInternal_FindOrCreateUserInterface(int32_t hUser, const char *ver) { (void)hUser; return make_iface(ver); }

static uint8_t w64_SteamAPI_RestartAppIfNecessary(uint32_t appid) { (void)appid; return 0; }
static uint8_t w64_SteamAPI_Init(void) { w64_log("steam: SteamAPI_Init -> true (offline, appid %u)", STEAM_APPID); return 1; }
static uint8_t w64_SteamAPI_IsSteamRunning(void) { return 1; }
static void w64_SteamAPI_RunCallbacks(void) {}
static void w64_SteamAPI_Shutdown(void) {}
static void w64_SteamAPI_RegisterCallback(void *cb, int id) { (void)cb; (void)id; }
static void w64_SteamAPI_UnregisterCallback(void *cb) { (void)cb; }
static int32_t w64_SteamAPI_GetHSteamUser(void) { return 1; }

const W64Shim w64_steam_shims[] = {
    W64_SHIM("steam_api64.dll", SteamAPI_RestartAppIfNecessary), W64_SHIM("steam_api64.dll", SteamAPI_Init),
    W64_SHIM("steam_api64.dll", SteamAPI_IsSteamRunning), W64_SHIM("steam_api64.dll", SteamAPI_RunCallbacks),
    W64_SHIM("steam_api64.dll", SteamAPI_Shutdown), W64_SHIM("steam_api64.dll", SteamAPI_RegisterCallback),
    W64_SHIM("steam_api64.dll", SteamAPI_UnregisterCallback), W64_SHIM("steam_api64.dll", SteamAPI_GetHSteamUser),
    W64_SHIM("steam_api64.dll", SteamInternal_ContextInit), W64_SHIM("steam_api64.dll", SteamInternal_FindOrCreateUserInterface),
#define VS(n) { VT_DLL, "slot_" #n, (W64Fn)slot_##n },
#define VS10(b) VS(b##0) VS(b##1) VS(b##2) VS(b##3) VS(b##4) VS(b##5) VS(b##6) VS(b##7) VS(b##8) VS(b##9)
    VS(0) VS(1) VS(2) VS(3) VS(4) VS(5) VS(6) VS(7) VS(8) VS(9)
    VS10(1) VS10(2) VS10(3) VS10(4) VS10(5) VS10(6) VS10(7) VS10(8)
    VS(90) VS(91) VS(92) VS(93) VS(94) VS(95)
#define VI(f) { VT_DLL, #f, (W64Fn)f },
    VI(ret_true) VI(ret_false) VI(ret_appid) VI(ret_hsteamuser) VI(ret_steamid) VI(ret_english) VI(ret_universe) VI(ret_persona)
    { NULL, NULL, NULL }
};
