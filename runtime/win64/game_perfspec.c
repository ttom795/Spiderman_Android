/* Console performance spec (0.1.109, TJ: "Do all the ps4 base settings, e.g. as low as possible").
 *
 * The game has one perf spec per console mode in configs/system/system_PerfSpecs.config, selected by the
 * global spec type 0x147BE74D8 (1 PS5 30 fps, 2 PS5 60, 3 PS5 60 + RT, 4 PS4 Base, 5 PS4 Pro; from the
 * switch at 0x140CE55C6 and the enum string order). f_140CE5330 picks the spec of that type from the
 * config (array rsp+0x40[type], filled from the config's entries by their +0x08 type) and applies it
 * (gated only by RenderSettingsUser.RenderEnable, 0x147A89150). Other systems read the type directly
 * (traffic: f_141E61xxx / f_141E72xxx, and several "== 3" checks for the RT mode).
 *
 * RT64_PERFSPEC (port_settings.c):
 *   0 = the game's choice, 1 = PS4 Base, 2 = PS4 Base with every spec value pushed to its cheapest
 *   (never raised above the PS4 value):
 *     +0x14 CsmLodCountBias (int, subtracted from the cascade count, minimum 1) -> 8
 *     +0x18 ShadowDrawDistMultiplier 0.25, +0x1C VolumetricFarDistanceMultiplier 0.25,
 *     +0x20 VolumetricResolutionMultiplier 0.1 (game range 0.05 - 2), +0x24 / +0x28 AO radius / distance 0.25,
 *     +0x2C weather splash range, +0x30 weather particle draw distance, +0x34 weather particle density 0.1,
 *     +0x38 volumetric clouds, +0x40 cloud edge blur, +0x42 cloud shadows, +0x43 cloud god rays off.
 *   (+0x0C LodScaleMultiplier and +0x10 ModelLodClamp are left to the spec; the port's "lod" and
 *   "Model LOD Clamp" options cover them.)
 * Hooks: lift64 PRE_PATCH 0x140CE54F2 (type chosen) and 0x140CE5619 (spec about to be applied). If the
 * config has no PS4 Base spec, the game's own choice stays. */
#include "rt64.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define PS4_BASE 4

static int mode(void) {
    static int m = -1;
    if (m < 0) { const char *e = getenv("RT64_PERFSPEC"); m = e ? atoi(e) : 0; if (m < 0 || m > 2) m = 0; }
    return m;
}

/* PRE_PATCH 0x140CE54F2: ecx = spec type the game chose; slots = rsp+0x40, 6 spec pointers by type */
int rt64_perfspec_type(int t, uint64_t slots) {
    int m = mode();
    if (!m) return t;
    const uint64_t *s = (const uint64_t *)(uintptr_t)slots;
    if (!s[PS4_BASE]) { rt64_log("perfspec: no PS4 Base spec in the config; keeping the game's type %d", t); return t; }
    static int said; if (t != PS4_BASE && !said++) rt64_log("perfspec: spec type %d -> %d (PS4 Base)%s", t, PS4_BASE, m == 2 ? ", values lowered" : "");
    return PS4_BASE;
}

static void fmin_at(uint8_t *b, int o, float v) { float f; memcpy(&f, b + o, 4); if (!(f <= v)) memcpy(b + o, &v, 4); }

/* PRE_PATCH 0x140CE5619: rbx = the spec about to be applied */
void rt64_perfspec_lower(uint64_t spec) {
    if (mode() != 2 || !spec) return;
    uint8_t *b = (uint8_t *)(uintptr_t)spec;
    static int logged;
    float o[9]; memcpy(o, b + 0x18, sizeof o);
    int32_t csm; memcpy(&csm, b + 0x14, 4);
    if (!logged) rt64_log("perfspec: PS4 values: csm bias %d, shadow dist x%.2f, fog far x%.2f res x%.2f, AO x%.2f/%.2f, weather x%.2f/%.2f/%.2f, clouds %d (blur %d, shadows %d, god rays %d)",
                          csm, o[0], o[1], o[2], o[3], o[4], o[5], o[6], o[7], b[0x38], b[0x40], b[0x42], b[0x43]);
    if (csm < 8) { csm = 8; memcpy(b + 0x14, &csm, 4); }
    fmin_at(b, 0x18, 0.25f); fmin_at(b, 0x1C, 0.25f); fmin_at(b, 0x20, 0.1f);
    fmin_at(b, 0x24, 0.25f); fmin_at(b, 0x28, 0.25f);
    fmin_at(b, 0x2C, 0.1f); fmin_at(b, 0x30, 0.1f); fmin_at(b, 0x34, 0.1f);
    b[0x38] = 0; b[0x40] = 0; b[0x42] = 0; b[0x43] = 0;
    if (!logged) { logged = 1; rt64_log("perfspec: lowered to csm bias 8, shadow dist / fog far / AO x0.25, fog res x0.1, weather x0.1, clouds off"); }
}
