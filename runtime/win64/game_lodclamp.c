/* Model LOD clamp (0.1.109, TJ: "do the ps4 LOD one").
 *
 * The game's PerfSpecs config (configs/system/system_PerfSpecs.config; PerfSpecConfig: +0x08 spec type,
 * +0x0C LodScaleMultiplier, +0x10 ModelLodClamp, ...) gives each console mode (PS4 Base / Pro, PS5 30 / 60)
 * a "Model LoD Clamp": the most detailed level a model may use. f_140CE5330 applies the chosen spec's
 * clamp through f_141780890 -> f_14175EE20, which writes it into each model's byte +0x54 (low 7 bits;
 * a model's own per-spec override list, section 0x665DA362, wins). Every LOD pick reads that byte and
 * takes max(level by distance, clamp) (f_14175F320, f_1416BD000, f_141793xxx; >= 6 means not drawn).
 * That path is gated only by RenderSettingsUser.RenderEnable (byte 0x147A89150); which spec applies is
 * the spec type (see game_perfspec.c, "Console Settings").
 *
 * Here the byte is raised to RT64_LODCLAMP (port_settings.c, 0 = off .. 5) when a
 * model's data is set up (lift64 PRE_PATCH 0x141762657, end of f_1417624D0) and whenever the game writes
 * it (PRE_PATCH 0x14175EE96). The clamp is limited per model to the lowest level that every look of the
 * model actually has (look table at model +0x90, +0x56 looks, 8 x (u16 first mesh, u16 count) each), so
 * a model with fewer levels keeps its last one instead of vanishing. Only drawing changes: the model's
 * data stays loaded (Model Quality is what drops it from memory). */
#include "rt64.h"
#include <stdint.h>
#include <stdlib.h>
#include <stdatomic.h>

static int g_clamp = -1;
static _Atomic uint64_t g_n, g_lim;

static int clamp_level(void) {
    if (g_clamp < 0) {
        const char *e = getenv("RT64_LODCLAMP");
        int v = e ? atoi(e) : 0;
        if (v < 0) v = 0;
        if (v > 5) v = 5;
        g_clamp = v;
        if (v) rt64_log("lodclamp: models drawn at LOD %d or lower detail (limited per model to its last level)", v);
    }
    return g_clamp;
}

static _Atomic uint64_t g_box;
static int slot_box(uint64_t m, const uint16_t *s, int k) {   /* level k of this look is only a box */
    const uint8_t *mesh = *(const uint8_t *const *)(uintptr_t)(m + 0x98);
    unsigned nm = *(const uint16_t *)(uintptr_t)(m + 0x4c), f = s[2 * k], c = s[2 * k + 1];
    if (!mesh || !c || f + c > nm) return 0;
    uint64_t ni = 0, nv = 0;
    for (unsigned i = f; i < f + c; i++) { ni += *(const uint32_t *)(mesh + 64 * (size_t)i + 28); nv += *(const uint32_t *)(mesh + 64 * (size_t)i + 32); }
    return ni == 36 && nv <= 24;
}
/* the clamp for this model: min(setting, lowest level every look has) */
static uint8_t model_limit(uint64_t m, int c, int count) {
    const uint8_t *lk = *(const uint8_t *const *)(uintptr_t)(m + 0x90);
    unsigned nl = *(const uint8_t *)(uintptr_t)(m + 0x56);
    if (!lk || !nl) return 0;
    int lim = c;
    for (unsigned l = 0; l < nl && l < 64; l++) {
        const uint16_t *s = (const uint16_t *)(lk + 32 * l);
        int last = -1;
        for (int k = 0; k < 6; k++) if (s[2 * k + 1]) last = k;
        if (last < 0) continue;                 /* empty look */
        /* 0.1.132 (TJ: some objects stay cubes for good): many looks' lowest level is a box stand-in (12 triangles,
         * at most 24 vertices; 89 in TJ's 0.1.131 log, about 2,000 per run in 0.1.129). Clamping to that level drew
         * the box forever, also for models the rewrite steps back from it (it only moves the slots before the
         * kept one). The limit is the lowest level that is more than a box. Mesh table m+0x98 (64 bytes each,
         * +28 index count, +32 vertex count; count u16 m+0x4c), set by f_141762BA0 before this runs. */
        while (last > 0 && slot_box(m, s, last)) {
            int u = last - 1; while (u > 0 && !s[2 * u + 1]) u--;
            if (!s[2 * u + 1]) break;
            last = u; if (count) g_box++;
        }
        if (last < lim) lim = last;
    }
    if (lim < c && count) g_lim++;
    return (uint8_t)lim;
}

/* PRE_PATCH 0x14175EE96: the game is about to store clamp v (already & 0x7f) into model m */
uint8_t rt64_lodclamp_for(uint64_t m, uint8_t v) {
    int c = clamp_level();
    if (!c || !m) return v;
    uint8_t lim = model_limit(m, c, 0);
    return v > lim ? v : lim;
}

/* PRE_PATCH 0x141762657: model m's mesh / look pointers are set */
void rt64_lodclamp_model(uint64_t m) {
    int c = clamp_level();
    if (!c || !m) return;
    uint8_t *b = (uint8_t *)(uintptr_t)(m + 0x54);
    uint8_t lim = model_limit(m, c, 1);
    if ((*b & 0x7f) < lim) *b = (uint8_t)((*b & 0x80) | lim);
    uint64_t n = ++g_n;
    if (n == 1 || n == 1000 || n == 10000 || n == 100000)
        rt64_log("lodclamp: %llu models set up so far (%llu limited by their own LOD count, %llu looks kept above a box level)", (unsigned long long)n, (unsigned long long)g_lim, (unsigned long long)g_box);
}
