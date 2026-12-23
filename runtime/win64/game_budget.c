/* The game's GPU memory sizes, fitted to phones.

   Turnip lets a 3.6 GB phone have about 1.8 GB of GPU memory in all. The PC
   game asks for more than that before it has loaded a level, and CreateHeap then
   fails with E_OUTOFMEMORY (the game's "more video memory than your system can
   currently support" box). Three sizes do it, all set before the renderer makes
   its pools, so they are changed here, from D3D12CreateDevice (which comes first):

   1. The memory budget table (the console-style "EXE / InitAllocator / AssetHeap /
      ManagedBuffer / TextureAlloc..." list) at 0x147b11700: { entry *items; int count; },
      entry { const char *name; uint32_t len; uint32_t crc; uint64_t bytes; }.
        ManagedBuffer   800 MB    one CPU-visible heap for geometry, made in one go
        TextureAlloc*   1000+ MB  the texture pool limits (Low is 1000 MB)
   2. The light limit from the game's render config (4096), parsed into
      0x147a887d8 before the device is made. "Light Grid Data Buffer" is
      16 bytes x (limit << 12): 256 MB. Every user of the limit reads this one value.

   The sizes follow the phone's RAM: below 4.5 GB, 192 MB for geometry and for
   textures, 192 MB of sound banks and 512 lights (a 32 MB light grid); above that,
   about a tenth of RAM each (the PC sizes from 8 GB up) and 1024 lights below 6 GB. */
#include "rt64.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysinfo.h>
#include <time.h>
#include <stdatomic.h>

extern float rt64_lod_mul;
extern float rt64_stream_mul;
extern float rt64_inst_mul;
extern uint64_t rt64_stg_bytes;
#define BUDGET_TABLE 0x147b11700ull
#define LIGHT_LIMIT  0x147a887d8ull
#define MB (1ull << 20)

typedef struct { const char *name; uint32_t len; uint32_t crc; uint64_t bytes; } Budget;

static uint64_t clamp_u64(uint64_t v, uint64_t lo, uint64_t hi) { return v < lo ? lo : v > hi ? hi : v; }

static uint64_t device_ram(void) {
    const char *fake = getenv("RT64_RAM_MB");               /* host tests: act like a phone */
    if (fake && atoi(fake) > 0) return (uint64_t)atoi(fake) * MB;
    struct sysinfo si;
    return sysinfo(&si) == 0 ? (uint64_t)si.totalram * si.mem_unit : 4096 * MB;
}

/* 0.1.102: the game's big CPU pools, capped on 3-4 GB phones (TJ: "Add the caps then build").
 * They are reserved up front and backed by the page file (virt.c), so only the pages the game touches
 * cost RAM; a smaller pool keeps its allocator from spreading over more pages, and the room goes to
 * geometry (768 MB is the least at which the player model loads). Too small a pool can stop the game,
 * so each one can be changed without a rebuild: RT64_POOL_<Name>=<MB>
 * in the environment, 0 = the game's own size. The pool report in the log shows how much of each is
 * really used. */
static const struct { const char *name; unsigned mb; } k_pool_caps[] = {
    /* 0.1.102 log: no effect. The game reserves these before D3D12CreateDevice (regions still 828/680 MB),
     * and they are barely in RAM anyway (AssetHeap 13 of 828 MB, FileSystem 89-152 of 680). Off by default. */
    { "AssetHeap", 0 }, { "FileSystem", 0 }, { "InitAllocator", 0 }, { "DynamicHeap", 0 }, { "Physics", 0 },
};
static struct { char name[24]; uint64_t bytes; } g_pool[32]; static int g_npool;
static uint64_t pool_cap(const char *name, uint32_t len) {
    for (size_t i = 0; i < sizeof k_pool_caps / sizeof k_pool_caps[0]; i++) {
        if (strlen(k_pool_caps[i].name) != len || memcmp(k_pool_caps[i].name, name, len)) continue;
        char key[48]; snprintf(key, sizeof key, "RT64_POOL_%s", k_pool_caps[i].name);
        const char *e = getenv(key);
        uint64_t mb = e ? (uint64_t)strtoull(e, NULL, 10) : k_pool_caps[i].mb;
        return mb * MB;                                     /* 0: leave the game's size */
    }
    return 0;
}

