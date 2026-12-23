/* The port's settings, all in one place and all fixed.
 *
 * Each entry is an environment variable, because that is how the parts of the port (runtime,
 * dxvk, vkd3d-proton, Turnip) take their options. To change one, edit it here and rebuild.
 *   Frame cap:   FRAME_CAP in d3d12_bridge.c (60 fps)
 *   Pad layout:  SWAP_FACE_BUTTONS in xinput.c (A/B and X/Y swapped)
 *   FPS counter: StatsView.java (frame rate, CPU, GPU and RAM)
 *   DXGI values: Config::getUserConfig in dxvk's config.cpp */
#include "port_settings.h"
#include <stdlib.h>

static const struct { const char *name, *value, *what; } SETTINGS[] = {
    /* picture */
    { "LB_RENDER_SIZE",    "480x270", "render resolution" },
    { "RT64_TEX_MAX",      "4",       "largest texture side, in pixels" },
    { "RT64_TEX_NOHD",     "1",       "HD textures left out" },
    { "RT64_LOWLOD",       "1",       "model quality (1 low, 2 medium, 0 high)" },
    { "RT64_LOWLOD_CHAR",  "1",       "character model quality (1 low, 2 medium, 0 high)" },
    { "RT64_LODCLAMP",     "5",       "model LOD clamp (0 off .. 5)" },
    { "RT64_LOD_MUL",      "1",       "level-of-detail distance multiplier" },
    { "RT64_DRAWDIST",     "0.001",   "model draw distance multiplier" },
    { "RT64_STREAM_MUL",   "0",       "streaming radius multiplier (0: the game's own)" },
    { "RT64_NOBOXES",      "0",       "box stand-ins left out" },
    { "RT64_TINY",         "0",       "skip meshes under this many indices (0 off)" },
    { "RT64_PERFSPEC",     "2",       "console settings profile" },
    { "RT64_TW_FOG",       "0",       "volumetric fog passes (0 off)" },
    { "RT64_TW_CUBE",      "0",       "cubemap faces (0 off)" },
    { "RT64_TW_CUBECS",    "0",       "cubemap compute pass (0 off)" },
    { "RT64_TW_SKINCS",    "0",       "character skinning compute pass (0 off)" },
    { "RT64_ASYNC_PSO",    "0",       "pipelines built in the background" },
    /* memory */
    { "RT64_PAGEFILE_MB",  "8192",    "page file size, MB (in the app's own storage)" },
    { "RT64_PF_PUNCH",     "1",       "page file space given back when freed" },
    { "RT64_RAM_MB",       "0",       "RAM to plan for, MB (0: this phone's)" },
    { "RT64_GEO_MB",       "256",     "geometry pool, MB" },
    { "RT64_STG_MB",       "32",      "streaming staging buffer, MB" },
    { "RT64_TEX_PACK",     "1",       "small textures packed together" },
    { "RT64_TEX_PACK_KB",  "64",      "largest texture packed, KB" },
    { "RT64_TEX_ALIAS",    "0",       "tiny textures shared" },
    { "RT64_VK_CHUNK_MB",  "2",       "GPU memory block, MB" },
    { "RT64_VK_IMG_MB",    "2",       "own GPU memory for images from, MB" },
    { "RT64_POOL_REPORT",  "0",       "memory pool lines in the log" },
    { "RT64_IO_WORKERS",   "16",      "file reads at once" },
    /* driver and renderer */
    { "TU_DEBUG",          "gmem",    "GPU tile mode (Turnip)" },
    { "VKD3D_CONFIG",      "nodxr",   "vkd3d-proton options" },
    /* input */
    { "RT64_DS4",          "1",       "the controller is a PS4 DualShock 4 to the game" },
};

/* Read by the lifted game code and the renderer (game_budget.c, d3d12_bridge.c). */
extern int rt64_no_shadows, rt64_shadow_q, rt64_fixrt_q;

void port_settings_apply(void) {
    for (unsigned i = 0; i < sizeof SETTINGS / sizeof SETTINGS[0]; i++) setenv(SETTINGS[i].name, SETTINGS[i].value, 1);
    rt64_shadow_q = 0; rt64_no_shadows = 1;   /* no shadow casters; shadow atlas at 1/16 size */
    rt64_fixrt_q = 5;                         /* the game's fixed 1920x1080 target (its UI) at 1280x720 */
}

void port_settings_log(void (*line)(const char *fmt, ...)) {
    line("settings (fixed in this version):");
    for (unsigned i = 0; i < sizeof SETTINGS / sizeof SETTINGS[0]; i++) line("  %s: %s", SETTINGS[i].what, SETTINGS[i].value);
    line("  shadows: off");
    line("  fixed 1080p target: 1280x720");
}
