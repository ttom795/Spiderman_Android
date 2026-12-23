/* 0.1.111: textures never use their HD mips.
 *
 * A texture asset (magic 0x5C4580B9: 36-byte header + DAT1) carries only its SD mips; the bigger
 * HD mips are a separate piece in the archives (toc span 1) that the game streams in on demand.
 * The texture header section 0x4EDE3593 says how big that piece is:
 *   +0 u32 sd_len, +4 u32 hd_len, +8 u16 hd_width, +10 hd_height, +12 sd_width, +14 sd_height,
 *   +30 u8 sd_mipmaps, +32 u8 hd_mipmaps
 * (a texture made without an HD part has hd_len 0, hd size = sd size, hd_mipmaps 0).
 * The game finds that section in four places only (fn 0x1419A9FC3/0x1419AA063 when a texture is set
 * up, 0x1419AB5B1/0x1419AB7A2 when its description is read); lift64 PRE_PATCH calls rt64_tex_nohd
 * right after each lookup, which rewrites the header in the loaded asset to the "no HD part" form.
 * So the game never reads, decompresses, uploads or budgets the HD mips: textures are created at
 * their SD size from the start. RT64_TEX_NOHD=0 turns it off. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

void rt64_log(const char *fmt, ...);

static int g_on = -1;
static _Atomic uint32_t g_n;
static _Atomic uint64_t g_saved;

void rt64_tex_nohd(uint64_t hdr) {
    if (g_on < 0) { const char *e = getenv("RT64_TEX_NOHD"); g_on = !(e && *e == '0'); }
    if (!g_on || !hdr) return;
    uint8_t *h = (uint8_t *)(uintptr_t)hdr;
    uint32_t sd_len, hd_len; uint16_t sw, sh;
    memcpy(&sd_len, h, 4); memcpy(&hd_len, h + 4, 4); memcpy(&sw, h + 12, 2); memcpy(&sh, h + 14, 2);
    uint16_t fl; memcpy(&fl, h + 0x12, 2);
    if (!hd_len || !sd_len || !sw || !sh || !h[30]) return;    /* no HD part, or nothing to fall back on */
    if (fl & 0x400) return;          /* the set-up (0x1419A98CD) checks these by their HD size (1024x512): left alone */
    uint32_t z = 0; memcpy(h + 4, &z, 4);
    memcpy(h + 8, &sw, 2); memcpy(h + 10, &sh, 2);
    h[32] = 0;
    uint32_t n = atomic_fetch_add(&g_n, 1) + 1;
    uint64_t s = atomic_fetch_add(&g_saved, hd_len) + hd_len;
    if (n == 1 || (n & (n - 1)) == 0)
        rt64_log("textures: %u HD parts skipped so far (%.1f MB never read)", n, (double)s / 1048576.0);
}