static void budget_table(uint64_t ram) {
    Budget *items = *(Budget **)(uintptr_t)BUDGET_TABLE;
    int count = *(int *)(uintptr_t)(BUDGET_TABLE + 8);
    if (!items || count <= 0 || count > 64 || !rt64_in_image((uint64_t)(uintptr_t)items)) {
        rt64_log("budgets: table not found (count %d); leaving the game's sizes", count);
        return;
    }
    uint64_t tenth = ram / 10 / (64 * MB) * (64 * MB);
    uint64_t geo = clamp_u64(tenth, 384 * MB, 800 * MB);
    uint64_t tex = clamp_u64(tenth, 384 * MB, 4096 * MB);
    uint64_t snd = 0;                                   /* 0: leave SoundBankAlloc */
    uint64_t upload = 0;                                /* 0: leave RenderAlloc (the per-frame upload ring) */
    if (ram < 4608 * MB) {
        /* 3-4 GB phones: the game, its GPU memory (the same RAM) and Android share it; 0.1.15
         * was killed for low memory at the menu with 680 MB + 1.5 GB in use. */
        geo = 192 * MB; tex = 192 * MB; snd = 192 * MB;
        /* 0.1.19/0.1.20 were killed for low memory at ~41 s, just as the game reached its
         * title-screen set-up (system available ~215 MB, swap nearly full): less again. */
        geo = 128 * MB; tex = 96 * MB; snd = 128 * MB; upload = 64 * MB;
        /* 0.1.25 still killed (GPU 1.45 GB + game pools). Each of these is one GPU heap made at
         * start-up (log: ManagedBuffer = the 128 MB CPU-visible heap at 2.4 s, TextureAlloc = the
         * 96 MB one, RenderAlloc = the two 64 MB upload heaps at ~11 s), so the GPU total drops by
         * what is cut here: 32 + 32 + 2 x 32 = 128 MB, and 32 MB of sound banks on the CPU side. */
        /* 0.1.27 tried geo 96 / tex 64 / snd 96 / upload 32 MB with 256 MB of reported video memory:
         * the GPU total went UP (1523 vs 1458 MB: the game added overflow heaps, 16 MB each, and "Tex
         * Usage 193MB / Tex Budget 64MB"), and the intro video never started (no BinkOpen in 135 s;
         * 0.1.25 opened it at ~35 s). Back to the 0.1.21 sizes; the page file keeps memory in hand. */
        /* 0.1.41: only the per-frame upload ring (RenderAlloc, the two 64 MB upload heaps) goes to
         * 32 MB: at 384x216 a frame uploads little, and it is the one pool whose overflow is not the
         * 16 MB "flags 0" default-heap pages (those come from the buffer allocator f_1418F6C60, traced
         * in 0.1.40). -64 MB of GPU memory. RT64_UPLOAD_MB overrides. */
        upload = 32 * MB;
        /* 0.1.65: geometry 128 -> 192 MB: the "cube" stand-ins are meshes the game could not stream in time, and
         * the staging buffer cut (-64 MB) pays for it. RT64_GEO_MB overrides. */
        geo = 192 * MB;
        /* 0.1.70 (user 20:29: "increase geometry"): 320 MB, paid for by small-texture packing (d3d12_bridge.c,
         * ~6000 tiny textures at a few KB each instead of ~64 KB). RT64_GEO_MB overrides. */
        geo = 320 * MB;
        /* 0.1.77 (user 22:54: "drop sound to a minimum"): the sound-bank pool 128 -> 16 MB of CPU memory.
         * The phone gives the game no audio device ("mmdevice: no audio device"). RT64_SND_MB overrides. */
        /* 0.1.78: 16 MB left the game on a blank screen (log 89396f1d: no audio start-up, main thread waiting
         * 14 of 20 s): 64 MB. */
        snd = 64 * MB;
    }
    { const char *e = getenv("RT64_SND_MB"); if (e && atoi(e) > 0) snd = (uint64_t)atoi(e) * MB; }
    { const char *e = getenv("RT64_GEO_MB"); if (e && atoi(e) > 0) geo = (uint64_t)atoi(e) * MB; }
    { const char *e = getenv("RT64_STG_MB"); if (e) rt64_stg_bytes = (uint64_t)atoi(e) * MB; }
    {
        const char *e = getenv("RT64_UPLOAD_MB");
        if (e && atoi(e) > 0) upload = (uint64_t)atoi(e) * MB;
    }
    {   /* 0.1.101: the whole table once, to find more pools worth capping */
        char line[1500]; int o = snprintf(line, sizeof line, "budgets: the game's memory table (%d entries):", count);
        for (int i = 0; i < count && o < (int)sizeof line - 48; i++) {
            Budget *b = &items[i];
            if (!b->name || !rt64_in_image((uint64_t)(uintptr_t)b->name) || b->len == 0 || b->len > 64) continue;
            o += snprintf(line + o, sizeof line - o, " %.*s %llu MB;", (int)b->len, b->name, (unsigned long long)(b->bytes / MB));
        }
        rt64_log("%s", line);
    }
    for (int i = 0; i < count; i++) {
        Budget *b = &items[i];
        if (!b->name || !rt64_in_image((uint64_t)(uintptr_t)b->name) || b->len == 0 || b->len > 64) continue;
        uint64_t cap = 0;
        if (b->len == 13 && !memcmp(b->name, "ManagedBuffer", 13)) cap = geo;
        else if (b->len >= 12 && !memcmp(b->name, "TextureAlloc", 12)) cap = tex;
        else if (snd && b->len == 14 && !memcmp(b->name, "SoundBankAlloc", 14)) cap = snd;
        else if (upload && b->len == 11 && !memcmp(b->name, "RenderAlloc", 11)) cap = upload;
        else if (ram < 4608 * MB) cap = pool_cap(b->name, b->len);
        if (cap && b->bytes > cap) {
            rt64_log("budgets: %.*s %llu MB -> %llu MB", (int)b->len, b->name,
                     (unsigned long long)(b->bytes / MB), (unsigned long long)(cap / MB));
            b->bytes = cap;
        }
        if (b->bytes >= 32 * MB && g_npool < 32) {   /* names for the pool report (virt.c) */
            snprintf(g_pool[g_npool].name, sizeof g_pool[g_npool].name, "%.*s", (int)(b->len < 23 ? b->len : 23), b->name);
            g_pool[g_npool].bytes = b->bytes; g_npool++;
        }
    }
}

/* The game's pool name for a reservation of exactly this size (first match), or NULL. */
const char *rt64_budget_pool_name(size_t bytes) {
    for (int i = 0; i < g_npool; i++) if (g_pool[i].bytes == bytes) return g_pool[i].name;
    return NULL;
}

static void light_limit(uint64_t ram) {
    int *limit = (int *)(uintptr_t)LIGHT_LIMIT;
    int want = ram < 4608 * MB ? 256 : ram < 6144 * MB ? 1024 : 4096;
    if (*limit <= 0 || *limit > 8191) {                     /* not what the render config gives: leave it */
        rt64_log("budgets: light limit is %d (not set yet?); leaving it", *limit);
        return;
    }
    if (*limit > want) {
        rt64_log("budgets: light limit %d -> %d (light grid %d MB -> %d MB)", *limit, want,
                 (*limit << 12) * 16 >> 20, (want << 12) * 16 >> 20);
        *limit = want;
    }
}

void rt64_game_budgets(void) {
    static int done;
    if (done) return;
    done = 1;
    if (!rt64_in_image(BUDGET_TABLE) || !rt64_in_image(LIGHT_LIMIT)) return;
    uint64_t ram = device_ram();
    rt64_log("budgets: fitting GPU memory to %llu MB of RAM", (unsigned long long)(ram / MB));
    budget_table(ram);
    light_limit(ram);
    {
        const char *e = getenv("RT64_LOD_MUL");
        if (e && atof(e) >= 0.01 && atof(e) <= 1.0) rt64_lod_mul = (float)atof(e);
        rt64_log("budgets: level-of-detail distance x%.2f (Lowest 0.40 -> %.2f)", rt64_lod_mul, 0.4f * rt64_lod_mul);
    }
    {
        const char *e = getenv("RT64_STREAM_MUL");
        if (e && atof(e) >= 0.01 && atof(e) <= 1.0) rt64_stream_mul = (float)atof(e);   /* 0.01: 0.1.110 "stand-ins only" */
        rt64_log("budgets: streaming zone radius x%.2f", rt64_stream_mul);
    }
    {
        const char *e = getenv("RT64_INST_MUL");
        if (e && atof(e) >= 1.0 && atof(e) <= 1000.0) rt64_inst_mul = (float)atof(e);
        rt64_log(rt64_inst_mul >= 1000.0f ? "budgets: model instantiation: no time limit (x%.0f), everything ready is placed each frame" : "budgets: model instantiation time per frame x%.1f", rt64_inst_mul);
    }
}

/* 0.1.140: the RAM the port plans for (RT64_RAM_MB; 0 = this phone's). */
uint64_t rt64_ram_plan(void) { return device_ram(); }

/* The video memory the game is told about (DXGI DedicatedVideoMemory and the LOCAL
   QueryVideoMemoryInfo budget it logs as "VMEM Budget" and re-reads every frame). Turnip
   reports half the RAM (1811 MB on a 3.6 GB phone), but that RAM is shared with the
   process and Android; a smaller figure makes the game's streaming aim lower.
   0 = report what the driver says. */
uint64_t rt64_gpu_report_cap(void) {
    static uint64_t cap = UINT64_MAX;
    if (cap == UINT64_MAX) {
        uint64_t ram = device_ram();
        /* 3-4 GB: 1024 MB (2048 in 0.1.66 only; 256 in 0.1.27 stalled the start-up).
         * 0.1.140 (TJ: use the set RAM regardless of hardware): 6 GB+ reports half the planned RAM instead of the
         * driver's figure (half the phone's real RAM), so a bigger phone never shows the game more. */
        cap = ram < 4608 * MB ? 1024 * MB : ram < 6144 * MB ? 2048 * MB : ram / 2;
        if (cap) rt64_log("budgets: video memory reported to the game capped at %llu MB", (unsigned long long)(cap / MB));
    }
    return cap;
}

/* The budget reported with the game's real D3D12 usage in QueryVideoMemoryInfo (d3d11_bridge.c).
   GPU memory is the phone's RAM: on a 3.6 GB phone the game was killed with ~1.8 GB of it in use
   plus ~0.55 GB of process memory. 1.3 GB leaves room; the menu alone sits at ~1.1-1.3 GB, so the
   world loads with lower texture detail instead of growing until Android kills it.
   RT64_GPU_BUDGET_MB overrides; 0 = leave DXVK's numbers.
   0.1.66: 1300 -> 2048 MB on 3-4 GB phones. The 0.1.65 log had the game at 1874 MB against 1300 for
   minutes: it cannot get under (textures are already 4x4 on our side, which it does not know), and
   over budget its streamer holds back, a likely reason for the cube stand-ins and missing models.
   Real GPU memory is held down by our own cuts (texture size, pools), not by this figure.
   0.1.67: back to 1300. Log a506d128: the player was still missing with the game under its 2048 budget
   (so the budget was not the cause), and the game used the room to grow its 16 MB buffer pool pages
   7 -> 23 (+256 MB of GPU memory). */
uint64_t rt64_gpu_usage_budget(void) {
    static uint64_t b = UINT64_MAX;
    if (b == UINT64_MAX) {
        const char *e = getenv("RT64_GPU_BUDGET_MB");
        uint64_t ram = device_ram();
        /* 0.1.140: 6 GB+ planned RAM gets 2/5 of it (at least 2560 MB) instead of DXVK's own figure, which
         * follows the phone's real RAM. */
        uint64_t big = ram / 5 * 2; if (big < 2560 * MB) big = 2560 * MB;
        b = e ? (uint64_t)strtoull(e, NULL, 10) * MB
              : ram < 4608 * MB ? 1300 * MB : ram < 6144 * MB ? 2560 * MB : big;
    }
    return b;
}

/* Shadows off (port_settings.c): read by the
   lift64 PRE_PATCH code in the game's shadow-caster submission, which then sees no casters. */
int rt64_no_shadows;
int rt64_shadow_q = 2;   /* 0 off, 1 "256" (atlas 1/8), 2 full */
float rt64_inst_mul = 8.0f;   /* 0.1.129: x8. 0.1.127/0.1.128 had no limit (x1000) and TJ saw much longer loading; 0.1.126 and before x4. lift64 PRE_PATCH 0x14162391F.. : zone/asset instantiation budgets x this (0.1.80) */
float rt64_stream_mul = 1.0f; /* lift64 PRE_PATCH 0x141F82B4F / 0x141F82C37: streaming-zone load / keep radius x this (0.1.75) */
float rt64_lod_mul = 0.1f;   /* lift64 PRE_PATCH 0x1418914DA: LOD distance scale x this. 0.5 until 0.1.49, 0.35 until 0.1.62, 0.25 in 0.1.63, 1.0 in 0.1.64; 0.1 since 0.1.65 (user 17:06: "reduce the lod down to 0.1"). */
/* "Buf STG", the streaming upload staging buffer (lift64 PRE_PATCH 0x1418FFFD0): 128 MB in the game; 64 MB here (0.1.65). RT64_STG_MB overrides, 0 = the game's size. */
uint64_t rt64_stg_bytes = 64ull << 20;


/* Texture mip drop (lift64 PRE_PATCH at every read of the game's texture quality level Q,
   0x14609DB14: Ultra 0 .. Low 3). The streamer drops min(Q - min(Q, tex[0x99]), tex[0x98]) mips
   per texture, so at Low Q is raised to 3 + rt64_tex_extra; tex[0x98] (the most mips that texture
   can drop) still caps it. Each extra mip dropped is a quarter of the memory of the one above.
   RT64_TEX_EXTRA overrides (0 = the game's own Low). */
int rt64_tex_extra = 4;
void rt64_tex_q(void) {
    static int init;
    if (!init) { const char *e = getenv("RT64_TEX_EXTRA"); if (e) rt64_tex_extra = atoi(e); init = 1; }
    volatile uint32_t *q = (volatile uint32_t *)(uintptr_t)0x14609DB14ull;
    uint32_t v = *q, want = 3u + (uint32_t)rt64_tex_extra;
    static uint32_t seen = 0xFFFFFFFFu;
    if (v != seen && v != want) { seen = v; rt64_log("textures: the game's quality level is %u; using %u", v, v < want ? want : v); }
    if (v < want) *q = want;
}
/* how many mips each texture ends up dropping: one histogram line after 2000 and after 20000 textures */
void rt64_tex_note(uint32_t dropped) {
    static _Atomic unsigned n, h[8];
    if (dropped > 7) dropped = 7;
    h[dropped]++;
    unsigned k = ++n;
    if (k == 2000 || k == 20000)
        rt64_log("textures: mips dropped per texture after %u textures (quality level %u): 0:%u 1:%u 2:%u 3:%u 4:%u 5:%u 6:%u 7+:%u",
                 k, *(volatile uint32_t *)(uintptr_t)0x14609DB14ull, h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7]);
}

/* 0.1.115: how the game's asset instantiation loop (f_141624930, main thread) ends each frame. Stand-in boxes
 * stay up until their object is instantiated here, so this tells whether the per-frame time budget is what
 * holds them back (budget hits) or whether there was nothing ready to instantiate (loading is behind).
 * Logged every 20 s. */
/* 0.1.133: who holds the model buffer pool (static ManagedBuffer 0x1478B8160, "geo" 192 MB), and room kept in it
 * for Spider-Man. TJ's 0.1.132 log: the pool filled about a minute into gameplay (192.0 of 192.0 MB, 11 MB of
 * requests did not fit) and every model load that came after failed (194 "model load FAILED", all with complete
 * data), among them characters\hero\hero_spiderman_classic\hero_spiderman_classic.model (866,499 indices) right
 * after the pool was full: so whether he loaded or stayed a cube depended on the order things streamed in ("it's
 * random now"). 28 call sites share this pool (exe strings passed as the allocation name: Decal, DefaultModel,
 * Main spline mesh data, VertexPaint, BasicMesh, BasicPrim, TerrainMeshManager, VFX Key-frames data, Weather
 * Particle Indices; models pass their own path, model +0x10).
 *   f_141863A40(pool, flags, size r8d, data r9, name [rsp+0x28], 2) -> allocation record (32 bytes in the array at
 *   pool +0x508; +0x1c size, +0x14 offset) or 0; f_141864040(pool, &record) frees (or queues the free when pool
 *   +0x5d0 < +0x5d4). Pool +0x4c8 bytes handed out, +0x4d8 pool size.
 * Room for Spider-Man: a model's main geometry buffer (call at 0x141762005 in f_141761C40, return 0x14176200A; a
 * failure there makes the load fail cleanly, the same as a full pool) for a model that is not under
 * characters\hero\ is turned away when it would leave less than RT64_GEO_HERO_MB (16) minus what hero models
 * already hold. Nothing else is turned away (other callers do not all check for 0). A model with no readable name
 * is never turned away. */
#define GEO_POOL 0x1478B8160ull
enum { G_HERO, G_CHAR, G_MODEL, G_TERRAIN, G_SPLINE, G_VPAINT, G_DECAL, G_VFX, G_WEATHER, G_BASIC, G_DEFAULT, G_OTHER, G_N };
static const char *const g_gname[G_N] = { "Spider-Man (characters\\hero)", "other characters", "other models", "terrain", "splines",
                                          "vertex paint", "decals", "VFX", "weather", "basic meshes", "default models", "other" };
#define GEO_REC_N 65536u
static uint8_t g_geo_cls[GEO_REC_N];                          /* class per allocation record (0x80: skin weights), 0xff none */
static _Atomic int64_t g_geo_live[G_N], g_geo_nofit[G_N], g_geo_wlive;
static _Atomic uint64_t g_geo_held_n, g_geo_held_b;
static _Atomic int g_geo_init;
static int64_t g_geo_hero_mb = -1;
static char g_geo_first_model[160], g_geo_first_hero[160];
static _Atomic int g_geo_named_model, g_geo_named_hero, g_geo_unnamed;
static int geo_is_model_call(uint64_t ret) {
    return ret == 0x14176200Aull || ret == 0x14176182Cull || ret == 0x141763D68ull || ret == 0x141763D9Aull ||
           ret == 0x141763DCCull || ret == 0x141763DFFull;
}
/* lower-case copy of the name with '/' as '\', at most n - 1 chars; 0 if there is none */
static size_t geo_name(uint64_t tag, char *out, size_t n) {
    if (!tag || tag < 0x10000ull) { out[0] = 0; return 0; }
    const char *s = (const char *)(uintptr_t)tag; size_t k = 0;
    for (; k + 1 < n && s[k]; k++) { char ch = s[k]; if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a'); if (ch == '/') ch = '\\'; out[k] = ch; }
    out[k] = 0; return k;
}
static int geo_class(uint64_t tag, uint64_t ret, int *named) {
    char nm[160]; size_t k = geo_name(tag, nm, sizeof nm); *named = k > 0;
    if (geo_is_model_call(ret)) {
        if (!k) return G_MODEL;
        if (strstr(nm, "characters\\hero\\")) return G_HERO;
        if (strstr(nm, "characters\\")) return G_CHAR;
        return G_MODEL;
    }
    if (!k) return G_OTHER;
    if (!strncmp(nm, "terrain", 7)) return G_TERRAIN;
    if (!strncmp(nm, "main spline", 11)) return G_SPLINE;
    if (!strncmp(nm, "vertexpaint", 11)) return G_VPAINT;
    if (!strncmp(nm, "decal", 5)) return G_DECAL;
    if (!strncmp(nm, "vfx", 3)) return G_VFX;
    if (!strncmp(nm, "weather", 7)) return G_WEATHER;
    if (!strncmp(nm, "basic", 5)) return G_BASIC;
    if (!strncmp(nm, "defaultmodel", 12)) return G_DEFAULT;
    return G_OTHER;
}
static void geo_init(void) {
    int z = 0;
    if (atomic_load(&g_geo_init) == 2) return;
    if (atomic_compare_exchange_strong(&g_geo_init, &z, 1)) {
        memset(g_geo_cls, 0xff, sizeof g_geo_cls);
        const char *e = getenv("RT64_GEO_HERO_MB");
        g_geo_hero_mb = e ? atoll(e) : 16;
        if (g_geo_hero_mb < 0) g_geo_hero_mb = 0;
        atomic_store(&g_geo_init, 2);
    } else while (atomic_load(&g_geo_init) != 2) { }
}
/* PRE_PATCH 0x141863A7C (after the pool / size checks, rsp = entry - 0x68): 0 = turn the request away */
int rt64_geo_admit(uint64_t pool, uint32_t size, uint64_t tag, uint64_t ret) {
    if (pool != GEO_POOL || ret != 0x14176200Aull) return 1;
    geo_init();
    if (!g_geo_hero_mb) return 1;
    int named; int cl = geo_class(tag, ret, &named);
    if (!named || cl == G_HERO) return 1;
    const uint8_t *p = (const uint8_t *)(uintptr_t)pool; uint64_t used, cap; memcpy(&used, p + 0x4c8, 8); memcpy(&cap, p + 0x4d8, 8);
    int64_t keep = g_geo_hero_mb * (int64_t)MB - atomic_load(&g_geo_live[G_HERO]);
    if (keep <= 0 || (uint64_t)keep >= cap) return 1;
    if (used + size <= cap - (uint64_t)keep) return 1;
    atomic_fetch_add(&g_geo_held_n, 1); atomic_fetch_add(&g_geo_held_b, size);
    atomic_fetch_add(&g_geo_nofit[cl], size);
    return 0;
}
/* PRE_PATCH 0x141863ABF (f_141863770 returned rax; rsp = entry - 0x68: size [rsp+0x80], name [rsp+0x90], return [rsp+0x68]) */
void rt64_geo_done(uint64_t pool, uint64_t rec, uint32_t size, uint64_t tag, uint64_t ret) {
    if (pool != GEO_POOL) return;
    geo_init();
    int named; int cl = geo_class(tag, ret, &named);
    if (geo_is_model_call(ret)) {
        if (!named) atomic_fetch_add(&g_geo_unnamed, 1);
        else if (cl == G_HERO) { if (!atomic_exchange(&g_geo_named_hero, 1)) geo_name(tag, g_geo_first_hero, sizeof g_geo_first_hero); }
        else if (!atomic_exchange(&g_geo_named_model, 1)) geo_name(tag, g_geo_first_model, sizeof g_geo_first_model);
    }
    if (!rec) { atomic_fetch_add(&g_geo_nofit[cl], size); return; }
    uint64_t base; memcpy(&base, (const uint8_t *)(uintptr_t)pool + 0x508, 8);
    if (rec < base) return;
    uint64_t idx = (rec - base) >> 5; if (idx >= GEO_REC_N) return;
    uint32_t sz; memcpy(&sz, (const uint8_t *)(uintptr_t)rec + 0x1c, 4);
    g_geo_cls[idx] = (uint8_t)(cl | (ret == 0x14176182Cull ? 0x80 : 0));
    atomic_fetch_add(&g_geo_live[cl], sz);
    if (ret == 0x14176182Cull) atomic_fetch_add(&g_geo_wlive, sz);
}
/* PRE_PATCH 0x141864040 (free: rcx pool, rdx &record), same tests as the function before it frees or queues */
void rt64_geo_free(uint64_t pool, uint64_t slot) {
    if (pool != GEO_POOL || !slot || atomic_load(&g_geo_init) != 2) return;
    const uint8_t *p = (const uint8_t *)(uintptr_t)pool;
    if (!p[0x5f2]) return;
    uint64_t rec; memcpy(&rec, (const void *)(uintptr_t)slot, 8); if (!rec) return;
    uint32_t q0, q1, used; memcpy(&q0, p + 0x5d0, 4); memcpy(&q1, p + 0x5d4, 4); memcpy(&used, (const uint8_t *)(uintptr_t)rec + 0x18, 4);
    if (q0 >= q1 && !used) return;
    uint64_t base; memcpy(&base, p + 0x508, 8);
    if (rec < base) return;
    uint64_t idx = (rec - base) >> 5; if (idx >= GEO_REC_N) return;
    uint8_t c = g_geo_cls[idx]; if (c == 0xff) return;
    g_geo_cls[idx] = 0xff;
    uint32_t sz; memcpy(&sz, (const uint8_t *)(uintptr_t)rec + 0x1c, 4);
    atomic_fetch_sub(&g_geo_live[c & 0x7f], sz);
    if (c & 0x80) atomic_fetch_sub(&g_geo_wlive, sz);
}
static void geo_report(void) {
    if (atomic_load(&g_geo_init) != 2) return;
    char line[1200]; int o = snprintf(line, sizeof line, "geometry pool by owner, MB in use (did not fit so far):");
    for (int i = 0; i < G_N && o < (int)sizeof line - 80; i++) {
        int64_t l = atomic_load(&g_geo_live[i]), nf = atomic_load(&g_geo_nofit[i]);
        if (!l && !nf) continue;
        o += snprintf(line + o, sizeof line - o, " %s %.1f (%.1f);", g_gname[i], l / 1048576.0, nf / 1048576.0);
    }
    if (o < (int)sizeof line - 160)
        o += snprintf(line + o, sizeof line - o, " skin weights of all models %.1f; room kept for Spider-Man %lld MB, %llu model loads (%.1f MB) turned away to keep it",
                      atomic_load(&g_geo_wlive) / 1048576.0, (long long)g_geo_hero_mb, (unsigned long long)atomic_load(&g_geo_held_n),
                      atomic_load(&g_geo_held_b) / 1048576.0);
    rt64_log("%s", line);
    static int named_once;
    if (!named_once && (g_geo_named_model || g_geo_named_hero || g_geo_unnamed)) {
        named_once = 1;
        rt64_log("geometry pool: model names seen (first other model \"%s\", first Spider-Man model \"%s\"; %d loads without a name)",
                 g_geo_first_model, g_geo_first_hero, atomic_load(&g_geo_unnamed));
    }
}

void rt64_inst_exit(int by_budget, double budget_s) {
    static unsigned n_budget, n_empty; static double sum_budget; static uint64_t t0;
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    if (!t0) t0 = now;
    if (by_budget) { n_budget++; sum_budget += budget_s; } else n_empty++;
    if (now - t0 >= 20000000000ull) {
        rt64_log("instantiation: in %.0f s the loop stopped %u times on its time budget (avg %.1f ms, x%.1f) and %u times with nothing ready",
                 (double)(now - t0) / 1e9, n_budget, n_budget ? sum_budget * 1000.0 / n_budget : 0.0, rt64_inst_mul, n_empty);
        n_budget = n_empty = 0; sum_budget = 0; t0 = now;
        /* 0.1.122 (TJ: is the geometry pool full of empty space, or does the game need spare room?): the model
         * buffer pool (static object 0x1478B8160, used by f_141763D10 for every model's vertex/UV/colour/index
         * buffers through f_141863A40 -> f_141863770). Fields read from that code: +0x4b0 pool size, +0x4c8 bytes
         * handed out (exact request sizes; placement is 256-byte aligned), +0x4d0 bytes of requests that did not
         * fit (running total), +0x4b8 set when a request did not fit (cleared on the next free), +0x4c0 set
         * when the allocation-slot table was full (ManagedBufferMaxAllocs, +0x5cc). */
        const uint8_t *pool = (const uint8_t *)(uintptr_t)0x1478B8160ull;
        uint64_t psz, pused, pfail, pflag, pslot; uint32_t pmax;
        memcpy(&psz, pool + 0x4b0, 8); memcpy(&pused, pool + 0x4c8, 8); memcpy(&pfail, pool + 0x4d0, 8);
        memcpy(&pflag, pool + 0x4b8, 8); memcpy(&pslot, pool + 0x4c0, 8); memcpy(&pmax, pool + 0x5cc, 4);
        /* 0.1.123: +0x4b0 is the high-water mark (f_141863770 keeps the larger of it and +0x4c8), not the size;
         * the size is +0x4d8 (set by f_141863B10 when the heap is made). */
        uint64_t pcap; memcpy(&pcap, pool + 0x4d8, 8);
        rt64_log("geometry pool: %.1f MB handed out, most so far %.1f MB, of %.1f MB; requests that did not fit so far %.1f MB%s%s; max allocations %u",
                 pused / 1048576.0, psz / 1048576.0, pcap / 1048576.0, pfail / 1048576.0,
                 pflag ? ", FULL now" : "", pslot ? ", allocation slots ran out" : "", pmax);
        /* 0.1.123: the model-mesh GPU registry (static object 0x1460588A0, slot allocator at +0x138: +0x18 capacity,
         * +0x1c slots in use; f_14177EB..: capacity = RenderSettingsUser.ModelSubsetGpuRegistrySize (0x147A8915C,
         * default 0xC000) plus up to 0x10000 - that). Every mesh of every loaded model takes one slot in
         * f_1417804D0, the LOD meshes lowlod no longer draws included; when none is free the mesh stays
         * unregistered (+0x2e = 0xffff). */
        { uint32_t rcap, ruse; const uint8_t *reg = (const uint8_t *)(uintptr_t)(0x1460588A0ull + 0x138);
          memcpy(&rcap, reg + 0x18, 4); memcpy(&ruse, reg + 0x1c, 4);
          static uint32_t rpeak; if (ruse > rpeak) rpeak = ruse;
          extern unsigned long long rt64_mesh_reg_skipped(void);
          rt64_log("model mesh registry: %u of %u slots in use (most so far %u)%s; empty meshes left out so far %llu", ruse, rcap, rpeak,
                   rcap && ruse >= rcap ? ", FULL now" : "", rt64_mesh_reg_skipped()); }
        /* 0.1.139: the scene object GPU registry (f_1419116C0 on the static object 0x147A42F80, called from the
         * renderer set-up at 0x1416FE04F): "Scene Gpu Registry" is one 128-byte GPU entry per object, the 77 MB
         * DEFAULT heap in TJ's logs (stack 141911a47). Its size comes from the scene limits at 0x147A89770
         * (names in the exe's field list at 0x144F11850: ModelInstMax +0, GpuRegistryStaticObjMax +0x10,
         * GpuRegistryPerFrameObjMax +0x14, VisualEffectInstMax +0x2c, ImpostorMax +0x30): entries =
         * StaticObj + VisualEffectInst + ModelInst + 2 x PerFrameObj. Slots come from the game's slot allocators
         * (+0x18 capacity, +0x1c in use, as for the model mesh registry): +0x188 other objects, +0x1b0 static
         * objects, +0x1d8 impostors. Logged to see how much of it is used before any cut. */
        { const uint8_t *sc = (const uint8_t *)(uintptr_t)0x147A42F80ull, *lim = (const uint8_t *)(uintptr_t)0x147A89770ull;
          int32_t inst, st, pf, vfx, imp; memcpy(&inst, lim, 4); memcpy(&st, lim + 0x10, 4); memcpy(&pf, lim + 0x14, 4);
          memcpy(&vfx, lim + 0x2c, 4); memcpy(&imp, lim + 0x30, 4);
          uint32_t c[3], u[3]; static uint32_t peak[3]; static const unsigned off[3] = { 0x1b0, 0x188, 0x1d8 };
          for (int k = 0; k < 3; k++) { memcpy(&c[k], sc + off[k] + 0x18, 4); memcpy(&u[k], sc + off[k] + 0x1c, 4); if (u[k] > peak[k]) peak[k] = u[k]; }
          if (c[0] || c[1]) {
              double mb = 128.0 * ((double)st + vfx + inst + 2.0 * pf) / 1048576.0;
              rt64_log("scene object GPU registry (128 bytes per object, %.0f MB): static objects %u of %u in use (most so far %u); other objects %u of %u (most %u); impostors %u of %u (most %u); limits: model instances %d, static objects %d, per-frame objects %d, effects %d, impostors %d",
                       mb, u[0], c[0], peak[0], u[1], c[1], peak[1], u[2], c[2], peak[2], inst, st, pf, vfx, imp);
          } }
        geo_report();
    }
}

/* 0.1.123: called at the start of f_1417804D0 (hand edit in gen64 fn_002F0.c; lift64.py PRE_PATCH 0x1417804D0),
 * which gives a mesh (r8) a slot in the model-mesh GPU registry (0x1460588A0 +0x138, ModelSubsetGpuRegistrySize
 * 0xC000 slots). lowlod empties the LOD meshes it drops (vertex/index start and count 0, never in a used look
 * slot), yet each took a slot, so models with several LODs used several times the slots they draw. A mesh that is
 * not registered yet (+0x2e = 0xffff) and has no indices and no vertices is now left unregistered; every free path
 * (f_141780990.., 0x1417809B2/0x141780A42/0x141780AD2/0x141780B5D) skips 0xffff meshes. Returns 1 to skip. */
static _Atomic unsigned long long g_mesh_reg_skipped;
int rt64_mesh_skip_reg(uint64_t m) {
    if (!m) return 0;
    const uint8_t *p = (const uint8_t *)(uintptr_t)m; uint16_t slot; uint32_t ic, vc;
    memcpy(&slot, p + 0x2e, 2); memcpy(&ic, p + 0x1c, 4); memcpy(&vc, p + 0x20, 4);
    if (slot != 0xffff || ic || vc) return 0;
    g_mesh_reg_skipped++;
    return 1;
}
unsigned long long rt64_mesh_reg_skipped(void) { return g_mesh_reg_skipped; }

/* 0.1.132 (TJ: less RAM): the per-frame upload allocator f_1418DB910 (RenderAlloc-like ring: two frame slots,
 * each a list of 32-byte page records at this+0x17b0 + 64 * slot, page = a CPU-visible UPLOAD buffer) made every
 * page 64 MB (0x4000000 at 0x1418DBAC8, the fit test at 0x1418DB981), and kept them: TJ's 0.1.131 log has two
 * 64 MB upload heaps from it while a 344x192 frame uploads little. Pages are now RT64_UPL_MB (default 16) or the
 * request if larger (a page is never smaller than what is put in it: the fit test uses the page's own size, and
 * the reuse branch at 0x1418DB9AB no longer takes the next page unchecked, see rt64_upl_pick).
 * Hand edits in gen64 fn_0031B.c; lift64.py PRE_PATCH notes. */
/* page sizes by page wrapper. Several render contexts may run this allocator on their own threads, so a slot is
 * claimed atomically (a lost entry would make a 16 MB page look like 64 MB). Once the table is full, new pages
 * get the game's 64 MB again, the size an unknown page is taken to have. */
#define UPL_N 256
static struct { _Atomic uint64_t w; _Atomic uint64_t cap; } g_upl[UPL_N]; static _Atomic int g_nupl;
static uint64_t g_upl_total, g_upl_peak_need;
static uint64_t upl_page(void) {
    static uint64_t v;
    if (!v) { const char *e = getenv("RT64_UPL_MB"); int mb = e ? atoi(e) : 16; if (mb < 4 || mb > 64) mb = 16; v = (uint64_t)mb * MB; }
    return v;
}
static uint64_t upl_known_cap(uint64_t w) {           /* 0 if the page was not made here */
    int n = atomic_load(&g_nupl);
    if (n > UPL_N) n = UPL_N;
    for (int k = 0; k < n; k++) if (atomic_load(&g_upl[k].w) == w) return atomic_load(&g_upl[k].cap);
    return 0;
}
/* 0.1.134: every page is RT64_UPL_MB (16) or the request if larger. TJ's 0.1.133 log (2300 draws a frame, fills just
 * over 16 MB) made a 64 MB second page in each slot: 160 MB of pages for frames that need ~17 MB; 16 MB pages give 64.
 * Before 0.1.134: the size of a new page in the frame slot at base: the slot's first page is RT64_UPL_MB (16), later ones the game's
 * 64 MB, either way at least the request. A slot whose frames fit in 16 MB saves 48 MB; one that needs more costs at
 * most those 16 MB extra. (Host test /tmp/uplt with the lifted f_1418DB910: small frames 32 MB for both slots instead
 * of 128; heavy frames with rare 17-40 MB uploads 160 instead of 128; bursts of 1 MB uploads 288 instead of 384.
 * All-16 MB or doubling pages did worse on the heavy mix: 192.) */
uint64_t rt64_upl_size(uint64_t size, uint64_t align, uint64_t base) {
    uint64_t need = size + (align ? align : 0), pg = atomic_load(&g_nupl) >= UPL_N - 8 ? 0x4000000ull : upl_page();   /* margin for pages being made on other threads */
    need = (need + 0xffff) & ~(uint64_t)0xffff;
    const uint8_t *b = (const uint8_t *)(uintptr_t)base, *rec = base ? *(const uint8_t *const *)(b + 0x17b0) : NULL;
    if (rec) {
        uint32_t n = *(const uint32_t *)(b + 0x17b8); uint64_t sum = 0, w;     /* the last record is the page being made */
        for (uint32_t j = 0; j + 1 < n && j < 4096; j++) { memcpy(&w, rec + 32 * (size_t)j, 8); sum += upl_known_cap(w); }
        (void)sum;                                            /* (was: later pages 64 MB) */
    }
    return need > pg ? need : pg;
}
void rt64_upl_note(uint64_t w, uint64_t width, uint64_t slot) {
    if (!w) return;
    int n = atomic_load(&g_nupl), k = 0;
    if (n > UPL_N) n = UPL_N;
    for (; k < n; k++) if (atomic_load(&g_upl[k].w) == w) break;
    if (k < n) atomic_store(&g_upl[k].cap, width);           /* a wrapper used again for a new page */
    else if (width == 0x4000000ull && n >= UPL_N) return;    /* table full: the game's size, known anyway */
    else {
        k = atomic_fetch_add(&g_nupl, 1);
        if (k >= UPL_N) return;
        atomic_store(&g_upl[k].cap, width);
        atomic_store(&g_upl[k].w, w);
    }
    g_upl_total += width;
    rt64_log("budgets: upload page %d made, %llu MB (frame slot %llu; %llu MB of upload pages made in all; largest frame fill so far %.1f MB)",
             k, (unsigned long long)(width / MB), (unsigned long long)slot, (unsigned long long)(g_upl_total / MB), g_upl_peak_need / 1048576.0);
}
uint64_t rt64_upl_cap(uint64_t w, uint64_t need) {
    if (need > g_upl_peak_need && need < (1ull << 40)) g_upl_peak_need = need;
    int n = atomic_load(&g_nupl);
    if (n > UPL_N) n = UPL_N;
    for (int k = 0; k < n; k++) if (atomic_load(&g_upl[k].w) == w) return atomic_load(&g_upl[k].cap);
    return 0x4000000ull;                                 /* not made here: the game's 64 MB */
}
/* The game takes the pages of a frame slot in list order, so a request bigger than the next page would pass over
 * pages and make the list grow. Instead the first later page it fits is swapped into that place; if none fits, a new
 * page is made at the end of the list and then swapped into that place (rt64_upl_new_done). Page records are
 * 32 bytes {wrapper, GPU address, used, CPU address}; the caller gets a copy, so moving them is safe. */
static __thread int t_upl_swap = -1; static __thread uint32_t t_upl_swap_n;
static void upl_swap32(uint8_t *a, uint8_t *b) { uint8_t t[32]; memcpy(t, a, 32); memcpy(a, b, 32); memcpy(b, t, 32); }
int rt64_upl_pick(uint64_t base, uint32_t r0, uint64_t align, uint64_t size) {
    uint8_t *b = (uint8_t *)(uintptr_t)base, *rec = *(uint8_t **)(b + 0x17b0);
    uint32_t n = *(uint32_t *)(b + 0x17b8);
    if (!rec || r0 >= n) return 1;                       /* not the case this is for: the game's way */
    uint64_t al = align ? align : 1;
    for (uint32_t j = r0; j < n; j++) {
        uint8_t *r = rec + 32 * (size_t)j;
        uint64_t used, w; memcpy(&used, r + 0x10, 8); memcpy(&w, r, 8);
        uint64_t need = ((used + al - 1) & ~(al - 1)) + size;
        if (need <= rt64_upl_cap(w, need)) { if (j != r0) upl_swap32(rec + 32 * (size_t)r0, r); return 1; }
    }
    t_upl_swap = (int)r0; t_upl_swap_n = n;
    return 0;
}
void rt64_upl_new_done(uint64_t base) {
    if (t_upl_swap < 0) return;
    uint32_t r0 = (uint32_t)t_upl_swap, n0 = t_upl_swap_n; t_upl_swap = -1;
    uint8_t *b = (uint8_t *)(uintptr_t)base, *rec = *(uint8_t **)(b + 0x17b0);
    if (!rec || *(uint32_t *)(b + 0x17b8) != n0 + 1 || r0 >= n0) return;   /* no page was added: leave it */
    upl_swap32(rec + 32 * (size_t)r0, rec + 32 * (size_t)n0);
    *(int32_t *)(b + 0x17d8) = (int32_t)r0;
}

/* 0.1.132 (TJ: "make the game size the heaps appropriately according to the reduced textures"): the texture
 * streamer (object 0x14621B1A0) counts each resident texture by the size the game asked D3D12 for (records
 * +0x94 / +0x30, the counters at +0x150 / +0x128) and makes room by f_1419B50B0, which gives up at once when
 * the room left (f_1419B2D90 = TextureAlloc budget 0x147A793C0 - counters - 0x147A793C8) is far below zero:
 * TJ's 0.1.131 log has "Tex Usage 592MB / Tex Budget 96MB" while the textures really took ~100 MB, so new
 * textures and mips were refused all game long. The counters stay as they are (every add has its sub);
 * only the room left is worked out from what the counted textures really take: counted x real / full of every
 * texture made so far (d3d12_bridge.c tex_create), at least 1/16. Not true sizes from GetResourceAllocationInfo
 * (0.1.116 crashed: the game also sizes CPU buffers for the file data by that answer). The game's own "Tex
 * Usage" line then shows this real estimate.
 * OFF by default (RT64_TEX_ROOM=1 turns it on; the line below is logged either way): the game already loads past
 * its budget whatever it must have (Tex Usage rose to 592 MB), and f_1419B50B0 only refuses the optional loads
 * (more mips) while it thinks it is over, without evicting. More room would mean more reads and more texture
 * memory for detail nobody needs here. The texture heaps themselves are 4 KB stand-ins already (proxies). */
uint64_t br12_tex_full_bytes(void) __attribute__((weak));
uint64_t br12_tex_real_bytes(void) __attribute__((weak));
uint64_t rt64_tex_room(uint64_t budget, uint64_t counted) {
    static int on = -1; if (on < 0) { const char *e = getenv("RT64_TEX_ROOM"); on = e && *e == '1'; }
    if (!br12_tex_full_bytes || !br12_tex_real_bytes) return budget - counted;
    uint64_t full = br12_tex_full_bytes(), real = br12_tex_real_bytes();
    if (full < (64ull << 20) || !real) return budget - counted;          /* too little seen yet to know the ratio */
    double r = (double)real / (double)full; if (r > 1.0) r = 1.0; if (r < 1.0 / 16) r = 1.0 / 16;
    uint64_t est = (uint64_t)((double)(int64_t)counted * r);
    if ((int64_t)counted < 0) est = counted;
    static uint64_t t_last; struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec;
    if (now - t_last >= 30) {
        t_last = now;
        rt64_log("textures: streamer counts %llu MB at full size, about %llu MB really (x%.3f of %llu MB made); budget %llu MB%s",
                 (unsigned long long)(counted >> 20), (unsigned long long)(est >> 20), r, (unsigned long long)(full >> 20), (unsigned long long)(budget >> 20),
                 on ? ", checked against the real estimate" : "");
    }
    return on ? budget - est : budget - counted;
}
