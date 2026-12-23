/* Lowest-detail models (0.1.108, TJ: "load the lowest detail only into the buffer").
 *
 * Every model asset carries up to 8 detail levels per look; all of them sit in the model's
 * "stream" part (index + vertex data), which the game loads whole into its geometry buffer
 * (the 768 MB ManagedBuffer). This layer rewrites each model as the game reads it from the
 * archive so that only each look's lowest level is left:
 *   - every LOD slot of a look points at the look's last (lowest) LOD's meshes;
 *   - the other meshes get zero counts (mesh numbering is kept, so model instances' subset
 *     remaps stay valid);
 *   - the stream part is rebuilt from the kept meshes only (indices re-delta-coded, vertices
 *     re-XOR-coded in 32768-vertex planar batches, UV1 / colour per-vertex data copied), the
 *     header's stream size and the built-info index / vertex counts are lowered, and the
 *     rest of the asset is zero padded to its original size (the toc is unchanged).
 * The game places index and vertex data by those counts (f_141761C40), so the smaller layout
 * stays consistent. Format: Model asset 0x98906B9F (36-byte header + DAT1), as documented by
 * the ALERT modding tools; checked against the game's own model setup code (f_14175F680,
 * f_1417624D0).
 *
 * No files are written. Archives are DSAR files (32-byte block table entries, LZ4 blocks);
 * an archive that holds models is served as a virtual file: the block table entries of
 * blocks that hold models point past the end of the real file, where this layer produces
 * the rewritten block on demand as a literal-only LZ4 block (its size is known up front,
 * so the table can be written when the archive is opened). Everything else is read from
 * the real file. RT64_LOWLOD=1 = Low (last LOD only), 2 = Medium (lower half of the LODs);
 * port_settings.c. 0.1.109: skinned models (skin batch section, i.e.
 * characters and the hero) are never rewritten; 0.1.108 made the player invisible. (0.1.120: the code had no
 * such test, so skinned models outside characters/ were rewritten; it now checks the skin batch section.) */
#define _GNU_SOURCE
#include "rt64.h"
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>
#include <zlib.h>
#include <time.h>
#include <stdatomic.h>

int rt64_lz4_decompress_safe(const char *source, char *dest, int srcSize, int dstCap);

#define MODEL_MAGIC 0x98906B9Fu
#define T_IDX   0x0859863Du
#define T_VTX   0xA98BE69Bu
#define T_UV1   0x6B855EEDu
#define T_COL   0x5CBA9DE9u
#define T_LOOK  0x06EB7EFCu
#define T_MESH  0x78D9CBDEu
#define T_BUILT 0x283D0383u
#define T_SKINB 0xC61B1FF5u                                   /* skin batches (game: model +0xd0) */
#define T_SKIND 0xDCA379A2u                                   /* packed skin weights (game: model +0xa0) */
#define VBATCH  32768u

static inline uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static inline void wr16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static inline void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static inline void wr64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

/* ------------------------------------------------------------------ model rewrite */
typedef struct { uint32_t tag, off, size; int idx; } Sec;
/* 0.1.123: the two 4-byte-per-vertex streams are coded like the vertex stream, in batches of VBATCH vertices,
 * each value XOR-delta coded as a u32 (reset per batch). T_UV1 (game flag 0x20000, f_141761330) is stored as two
 * u16 planes (low halves, then high halves); T_COL (flag 0x40000, f_141760D10) as four byte planes. Up to 0.1.122
 * they were copied per vertex as if plain, which scrambled both streams of every rewritten model (seen on the
 * skinned characters as stretched meshes, which 0.1.122 rewrote for the first time). */
static void s4_dec(const uint8_t *src, uint32_t n, uint32_t *out, int words) {
    for (uint32_t s0 = 0; s0 < n; s0 += VBATCH) {
        uint32_t c = n - s0 < VBATCH ? n - s0 : VBATCH, acc = 0; const uint8_t *p = src + 4 * (size_t)s0;
        for (uint32_t k = 0; k < c; k++) {
            uint32_t v = words ? (uint32_t)rd16(p + 2 * k) | (uint32_t)rd16(p + 2 * (size_t)c + 2 * k) << 16
                               : (uint32_t)p[k] | (uint32_t)p[c + k] << 8 | (uint32_t)p[2 * (size_t)c + k] << 16 | (uint32_t)p[3 * (size_t)c + k] << 24;
            acc ^= v; out[s0 + k] = acc;
        }
    }
}
static void s4_enc(const uint32_t *in, uint32_t n, uint8_t *dst, int words) {
    for (uint32_t s0 = 0; s0 < n; s0 += VBATCH) {
        uint32_t c = n - s0 < VBATCH ? n - s0 : VBATCH, prev = 0; uint8_t *p = dst + 4 * (size_t)s0;
        for (uint32_t k = 0; k < c; k++) {
            uint32_t x = in[s0 + k] ^ prev; prev = in[s0 + k];
            if (words) { wr16(p + 2 * k, (uint16_t)x); wr16(p + 2 * (size_t)c + 2 * k, (uint16_t)(x >> 16)); }
            else { p[k] = (uint8_t)x; p[c + k] = (uint8_t)(x >> 8); p[2 * (size_t)c + k] = (uint8_t)(x >> 16); p[3 * (size_t)c + k] = (uint8_t)(x >> 24); }
        }
    }
}
static Sec *find_sec(Sec *s, int n, uint32_t tag) { for (int i = 0; i < n; i++) if (s[i].tag == tag) return &s[i]; return NULL; }

/* stats (log) */
static _Atomic uint64_t g_st_models, g_st_skipped, g_st_chars, g_st_before, g_st_after, g_st_dv_before, g_st_dv_after;
static _Atomic uint64_t g_st_same_n, g_st_same_b;   /* 0.1.133: models read with nothing to drop (one LOD, no mesh big enough to simplify) */
static _Atomic uint64_t g_st_skin_nobuf, g_st_skin_buf, g_st_skin_left;   /* 0.1.126: skinned models without / with the weight buffer */
static int g_mq, g_cq;   /* quality for other models / characters: 0 High (untouched), 1 Medium, 2 Low */

/* first LOD slot kept for a look: Low (q 2) = the last one, Medium (q 1) = the middle one */
static _Atomic uint64_t g_st_boxlod;   /* 0.1.129: looks whose lowest LOD was a box, kept one LOD up */
static _Thread_local int t_quiet;
static int slot_is_box(const uint8_t *lp, int k, const uint8_t *mesh, uint32_t nm) {   /* 12 triangles, at most 24 vertices */
    uint32_t f = rd16(lp + 4 * k), c = rd16(lp + 4 * k + 2); uint64_t ni = 0, nv = 0;
    if (!c || (uint64_t)f + c > nm) return 0;
    for (uint32_t m = f; m < f + c; m++) { ni += rd32(mesh + 64 * (size_t)m + 28); nv += rd32(mesh + 64 * (size_t)m + 32); }
    return ni == 36 && nv <= 24;
}
static int target_slot(const uint8_t *lp, int last, int q, const uint8_t *mesh, uint32_t nm) {
    int t;
    if (q >= 2) t = last;
    else {
        t = (last + 1) / 2;
        if (t > last) t = last;
        while (t < last && !rd16(lp + 4 * t + 2)) t++;        /* first used slot from there */
    }
    /* 0.1.129 (TJ: static meshes stay cubes for good): some models' lowest LOD is a box stand-in (36 indices,
     * 12 triangles, at most 24 vertices), so keeping only that LOD drew a cube forever. Step back to the next
     * more detailed used slot until the kept LOD has more than a box. Header data only (Subset table), so the
     * size pass and the rewrite agree. */
    while (t > 0 && slot_is_box(lp, t, mesh, nm)) {
        int u = t - 1; while (u > 0 && !rd16(lp + 4 * u + 2)) u--;
        if (!rd16(lp + 4 * u + 2)) break;
        t = u; if (!t_quiet) g_st_boxlod++;
    }
    return t;
}

/* 0.1.121 (TJ: "lower vertex models"): most models (31,000 of 37,537) have a single LOD, so dropping LODs
 * leaves them as they are. Each kept mesh of 256+ vertices and 384+ indices is now also simplified by vertex
 * clustering: positions are snapped to a grid over the mesh's bounds, each cell keeps its first vertex (with
 * that vertex's normal, UV and colour), triangles are remapped and the ones that collapse are dropped. The
 * grid is made coarser until the mesh fits 1/g_decim of its vertices and indices, so the rewritten size is
 * known from the header alone (the size pass needs no vertex data): vertices <= vc / g_decim, indices <=
 * ic / g_decim rounded down to whole triangles. The size pass gives the game that bound; the rewrite is
 * often smaller and is padded with zeros up to it (the size file then keeps the real size for the next
 * start). RT64_LOWLOD_DECIM = the divisor (default 2, 1 or 0 = off). Host check (police car, skin test off):
 * 1/4 on every mesh of 64+ vertices punched holes in flat panels; 1/2 on dense meshes only (256+) keeps the
 * shape and thins the wheels and trim (1,653 -> 430 vertices there). */
static int g_decim = 2;
static _Thread_local int g_decim_model = 1;                 /* 0 while rewriting a skinned model */
static inline int decim_mesh(uint32_t vc, uint32_t ic) { return g_decim_model && g_decim > 1 && vc >= 256 && ic >= 384; }
static inline uint32_t decim_vb(uint32_t vc, uint32_t ic) { return decim_mesh(vc, ic) ? vc / (uint32_t)g_decim : vc; }
static inline uint32_t decim_ib(uint32_t vc, uint32_t ic) { return decim_mesh(vc, ic) ? ic / (uint32_t)g_decim / 3 * 3 : ic; }
/* L: ic local indices (< vc) of one mesh; P: its vertices (8 u16 each, x y z at 2..4). Writes the kept
 * triangles' new local indices to OI (at most ib), the source vertex of each new vertex to OV (at most vb);
 * returns the new index count, *nv the new vertex count. W: scratch, 3 * vc + 4 u32. */
static uint32_t decimate(const uint16_t *L, uint32_t ic, const uint16_t *P, uint32_t vc, uint32_t vb, uint32_t ib,
                         uint16_t *OI, uint32_t *OV, uint32_t *nv, uint32_t *W) {
    uint32_t mn[3] = { 65535, 65535, 65535 }, mx[3] = { 0, 0, 0 };
    for (uint32_t k = 0; k < vc; k++) for (int a = 0; a < 3; a++) {
        uint32_t x = (uint16_t)(P[8 * (size_t)k + 2 + a] ^ 0x8000);           /* i16 -> ordered u16 */
        if (x < mn[a]) mn[a] = x;
        if (x > mx[a]) mx[a] = x;
    }
    uint32_t range = 1;
    for (int a = 0; a < 3; a++) if (mx[a] - mn[a] + 1 > range) range = mx[a] - mn[a] + 1;
    uint32_t hsz = 1; while (hsz < 2 * vc) hsz <<= 1;
    uint32_t *rep = W, *nid = W + vc, *H = W + 2 * vc;                       /* H: hsz entries, hsz <= 4 * vc */
    for (uint32_t n = 256; ; n /= 2) {
        if (n < 1) n = 1;
        /* cell of each vertex -> the first vertex in that cell */
        uint64_t *key = (uint64_t *)(((uintptr_t)(H + hsz) + 7) & ~(uintptr_t)7);   /* hsz u64 after H (caller sized W) */
        for (uint32_t h = 0; h < hsz; h++) H[h] = UINT32_MAX;
        for (uint32_t k = 0; k < vc; k++) {
            uint64_t c[3];
            for (int a = 0; a < 3; a++) c[a] = (uint64_t)(((uint16_t)(P[8 * (size_t)k + 2 + a] ^ 0x8000)) - mn[a]) * n / range;
            uint64_t kk = c[0] | c[1] << 20 | c[2] << 40;
            uint32_t h = (uint32_t)((kk * 0x9E3779B97F4A7C15ull) >> 32) & (hsz - 1);
            while (H[h] != UINT32_MAX && key[h] != kk) h = (h + 1) & (hsz - 1);
            if (H[h] == UINT32_MAX) { H[h] = k; key[h] = kk; }
            rep[k] = H[h];
        }
        for (uint32_t k = 0; k < vc; k++) nid[k] = UINT32_MAX;
        uint32_t ni = 0, nvv = 0; int fits = 1;
        for (uint32_t t = 0; t + 2 < ic; t += 3) {
            uint32_t a = rep[L[t]], b2 = rep[L[t + 1]], c2 = rep[L[t + 2]];
            if (a == b2 || b2 == c2 || a == c2) continue;
            if (ni + 3 > ib) { fits = 0; break; }
            uint32_t tri[3] = { a, b2, c2 };
            for (int j = 0; j < 3; j++) {
                if (nid[tri[j]] == UINT32_MAX) { if (nvv == vb) { fits = 0; break; } nid[tri[j]] = nvv; OV[nvv++] = tri[j]; }
                OI[ni + j] = (uint16_t)nid[tri[j]];
            }
            if (!fits) break;
            ni += 3;
        }
        if (fits || n == 1) { *nv = fits ? nvv : 0; return fits ? ni : 0; }
    }
}


/* 0.1.126: the game's per-mesh skin flag, as f_1417615C0 works it out while unpacking the weights: a mesh with no
 * skin batches (Subset +42 = 0), or whose batches use at most 4 influences per vertex and add up to 0 at batch +8,
 * gets Subset +0x24 |= 0x100; if any mesh has it, the model gets its 8-byte-per-vertex weight buffer (+0x1f0) and
 * with it the game's other skinning path (f_1417884xx sets up a job for every instance from +0x1f0). Batches: 16 bytes,
 * +0 offset into T_SKIND, +8 u16 summed, +12 u16 vertex count; the data is groups of up to 16 vertices, a byte
 * (influences - 1) then 1 byte per vertex (0) or 2 bytes per influence. Returns 1 / 0, -1 if the data is not there. */
static int skin_flag(const uint8_t *b, const Sec *sk, const Sec *sd, const uint8_t *mp) {
    uint32_t first = rd16(mp + 40), cnt = mp[42];
    if (!cnt) return 1;
    if ((uint64_t)(first + cnt) * 16 > sk->size) return -1;
    uint32_t mx = 1, sum = 0;
    for (uint32_t k = 0; k < cnt; k++) {
        const uint8_t *bp = b + sk->off + 16 * (first + k);
        uint32_t off = rd32(bp), left = rd16(bp + 12), add = rd16(bp + 8);
        while (left) {
            if (off >= sd->size) return -1;
            uint32_t inf = b[sd->off + off++], g = left < 16 ? left : 16;
            left -= g; sum += add; if (inf + 1 > mx) mx = inf + 1;
            off += inf ? g * 2 * (inf + 1) : g;
        }
    }
    return mx <= 4 && !sum;
}

/* Rewrites model d (n bytes) in place. Returns 1 if rewritten, 0 if left alone. */   /* the size pass: no counting in the report */
/* 0.1.116 size-only mode: everything the rewrite decides comes from the model's header part (the
 * sections before the stream), so its new size can be worked out from those bytes alone. t_have = bytes
 * of d that are really there (from the start); the result goes to t_newss. Returns 1 (would be rewritten,
 * new stream size in t_newss), 0 (would be left as it is), -1 (header part not all in t_have). */
static _Thread_local int t_sizeonly; static _Thread_local size_t t_have; static _Thread_local uint32_t t_newss;
int rt64_lowlod_patch_model(uint8_t *d, size_t n, int q) {
    int chr = q & 16, hero = q & 32; q &= 15;                                 /* 0.1.125: callers add 16 for characters\ models */
    if (n < 36 + 16 || rd32(d) != MODEL_MAGIC) return 0;
    uint32_t so = rd32(d + 4), ss = rd32(d + 8);
    uint8_t *b = d + 36; size_t bn = n - 36;
    if (rd32(b) != 0x44415431u) return 0;
    int ns = rd16(b + 12);
    if (ns <= 0 || ns > 64 || 16 + 12 * (size_t)ns > bn || (uint64_t)so + ss > bn) return 0;
    Sec s[64];
    for (int i = 0; i < ns; i++) {
        s[i].tag = rd32(b + 16 + 12 * i); s[i].off = rd32(b + 20 + 12 * i); s[i].size = rd32(b + 24 + 12 * i); s[i].idx = i;
        if ((uint64_t)s[i].off + s[i].size > bn) return 0;
    }
    Sec *si = find_sec(s, ns, T_IDX), *sv = find_sec(s, ns, T_VTX), *sl = find_sec(s, ns, T_LOOK), *sm = find_sec(s, ns, T_MESH), *sb = find_sec(s, ns, T_BUILT);
    Sec *su = find_sec(s, ns, T_UV1), *sc = find_sec(s, ns, T_COL);
    if (!si || !sv || !sl || !sm || !sb || sb->size < 0x6c) return 0;
    /* 0.1.120: models with skin weights are left alone. The game unpacks the weights (f_1417615C0, called from
     * f_141780720) into a buffer of 8 bytes per vertex sized by the Built vertex count, writing at each mesh's
     * vertex start as many entries as that mesh's skin batches (T_SKINB, 16 bytes each, count at +12) list.
     * The rewrite lowers the vertex count but dropped meshes keep their batches and get vertex start 0, so the
     * game wrote past the buffer (e.g. a 105,231-vertex model kept 1,530: 12,240 bytes allocated, 29,744
     * written) and its heap broke: the 0.1.116-0.1.119 menu crash inside its allocator. Real data never has a
     * skinned mesh without batches, so dropping the batches as well is not a state the game is known to take. */
    /* 0.1.122: skinned models are rewritten again, safely: a dropped mesh also loses its skin batches (Subset
     * +42 u8 batch count = 0), so the unpacking writes nothing for it. The game's code takes a mesh without
     * batches (f_1417615C0: it marks it +0x24 |= 0x100 and makes the model's 8-byte-per-vertex buffer at +0x1f0
     * from the Built vertex count, i.e. the new one); dropped meshes are never drawn (every look slot points at
     * the kept LOD). Kept meshes keep their vertices as they are (no simplification), so their batches still
     * match. Before 0.1.120 the dropped meshes kept their batches at vertex start 0 and overflowed the buffer. */
    int skinned = find_sec(s, ns, T_SKINB) != NULL;
    /* 0.1.125: skinned CHARACTER models are left alone again (0.1.124 log, TJ: Spider-Man's animations stopped
     * showing once they were rewritten; 0.1.120-0.1.123 skipped them and he animated). Skinned non-character
     * models (cars and other rigs) stay shrunk: they were what filled the model pool in 0.1.123. */
    /* 0.1.126: shrunk again. Cause of the frozen characters (0.1.122 and 0.1.124): a dropped mesh had its batch count
     * set to 0, and the game flags a mesh without batches like one with at most 4 influences (skin_flag), so every
     * rewritten skinned model got the weight buffer (+0x1f0) and the game's other skinning path, also models that
     * never had it (the hero). A model whose rewrite would not give the
     * same answer as the original (weight buffer or not) is left alone (0.1.127: see below; on TJ's phone none). */
    /* 0.1.123 left skinned models alone (TJ: undo the skinned change); its log then had the 256 MB model pool full
     * (130 MB of requests did not fit = cubes), against 103 MB at most in 0.1.122 with them shrunk. 0.1.124 (TJ's
     * card choice): shrunk again; 0.1.122's crash (empty model) and stretching (UV/colour streams) are fixed. */
    /* 0.1.132 (TJ: "Undo the skinned mesh change or fix it"; Spider-Man stayed T-posed at every quality setting):
     * skinned HERO models (characters\hero\) are left alone again, as when he animated in 0.1.120-0.1.123
     * (0.1.131: he animates with Character Quality High, not Medium or Low). All skinned characters left alone was
     * 0.1.125's mix, which overfilled a 320 MB pool (48 MB refused), so other characters and skinned non-character
     * models stay shrunk (and frozen) until the real cause is found. The Model LOD Clamp was 5 in every run, animating or not, so it
     * is not the cause. Header-only test, so the size pass agrees; size file magic "LLSD" (0.1.131's not reused). */
    if (skinned && hero) { if (!t_quiet && !t_sizeonly) g_st_skin_left++; return 0; }
    g_decim_model = !skinned;
    if (t_sizeonly) {                                          /* every byte read below must be there */
        size_t hb = t_have > 36 ? t_have - 36 : 0;
        if ((size_t)sl->off + sl->size > hb || (size_t)sm->off + sm->size > hb || (size_t)sb->off + sb->size > hb) return -1;
    }
    /* stream part: only the sections this rewrite understands, in file order */
    Sec *st[4]; int nst = 0;
    for (int i = 0; i < ns; i++) if (s[i].off >= so && s[i].size) {
        if (s[i].tag != T_IDX && s[i].tag != T_VTX && s[i].tag != T_UV1 && s[i].tag != T_COL) { if (!t_quiet) g_st_skipped++; return 0; }
        if (nst == 4) return 0;
        st[nst++] = &s[i];
    }
    for (int i = 1; i < nst; i++) for (int j = i; j > 0 && st[j]->off < st[j - 1]->off; j--) { Sec *t = st[j]; st[j] = st[j - 1]; st[j - 1] = t; }
    if (si->off < so || sv->off < so) return 0;
    uint32_t nidx = si->size / 2, nvtx = sv->size / 16, nm = sm->size / 64, nl = sl->size / 32;
    if (rd32(b + sb->off + 0x64) != nidx || rd32(b + sb->off + 0x68) != nvtx) { if (!t_quiet) g_st_skipped++; return 0; }
    if ((su && su->size != 4 * nvtx) || (sc && sc->size != 4 * nvtx)) { if (!t_quiet) g_st_skipped++; return 0; }
    uint8_t *keep = calloc((size_t)nm + nl + 1, 1);
    if (!keep) return 0;
    uint8_t *tsel = keep + nm;                                 /* 0.1.129: each look's kept slot, chosen once (before meshes change) */
    int any = 0;
    for (uint32_t l = 0; l < nl; l++) {
        uint8_t *lp = b + sl->off + 32 * l; int last = -1;
        for (int k = 0; k < 8; k++) if (rd16(lp + 4 * k + 2)) last = k;
        if (last < 0) continue;
        int t = target_slot(lp, last, q, b + sm->off, nm); tsel[l] = (uint8_t)t;
        for (int k = t; k <= last; k++) {
            uint16_t f = rd16(lp + 4 * k), c = rd16(lp + 4 * k + 2);
            if (!c) continue;
            if ((uint32_t)f + c > nm) { free(keep); return 0; }
            for (uint32_t m = f; m < (uint32_t)f + c; m++) keep[m] = 1;
        }
        any = 1;
    }
    if (!any) { free(keep); return 0; }
    /* validate kept meshes, count the new sizes */
    uint64_t kidx = 0, kvtx = 0;
    for (uint32_t m = 0; m < nm; m++) if (keep[m]) {
        const uint8_t *mp = b + sm->off + 64 * m;
        uint32_t vs = rd32(mp + 20), is = rd32(mp + 24), ic = rd32(mp + 28), vc = rd32(mp + 32);
        if ((uint64_t)vs + vc > nvtx || (uint64_t)is + ic > nidx) { free(keep); if (!t_quiet) g_st_skipped++; return 0; }
        kidx += decim_ib(vc, ic); kvtx += decim_vb(vc, ic);
    }
    if (kidx >= nidx && kvtx >= nvtx) {                               /* nothing to drop */
        free(keep);
        if (!t_quiet && !t_sizeonly) { g_st_same_n++; g_st_same_b += (uint64_t)si->size + sv->size + (su ? su->size : 0) + (sc ? sc->size : 0); }
        return 0;
    }
    /* 0.1.123: a model must keep at least one index and one vertex. The game makes the model's index buffer
     * (+0x148) only when the Built index count (+0x64 -> model +0x48) is not 0 (f_141761C40 at 0x14176216E),
     * then reads it without a check for every mesh (f_1417804D0 at 0x14178069B): an empty model was the
     * 0.1.122 load crash (SIGSEGV at address 0x14). Size pass and rewrite both stop here, so they agree. */
    if (!kidx || !kvtx) { free(keep); if (!t_quiet) g_st_skipped++; return 0; }
    /* 0.1.128: the skin check below only counts for the log, and only in the real rewrite. In 0.1.126/0.1.127 it
     * also decided, so the size pass needed the skin weight data, which is not in the blocks that pass reads: 918
     * skinned models (the hero among them) got "size unknown" (37,380 of 38,298 known, 0.1.124 had all), were given
     * to the game at full size and rewritten smaller, and Spider-Man was missing in the menu and a cube in game.
     * The rewrite is again exactly 0.1.124's; on TJ's phone every skinned model had the weight buffer anyway. */
    int orig_any = 0;
    if (skinned && !t_sizeonly && !t_quiet) {
        Sec *sk = find_sec(s, ns, T_SKINB), *sd = find_sec(s, ns, T_SKIND);
        if (sd) for (uint32_t m = 0; m < nm; m++) { int f = skin_flag(b, sk, sd, b + sm->off + 64 * m); if (f > 0) orig_any = 1; }
    }
    if (t_sizeonly) {                                          /* the stream part as written below: same order, 16-byte aligned starts */
        uint64_t w = 0;
        for (int i = 0; i < nst; i++) {
            w += st[i]->tag == T_IDX ? kidx * 2 : st[i]->tag == T_VTX ? kvtx * 16 : kvtx * 4;
            if (i + 1 < nst) w = ((so + w + 15) & ~(uint64_t)15) - so;
        }
        if (w > ss) { free(keep); return 0; }
        t_newss = (uint32_t)w; free(keep);
        return 1;
    }
    /* decode indices and vertices */
    const uint8_t *ip = b + si->off, *vp = b + sv->off;
    uint16_t *I = malloc((size_t)nidx * 2 + 2);
    uint16_t *V = malloc((size_t)nvtx * 16 + 16);                 /* 8 decoded u16 per vertex */
    uint16_t *NI = malloc((size_t)kidx * 2 + 2);
    uint16_t *NV = malloc((size_t)kvtx * 16 + 16);
    uint32_t *NU = su ? malloc(kvtx * 4 + 4) : NULL, *NC = sc ? malloc(kvtx * 4 + 4) : NULL;
    uint32_t *DU = su ? malloc((size_t)nvtx * 4 + 4) : NULL, *DC = sc ? malloc((size_t)nvtx * 4 + 4) : NULL;
    if (!I || !V || !NI || !NV || (su && (!NU || !DU)) || (sc && (!NC || !DC))) { free(I); free(V); free(NI); free(NV); free(NU); free(NC); free(DU); free(DC); free(keep); return 0; }
    if (DU) s4_dec(b + su->off, nvtx, DU, 1);
    if (DC) s4_dec(b + sc->off, nvtx, DC, 0);
    { uint16_t acc = 0; for (uint32_t i = 0; i < nidx; i++) { acc = (uint16_t)(acc + rd16(ip + 2 * i)); I[i] = acc; } }
    for (uint32_t s0 = 0; s0 < nvtx; s0 += VBATCH) {
        uint32_t c = nvtx - s0 < VBATCH ? nvtx - s0 : VBATCH; const uint8_t *base = vp + 16 * (size_t)s0; uint16_t acc[8] = { 0 };
        /* batch layout: a u32 normal/tangent frame per vertex (4c bytes, XOR-delta as u32), then 6 u16 planes
         * (x, y, z, tangent word, u, v), each XOR-delta coded (0.1.111: was read as 8 u16 planes, which scrambled
         * the frames of kept vertices; found by the engine thread against ALERT's writer) */
        uint32_t acc32 = 0;
        for (uint32_t k = 0; k < c; k++) {
            acc32 ^= rd32(base + 4 * k); V[8 * (size_t)(s0 + k)] = (uint16_t)acc32; V[8 * (size_t)(s0 + k) + 1] = (uint16_t)(acc32 >> 16);
            for (int p = 2; p < 8; p++) { acc[p] ^= rd16(base + (size_t)p * 2 * c + 2 * k); V[8 * (size_t)(s0 + k) + p] = acc[p]; }
        }
    }
    uint32_t oi = 0, ov = 0;
    for (uint32_t m = 0; m < nm; m++) {
        uint8_t *mp = b + sm->off + 64 * m;
        if (!keep[m]) { wr32(mp + 20, 0); wr32(mp + 24, 0); wr32(mp + 28, 0); wr32(mp + 32, 0); if (skinned) mp[42] = 0; continue; }
        uint32_t vs = rd32(mp + 20), is = rd32(mp + 24), ic = rd32(mp + 28), vc = rd32(mp + 32);
        uint16_t fl = rd16(mp + 36);
        if (decim_mesh(vc, ic)) {                                            /* 0.1.121: simplified, see decimate() */
            uint32_t vb = decim_vb(vc, ic), ib = decim_ib(vc, ic), hsz = 1; while (hsz < 2 * vc) hsz <<= 1;
            uint16_t *L = malloc((size_t)ic * 2 + 2), *OI = malloc((size_t)ib * 2 + 2);
            uint32_t *OV = malloc((size_t)vb * 4 + 4), *W = malloc((size_t)(2 * vc + hsz) * 4 + (size_t)hsz * 8 + 16);
            if (!L || !OI || !OV || !W) { free(L); free(OI); free(OV); free(W); free(I); free(V); free(NI); free(NV); free(NU); free(NC); free(DU); free(DC); free(keep); return 0; }
            int bad = 0;
            for (uint32_t i = 0; i < ic; i++) {
                uint16_t v = I[is + i], l = (fl & 0x10) ? v : (uint16_t)(v - vs);
                if (l >= vc) { bad = 1; break; }
                L[i] = l;
            }
            if (bad) { free(L); free(OI); free(OV); free(W); free(I); free(V); free(NI); free(NV); free(NU); free(NC); free(DU); free(DC); free(keep); if (!t_quiet) g_st_skipped++; return 0; }
            uint32_t nv2 = 0, ni2 = decimate(L, ic, V + 8 * (size_t)vs, vc, vb, ib, OI, OV, &nv2, W);
            if (!ni2 || !nv2) {                    /* 0.1.123: a mesh of small separate pieces (e.g. foliage cards) can
                                                    * collapse completely; keep its first triangle so the model is never
                                                    * left without indices (see the check after the size count) */
                for (int k = 0; k < 3; k++) { OV[k] = L[k]; OI[k] = (uint16_t)k; }
                nv2 = 3; ni2 = 3;
            }
            for (uint32_t i = 0; i < ni2; i++) NI[oi + i] = (fl & 0x10) ? OI[i] : (uint16_t)(ov + OI[i]);
            for (uint32_t k = 0; k < nv2; k++) {
                memcpy(NV + 8 * (size_t)(ov + k), V + 8 * ((size_t)vs + OV[k]), 16);
                if (NU) NU[ov + k] = DU[vs + OV[k]];
                if (NC) NC[ov + k] = DC[vs + OV[k]];
            }
            free(L); free(OI); free(OV); free(W);
            if (!t_quiet) { g_st_dv_before += vc; g_st_dv_after += nv2; }
            wr32(mp + 20, ov); wr32(mp + 24, oi); wr32(mp + 28, ni2); wr32(mp + 32, nv2);
            oi += ni2; ov += nv2;
            continue;
        }
        for (uint32_t i = 0; i < ic; i++) {
            uint16_t v = I[is + i];
            if (fl & 0x10) NI[oi + i] = v;                                   /* mesh-local indices */
            else NI[oi + i] = (uint16_t)(ov + (uint16_t)(v - vs));           /* indices include the first vertex (mod 65536) */
        }
        memcpy(NV + 8 * (size_t)ov, V + 8 * (size_t)vs, (size_t)vc * 16);
        if (NU) memcpy(NU + ov, DU + vs, (size_t)vc * 4);
        if (NC) memcpy(NC + ov, DC + vs, (size_t)vc * 4);
        wr32(mp + 20, ov); wr32(mp + 24, oi); wr32(mp + 28, ic); wr32(mp + 32, vc);
        oi += ic; ov += vc;
    }
    /* 0.1.127: 0.1.126 made dropped skinned meshes copy a kept mesh; on TJ's phone every skinned model already had
     * the weight buffer (log: 0 without, 324 with), so that changed nothing it was meant to, and Spider-Man stopped
     * rendering (cube) with it. Back to 0.1.124's batch count 0, which he rendered with. skin_flag still leaves alone
     * any model whose answer (weight buffer or not) a count of 0 would change. */
    if (skinned && !t_quiet) { if (orig_any) g_st_skin_buf++; else g_st_skin_nobuf++; }
    /* every used LOD slot of a look -> the look's lowest LOD */
    for (uint32_t l = 0; l < nl; l++) {
        uint8_t *lp = b + sl->off + 32 * l; int last = -1;
        for (int k = 0; k < 8; k++) if (rd16(lp + 4 * k + 2)) last = k;
        if (last < 0) continue;
        int t = tsel[l];
        uint32_t low = rd32(lp + 4 * t);
        for (int k = 0; k < t; k++) if (rd16(lp + 4 * k + 2)) wr32(lp + 4 * k, low);
        /* 0.1.132: and the box levels after the kept one (target_slot stepped back from them) point at it too, so no
         * draw level, the LOD clamp's included, can pick the box (TJ: objects that stay cubes for good). Their
         * meshes stay in the data (header-only decision, sizes unchanged). */
        for (int k = t + 1; k <= last; k++) if (rd16(lp + 4 * k + 2) && slot_is_box(lp, k, b + sm->off, nm)) wr32(lp + 4 * k, low);
        /* 0.1.130 also pointed section 0x811902D7's first fields at field t here, as if they were one bone list per LOD.
         * Wrong (0.1.131): the game (f_141761C40 relocation, 0x141766A50 builder, 0x1417737A5 reader) reads one
         * 80-byte record per look with 7 different arrays (+0 with its u16 count at +0x38, ...), none per LOD; with the
         * Low slot (t = 5) it pointed the 62-bone array at the next array's data. Removed. */
    }
    /* write the new stream part: same section order, 16-byte aligned starts */
    uint8_t *end_old = b + so + ss, *w = b + so;
    for (int i = 0; i < nst; i++) {
        uint32_t len = 0; uint8_t *at = w;
        if (st[i]->tag == T_IDX) {
            uint16_t prev = 0; for (uint32_t k = 0; k < oi; k++) { wr16(w + 2 * k, (uint16_t)(NI[k] - prev)); prev = NI[k]; } len = oi * 2;
        } else if (st[i]->tag == T_VTX) {
            for (uint32_t s0 = 0; s0 < ov; s0 += VBATCH) {
                uint32_t c = ov - s0 < VBATCH ? ov - s0 : VBATCH; uint8_t *base = w + 16 * (size_t)s0; uint16_t prev[8] = { 0 };
                uint32_t prev32 = 0;
                for (uint32_t k = 0; k < c; k++) {
                    uint32_t x32 = NV[8 * (size_t)(s0 + k)] | (uint32_t)NV[8 * (size_t)(s0 + k) + 1] << 16;
                    wr32(base + 4 * k, x32 ^ prev32); prev32 = x32;
                    for (int p = 2; p < 8; p++) { uint16_t x = NV[8 * (size_t)(s0 + k) + p]; wr16(base + (size_t)p * 2 * c + 2 * k, (uint16_t)(x ^ prev[p])); prev[p] = x; }
                }
            }
            len = ov * 16;
        } else if (st[i]->tag == T_UV1) { s4_enc(NU, ov, w, 1); len = ov * 4; }
        else { s4_enc(NC, ov, w, 0); len = ov * 4; }
        wr32(b + 16 + 12 * st[i]->idx + 4, (uint32_t)(at - b)); wr32(b + 16 + 12 * st[i]->idx + 8, len);
        w = at + len;
        if (i + 1 < nst) { uint8_t *a = b + ((size_t)(w - b + 15) & ~(size_t)15); memset(w, 0, (size_t)(a - w)); w = a; }
    }
    uint32_t newss = (uint32_t)(w - (b + so));
    memset(w, 0, (size_t)(end_old - w));
    wr32(b + sb->off + 0x64, oi); wr32(b + sb->off + 0x68, ov);
    wr32(b + 8, so + newss);                                   /* DAT1 size */
    wr32(d + 8, newss);                                        /* stream part size */
    if (!t_quiet) { g_st_models++; g_st_before += ss; g_st_after += newss; }
    free(I); free(V); free(NI); free(NV); free(NU); free(NC); free(DU); free(DC); free(keep);
    return 1;
}
/* the model's size after the rewrite, from its first `have` bytes: >0 new size, 0 unchanged, -1 need more bytes */
static int64_t lowlod_new_size(const uint8_t *d, size_t have, size_t n, int q) {
    if (have < 36 + 16 || have > n) return -1;
    t_quiet = 1; t_sizeonly = 1; t_have = have; t_newss = 0;
    int r = rt64_lowlod_patch_model((uint8_t *)d, n, q);
    t_quiet = 0; t_sizeonly = 0;
    if (r < 0) return -1;
    return r ? (int64_t)36 + rd32(d + 4) + t_newss : 0;
}

/* ------------------------------------------------------------------ toc / dag: which assets are models */
typedef struct { uint64_t off; uint32_t size; uint8_t q, chr; uint32_t ti, nsize, tsize; } Mdl;   /* ti: toc entry; nsize: rewritten size, 0 unknown; tsize: size in the toc the game got (0 = size) */
typedef struct { uint64_t id; uint8_t chr; } MId;
typedef struct { char name[16]; Mdl *m; int n, cap;
                 uint64_t *rm_lo, *rm_cum; uint32_t *rm_len; int nrm; } ArchModels;   /* byte ranges cut out of the archive (shrunk models' tails) */
/* bytes cut out of [0, x) */
static uint64_t removed_before(const ArchModels *A, uint64_t x) {
    int lo = 0, hi = A->nrm;                                  /* first range starting at or after x */
    while (lo < hi) { int mid = (lo + hi) / 2; if (A->rm_lo[mid] < x) lo = mid + 1; else hi = mid; }
    if (!lo) return 0;
    uint64_t l = A->rm_lo[lo - 1], n = A->rm_len[lo - 1], r = A->rm_cum[lo - 1] - n;   /* rm_cum counts its own range too */
    return r + (x - l < n ? x - l : n);
}
static ArchModels *g_arch; static int g_narch;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static int g_on = -1;

static uint8_t *read_all(const char *p, size_t *n) {
    int fd = open(p, O_RDONLY | O_CLOEXEC); if (fd < 0) return NULL;
    struct stat st; if (fstat(fd, &st)) { close(fd); return NULL; }
    uint8_t *b = malloc((size_t)st.st_size + 1); size_t got = 0;
    while (b && got < (size_t)st.st_size) { ssize_t r = pread(fd, b + got, (size_t)st.st_size - got, (off_t)got); if (r <= 0) break; got += (size_t)r; }
    close(fd);
    if (!b || got != (size_t)st.st_size) { free(b); return NULL; }
    *n = got; return b;
}
static uint8_t *inflate_file(const char *p, size_t hdr, size_t *outn) {
    size_t n; uint8_t *raw = read_all(p, &n);
    if (!raw || n < hdr + 2) { free(raw); return NULL; }
    uLongf want = rd32(raw + 4);
    uint8_t *out = malloc(want + 1);
    if (!out) { free(raw); return NULL; }
    z_stream z; memset(&z, 0, sizeof z);
    z.next_in = raw + hdr; z.avail_in = (uInt)(n - hdr); z.next_out = out; z.avail_out = (uInt)want;
    int ok = inflateInit(&z) == Z_OK;
    int r = ok ? inflate(&z, Z_FINISH) : Z_DATA_ERROR;
    if (ok) inflateEnd(&z);
    free(raw);
    if ((r != Z_STREAM_END && r != Z_OK && r != Z_BUF_ERROR) || z.total_out != want) { free(out); return NULL; }
    *outn = want; return out;
}
static const uint8_t *dat1_sec(const uint8_t *b, size_t n, uint32_t tag, uint32_t *size) {
    if (n < 16 || rd32(b) != 0x44415431u) return NULL;
    int ns = rd16(b + 12);
    for (int i = 0; i < ns && 16 + 12 * (size_t)(i + 1) <= n; i++) if (rd32(b + 16 + 12 * i) == tag) {
        uint32_t o = rd32(b + 20 + 12 * i), s = rd32(b + 24 + 12 * i);
        if ((uint64_t)o + s > n) return NULL;
        *size = s; return b + o;
    }
    return NULL;
}
/* asset id = CRC-64 of the normalised path (ALERT's dat1lib.crc64.hash) */
static uint64_t g_crc[256];
static void crc_init(void) {
    /* reflected CRC-64 with polynomial 0xC96C5795D7870F42 (the table ALERT ships) */
    for (int i = 0; i < 256; i++) { uint64_t c = (uint64_t)i; for (int k = 0; k < 8; k++) c = (c & 1) ? (c >> 1) ^ 0xC96C5795D7870F42ull : c >> 1; g_crc[i] = c; }
}
static uint64_t path_id(const char *s) {
    uint64_t c = 0xC96C5795D7870F42ull; int slash = 0;
    for (; *s; s++) {
        unsigned ch = (unsigned char)*s;
        if (ch == '\\') ch = '/';
        if (ch >= 'A' && ch <= 'Z') ch += 32;
        if (ch == '/') { if (slash) continue; slash = 1; } else slash = 0;
        c = (c >> 8) ^ g_crc[(c ^ ch) & 0xff];
    }
    return (c >> 2) | 0x8000000000000000ull;
}
static int cmp_u64(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }
static int cmp_mdl(const void *a, const void *b) { const Mdl *x = a, *y = b; return x->off < y->off ? -1 : x->off > y->off; }

static char g_dir[1024];                    /* the asset_archive folder (from the first archive opened) */
static uint32_t g_toc_usize, g_toc_crc;
static void sizes_load(void);
static void load_index(void) {
    const char *e = getenv("RT64_LOWLOD");
    const char *ec = getenv("RT64_LOWLOD_CHAR");
    /* "1" Low, "2" Medium, anything else High */
    g_mq = e && *e == '1' ? 2 : e && *e == '2' ? 1 : 0;
    g_cq = ec && *ec == '1' ? 2 : ec && *ec == '2' ? 1 : 0;
    g_on = g_mq || g_cq;
    { const char *ed = getenv("RT64_LOWLOD_DECIM"); if (ed && *ed) g_decim = atoi(ed); if (g_decim < 1) g_decim = 1; }
    if (!g_on) return;
    char p[1100];
    crc_init();
    size_t tn = 0, dn = 0;
    snprintf(p, sizeof p, "%s/toc", g_dir); uint8_t *toc = inflate_file(p, 8, &tn);
    snprintf(p, sizeof p, "%s/dag", g_dir); uint8_t *dag = inflate_file(p, 12, &dn);
    if (!toc || !dag) { rt64_log("lowlod: off (could not read toc/dag: %s)", !toc ? "toc" : "dag"); g_on = 0; free(toc); free(dag); return; }
    uint32_t tys = 0, nms = 0, ids = 0, offs = 0, szs = 0, ars = 0;
    const uint8_t *ty = dat1_sec(dag, dn, 0x7A0266BCu, &tys), *nm = dat1_sec(dag, dn, 0xD101A6CCu, &nms);
    const uint8_t *id = dat1_sec(toc, tn, 0x506D7B8Au, &ids), *of = dat1_sec(toc, tn, 0xDCD720B5u, &offs), *sz = dat1_sec(toc, tn, 0x65BCF461u, &szs), *ar = dat1_sec(toc, tn, 0x398ABFF0u, &ars);
    if (!ty || !nm || !id || !of || !sz || !ar || nms / 4 < tys || offs / 8 < ids / 8 || szs / 12 < ids / 8) { rt64_log("lowlod: off (toc/dag layout not recognised)"); g_on = 0; free(toc); free(dag); return; }
    /* model ids from the dag */
    size_t nmod = 0, nchr = 0; MId *mid = malloc(sizeof(MId) * (tys + 1));
    for (uint32_t i = 0; i < tys && mid; i++) if (ty[i] == 6) {
        uint32_t o = rd32(nm + 4 * i); if (o >= dn) continue;
        const char *s = (const char *)dag + o; if (!memchr(s, 0, dn - o)) continue;
        /* characters (the hero, NPCs, enemies) have their own setting */
        int chr = !strncasecmp(s, "characters", 10) && (s[10] == '\\' || s[10] == '/');
        int q = chr ? g_cq : g_mq;
        nchr += chr;
        if (chr && !strncasecmp(s + 11, "hero", 4) && (s[15] == '\\' || s[15] == '/')) chr = 2;   /* 0.1.132: characters\hero\ */
        if (!q) continue;
        mid[nmod].id = path_id(s); mid[nmod].chr = (uint8_t)chr; nmod++;
    }
    free(dag);
    if (!mid) { g_on = 0; free(toc); return; }
    qsort(mid, nmod, sizeof *mid, cmp_u64);       /* MId starts with the id */
    g_narch = (int)(ars / 72);
    g_arch = calloc((size_t)g_narch + 1, sizeof *g_arch);
    for (int a = 0; a < g_narch; a++) snprintf(g_arch[a].name, sizeof g_arch[a].name, "%.15s", (const char *)ar + 72 * a + 8);
    size_t na = ids / 8, found = 0;
    for (size_t i = 0; i < na; i++) {
        uint64_t aid = rd64(id + 8 * i);
        const MId *hit = bsearch(&aid, mid, nmod, sizeof *mid, cmp_u64);
        if (!hit) continue;
        uint32_t ai = rd32(of + 8 * i), off = rd32(of + 8 * i + 4), size = rd32(sz + 12 * i + 4);
        if ((int)ai >= g_narch || size < 64) continue;
        ArchModels *A = &g_arch[ai];
        if (A->n == A->cap) { A->cap = A->cap ? 2 * A->cap : 256; A->m = realloc(A->m, sizeof(Mdl) * (size_t)A->cap); }
        A->m[A->n].off = off; A->m[A->n].size = size; A->m[A->n].chr = hit->chr; A->m[A->n].q = (uint8_t)(hit->chr ? g_cq : g_mq);
        A->m[A->n].ti = (uint32_t)i; A->m[A->n].nsize = 0; A->m[A->n].tsize = 0; A->n++; found++;
    }
    for (int a = 0; a < g_narch; a++) if (g_arch[a].n) qsort(g_arch[a].m, (size_t)g_arch[a].n, sizeof(Mdl), cmp_mdl);
    free(mid);
    g_toc_usize = (uint32_t)tn; g_toc_crc = (uint32_t)crc32(0L, toc, (uInt)tn);
    free(toc);
    sizes_load();
    static const char *const QN[] = { "high", "medium", "low" };
    rt64_log("lowlod: on: models %s, characters %s (%zu character models); %zu models to rewrite, %zu found in %d archives; meshes simplified to 1/%d", QN[g_mq], QN[g_cq], nchr, nmod, found, g_narch, g_decim);
}

/* ------------------------------------------------------------------ virtual archives */
typedef struct { uint64_t roff, coff; uint32_t rsize, csize; uint8_t type; } Blk;
typedef struct { int mi; uint8_t *data; size_t n; int ref; } MCache;    /* ref: readers using data outside v->lk */
typedef struct { int bi; uint8_t *data; uint32_t n; int ref; } BCache;
#define VBUILD_N 16
typedef struct VArch {
    int fd, ai;
    uint64_t osize, vbase, vsize;
    uint32_t hdr_end; uint8_t *hdr;
    Blk *b; int nb;
    int *vb; uint64_t *vcoff; uint32_t *vrs; int nvb;   /* rewritten blocks (original index), in virtual order; their size after the cut */
    uint8_t *msel;                            /* models rewritten in this archive */
    pthread_mutex_t lk; pthread_cond_t cv;    /* lk: the caches and the build lists below; cv: a build finished */
    MCache mc[4]; int mc_next;
    BCache bc[4]; int bc_next;
    int bld_m[VBUILD_N], bld_b[VBUILD_N];     /* 0.1.133: models / blocks being built outside the lock (-1 free) */
    uint8_t *tmp; uint32_t tmpn;
} VArch;

static inline uint32_t lit_size(uint32_t n) { return 1 + (n >= 15 ? (n - 15) / 255 + 1 : 0) + n; }
static uint32_t lit_encode(const uint8_t *src, uint32_t n, uint8_t *o) {
    uint8_t *s = o;
    if (n < 15) *o++ = (uint8_t)(n << 4);
    else { *o++ = 0xF0; uint32_t r = n - 15; while (r >= 255) { *o++ = 255; r -= 255; } *o++ = (uint8_t)r; }
    memcpy(o, src, n); o += n;
    return (uint32_t)(o - s);
}
static int blk_find(VArch *v, uint64_t roff) {          /* block holding uncompressed offset roff */
    int lo = 0, hi = v->nb - 1;
    while (lo <= hi) { int mid = (lo + hi) / 2; if (v->b[mid].roff + v->b[mid].rsize <= roff) lo = mid + 1; else if (v->b[mid].roff > roff) hi = mid - 1; else return mid; }
    return -1;
}
/* 0.1.133: the compressed bytes go to a per-thread scratch buffer (was v->tmp, shared), so blocks of one archive
 * can be decoded by several readers at once */
static _Thread_local uint8_t *t_ctmp; static _Thread_local uint32_t t_ctmpn;
static int blk_decode(VArch *v, int bi, uint8_t *out) {
    Blk *k = &v->b[bi];
    if (t_ctmpn < k->csize) { free(t_ctmp); t_ctmp = malloc(k->csize); t_ctmpn = t_ctmp ? k->csize : 0; if (!t_ctmp) return -1; }
    uint8_t *tmp = t_ctmp;
    size_t got = 0;
    { void rt64_io_ra(int); rt64_io_ra(v->fd); }   /* 0.1.139 (k32_file.c) */
    while (got < k->csize) { ssize_t r = pread(v->fd, tmp + got, k->csize - got, (off_t)(k->coff + got)); if (r <= 0) { if (r < 0 && errno == EINTR) continue; return -1; } got += (size_t)r; }
    { void rt64_io_nocache(int, int64_t, size_t); rt64_io_nocache(v->fd, (int64_t)k->coff, got); }   /* 0.1.114 (k32_file.c) */
    if (k->type == 0) { if (k->csize != k->rsize) return -1; memcpy(out, tmp, k->rsize); return 0; }
    int r = rt64_lz4_decompress_safe((const char *)tmp, (char *)out, (int)k->csize, (int)k->rsize);
    return r == (int)k->rsize ? 0 : -1;
}
/* blocks to rewrite: those holding models whose blocks are all LZ4 (or stored); fills v->msel and mark */
static void select_models(VArch *v, ArchModels *A, uint8_t *mark, int *nmark, int *nmodels) {
    uint64_t vend = v->vbase;
    for (int mi = 0; mi < A->n; mi++) {
        int b0 = blk_find(v, A->m[mi].off), b1 = blk_find(v, A->m[mi].off + A->m[mi].size - 1), ok = b0 >= 0 && b1 >= b0;
        for (int bi = b0; ok && bi <= b1; bi++) ok = v->b[bi].type == 3 || v->b[bi].type == 0;
        if (!ok) continue;
        uint64_t add = 0;
        for (int bi = b0; bi <= b1; bi++) if (!mark[bi]) add += lit_size(v->b[bi].rsize);
        if (vend + add >= 0xFFFFFFF0ull) break;           /* keep the virtual file under 4 GB */
        for (int bi = b0; bi <= b1; bi++) if (!mark[bi]) { mark[bi] = 1; (*nmark)++; }
        vend += add; (*nmodels)++; v->msel[mi] = 1;
    }
}

/* ------------------------------------------------------------------ 0.1.115: rewritten sizes in the toc
 * The rewrite above pads each model with zeros to its original size, so the toc still lists it at full
 * size. The game's geometry pool fills by that size (TJ: models and the player only appear with a bigger
 * pool; 0.1.114 log: 726 MB of model geometry rewritten to 138 MB, yet a 512 MB pool still ran out).
 * So the game is also given a toc in which every rewritten model has its rewritten size; it then reads,
 * and keeps, only the rewritten bytes (the virtual archive serves exactly those first).
 * A model's rewritten size is only known once it has been rewritten, so the sizes are kept in a small
 * file in the app's own storage (RT64_LOWLOD_CACHE; 8 bytes per model, ~300 KB) that applies from the
 * next start: filled as the game reads models, and by a background pass at idle priority that rewrites
 * every model once (about 4 GB of reads, throttled). The file is tied to this toc (CRC-32) and the
 * quality settings; anything else is ignored. RT64_LOWLOD_TOC=0 turns the smaller toc off. */
_Atomic int rt64_lowlod_pass_done;
static _Atomic int g_pass_running; static _Atomic unsigned g_pass_seen;
static _Atomic int g_sz_dirty; static _Atomic unsigned g_sz_known, g_sz_applied;
static void size_note(Mdl *m, const uint8_t *d) {
    uint32_t n = 36 + rd32(d + 36 + 8);                       /* header + DAT1 (its stream part included) */
    if (n < 64 || n >= m->size || n == m->nsize) return;
    if (!m->nsize) g_sz_known++;
    m->nsize = n; g_sz_dirty = 1;                             /* (the pass's size for it is the same: same code) */
}
static void sizes_path(char *p, size_t n) {
    const char *c = getenv("RT64_LOWLOD_CACHE");
    if (!c || !*c) { p[0] = 0; return; }
    snprintf(p, n, "%s.q%d%d.d%d", c, g_mq, g_cq, g_decim);
}
typedef struct { char magic[4]; uint32_t usize, crc, n; } SzHdr;
static int cmp_mdlp_ti(const void *a, const void *b) { uint32_t x = (*(Mdl *const *)a)->ti, y = (*(Mdl *const *)b)->ti; return x < y ? -1 : x > y; }
static Mdl **g_by_ti; static size_t g_nby;
static void sizes_load(void) {
    size_t total = 0;
    for (int a = 0; a < g_narch; a++) total += (size_t)g_arch[a].n;
    g_by_ti = malloc(sizeof(Mdl *) * (total + 1));
    if (!g_by_ti) return;
    for (int a = 0; a < g_narch; a++) for (int i = 0; i < g_arch[a].n; i++) g_by_ti[g_nby++] = &g_arch[a].m[i];
    qsort(g_by_ti, g_nby, sizeof *g_by_ti, cmp_mdlp_ti);
    char p[1200]; sizes_path(p, sizeof p);
    if (!p[0]) return;
    size_t n = 0; uint8_t *b = read_all(p, &n);
    SzHdr h;
    if (!b || n < sizeof h) { free(b); rt64_log("lowlod: no model size file yet (%s): the toc lists full sizes this run", p); return; }
    memcpy(&h, b, sizeof h);
    if (memcmp(h.magic, "LLSD", 4) || h.usize != g_toc_usize || h.crc != g_toc_crc || sizeof h + 8 * (size_t)h.n > n) {
        free(b); rt64_log("lowlod: model size file is for another toc; starting it again"); return;
    }
    unsigned got = 0;
    for (uint32_t i = 0; i < h.n; i++) {
        uint32_t ti = rd32(b + sizeof h + 8 * i), ns = rd32(b + sizeof h + 8 * i + 4);
        size_t lo = 0, hi = g_nby;
        while (lo < hi) { size_t mid = (lo + hi) / 2; if (g_by_ti[mid]->ti < ti) lo = mid + 1; else hi = mid; }
        if (lo < g_nby && g_by_ti[lo]->ti == ti && ns >= 64 && ns <= g_by_ti[lo]->size) { g_by_ti[lo]->nsize = ns; got++; }
    }
    free(b);
    g_sz_known = got;
    rt64_log("lowlod: model size file: %u of %zu rewritten sizes known", got, g_nby);
}
static pthread_mutex_t g_sz_save_lk = PTHREAD_MUTEX_INITIALIZER;
static void sizes_save(void) {
    if (!g_sz_dirty || !g_by_ti) return;
    char p[1200]; sizes_path(p, sizeof p);
    if (!p[0]) return;
    pthread_mutex_lock(&g_sz_save_lk);
    g_sz_dirty = 0;
    uint8_t *b = malloc(sizeof(SzHdr) + 8 * g_nby);
    if (!b) { pthread_mutex_unlock(&g_sz_save_lk); return; }
    uint32_t k = 0;
    for (size_t i = 0; i < g_nby; i++) if (g_by_ti[i]->nsize) { wr32(b + sizeof(SzHdr) + 8 * k, g_by_ti[i]->ti); wr32(b + sizeof(SzHdr) + 8 * k + 4, g_by_ti[i]->nsize); k++; }
    SzHdr h; memcpy(h.magic, "LLSD", 4); h.usize = g_toc_usize; h.crc = g_toc_crc; h.n = k; memcpy(b, &h, sizeof h);
    char tp[1300]; snprintf(tp, sizeof tp, "%s.tmp", p);
    int fd = open(tp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    size_t len = sizeof h + 8 * (size_t)k, done = 0;
    while (fd >= 0 && done < len) { ssize_t r = write(fd, b + done, len - done); if (r <= 0) break; done += (size_t)r; }
    if (fd >= 0) { fsync(fd); close(fd); }
    if (done == len) rename(tp, p); else unlink(tp);
    free(b);
    pthread_mutex_unlock(&g_sz_save_lk);
}

/* the toc the game reads: the real one with the known rewritten sizes (NULL: none known, read it as it is) */
static uint8_t *toc_build(const char *host, size_t *outn) {
    const char *e = getenv("RT64_LOWLOD_TOC");
    if (e && *e == '0') return NULL;
    size_t n = 0; uint8_t *raw = read_all(host, &n);
    if (!raw || n < 10) { free(raw); return NULL; }
    size_t tn = 0; uint8_t *toc = inflate_file(host, 8, &tn);
    if (!toc || tn != g_toc_usize || (uint32_t)crc32(0L, toc, (uInt)tn) != g_toc_crc) { free(raw); free(toc); return NULL; }
    uint32_t szs = 0; uint8_t *sz = (uint8_t *)dat1_sec(toc, tn, 0x65BCF461u, &szs);
    unsigned applied = 0;
    for (size_t i = 0; sz && i < g_nby; i++) {
        Mdl *m = g_by_ti[i];
        if (!m->nsize || m->nsize >= m->size || 12 * (size_t)m->ti + 12 > szs || rd32(sz + 12 * (size_t)m->ti + 4) != m->size) continue;
        wr32(sz + 12 * (size_t)m->ti + 4, m->nsize); applied++;
    }
    if (!applied) { free(raw); free(toc); return NULL; }
    /* 0.1.119: archives stay packed. The real archives hold their assets back to back with no gaps (checked:
     * g00s000 32,939 assets, g00s002 39,320, all gap 0), and the game relies on it: with only the sizes
     * shrunk (0.1.116-0.1.118) the leftover tails became gaps and the game's heap broke at the menu every
     * run (reads that span several neighbouring assets). So each shrunk model's tail is cut out of the
     * virtual archive (rt64_lowlod_open rebuilds the block table to match) and every toc entry after it in
     * that archive moves down by what was cut before it. */
    uint32_t ofs_n = 0; uint8_t *ofs = (uint8_t *)dat1_sec(toc, tn, 0xDCD720B5u, &ofs_n);
    if (!ofs) { free(raw); free(toc); return NULL; }
    for (int a = 0; a < g_narch; a++) {
        ArchModels *A = &g_arch[a]; int k = 0;
        for (int i = 0; i < A->n; i++) k += A->m[i].nsize && A->m[i].nsize < A->m[i].size;
        if (!k) continue;
        A->rm_lo = malloc(sizeof(uint64_t) * (size_t)k); A->rm_cum = malloc(sizeof(uint64_t) * (size_t)k); A->rm_len = malloc(sizeof(uint32_t) * (size_t)k);
        if (!A->rm_lo || !A->rm_cum || !A->rm_len) { free(raw); free(toc); return NULL; }
        uint64_t cum = 0; A->nrm = 0;
        for (int i = 0; i < A->n; i++) {                     /* m[] is sorted by offset */
            Mdl *m = &A->m[i];
            if (!(m->nsize && m->nsize < m->size)) continue;
            A->rm_lo[A->nrm] = m->off + m->nsize; A->rm_len[A->nrm] = m->size - m->nsize;
            cum += m->size - m->nsize; A->rm_cum[A->nrm] = cum; A->nrm++;
        }
    }
    for (size_t i = 0; 8 * i + 8 <= ofs_n; i++) {
        uint32_t a = rd32(ofs + 8 * i), o = rd32(ofs + 8 * i + 4);
        if ((int)a < g_narch && g_arch[a].nrm) wr32(ofs + 8 * i + 4, (uint32_t)(o - removed_before(&g_arch[a], o)));
    }
    for (size_t i = 0; i < g_nby; i++) { Mdl *m = g_by_ti[i]; m->tsize = m->nsize && m->nsize < m->size ? m->nsize : m->size; }
    /* 0.1.118: the file the game gets is exactly as long as the real toc (0.1.116 served it 139 KB longer,
     * zlib level 1, while the path's size on disk says otherwise). Not the menu crash after all (0.1.118
     * still crashed; see the packing above), but kept: best compression, zero bytes after the stream up to
     * the real length (inflate stops at the stream's end), or the real toc if it can't fit. */
    uLongf bound = compressBound((uLong)tn);
    size_t cap_out = n > 8 + bound ? n : 8 + bound;
    uint8_t *out = calloc(1, cap_out);
    static const int lv[] = { 9, 6 };
    uLongf cl = 0; int ok = 0;
    for (int i = 0; out && i < 2 && !ok; i++) {
        cl = bound;
        if (compress2(out + 8, &cl, toc, (uLong)tn, lv[i]) == Z_OK && 8 + (size_t)cl <= n) ok = 1;
    }
    if (!ok) {
        rt64_log("lowlod: rewritten toc does not fit in the real toc's %zu bytes: toc read as it is", n);
        for (int a = 0; a < g_narch; a++) { free(g_arch[a].rm_lo); free(g_arch[a].rm_cum); free(g_arch[a].rm_len); g_arch[a].rm_lo = g_arch[a].rm_cum = NULL; g_arch[a].rm_len = NULL; g_arch[a].nrm = 0; }
        for (size_t i = 0; i < g_nby; i++) g_by_ti[i]->tsize = 0;
        free(raw); free(toc); free(out); return NULL;
    }
    memset(out + 8 + cl, 0, n - 8 - cl);
    memcpy(out, raw, 8);                                      /* magic + uncompressed size: unchanged */
    free(raw); free(toc);
    g_sz_applied = applied;
    *outn = n;
    return out;
}

/* 0.1.116: the size pass. A model's rewritten size depends only on its header part (lowlod_new_size), so
 * the pass reads just the blocks holding each model's start (about 40% of the blocks that hold models)
 * and nothing is rewritten. It runs once, at full speed, on the first start: before the game is given the
 * toc, so the smaller sizes apply from that very run (0.1.115 ran it in the background at idle priority,
 * where it barely moved while the game kept the CPU busy). The on-screen bar shows its progress.
 * RT64_LOWLOD_PASS=0: no pass (sizes are then only learned from the models the game reads). */
#include <sched.h>
#include <sys/resource.h>
static _Atomic int g_pass_next; static _Atomic unsigned g_pass_blocks;
static void size_set(Mdl *m, uint32_t ns) {                   /* ns == m->size: looked at, left as it is */
    if (m->nsize) return;
    m->nsize = ns; g_sz_known++; g_sz_dirty = 1;
}
static void pass_archive(int a) {
    ArchModels *A = &g_arch[a];
    int left = 0; for (int i = 0; i < A->n; i++) left += !A->m[i].nsize;
    if (!left) { g_pass_seen += (unsigned)A->n; return; }
    char p[1200]; snprintf(p, sizeof p, "%s/%s", g_dir, A->name);
    VArch v; memset(&v, 0, sizeof v); v.ai = a;
    v.fd = open(p, O_RDONLY | O_CLOEXEC);
    struct stat st; uint8_t h[32];
    if (v.fd < 0 || fstat(v.fd, &st) || pread(v.fd, h, 32, 0) != 32 || memcmp(h, "DSAR", 4)) { if (v.fd >= 0) close(v.fd); g_pass_seen += (unsigned)A->n; return; }
    v.osize = (uint64_t)st.st_size; v.hdr_end = rd32(h + 12);
    if (v.hdr_end < 32 || (v.hdr_end - 32) % 32 || v.hdr_end > (64u << 20)) { close(v.fd); g_pass_seen += (unsigned)A->n; return; }
    v.hdr = malloc(v.hdr_end); v.nb = (int)((v.hdr_end - 32) / 32); v.b = calloc((size_t)v.nb + 1, sizeof *v.b);
    uint8_t *mark = calloc((size_t)v.nb + 1, 1); v.msel = calloc((size_t)A->n + 1, 1);
    int ok = v.hdr && v.b && mark && v.msel && pread(v.fd, v.hdr, v.hdr_end, 0) == (ssize_t)v.hdr_end;
    for (int i = 0; ok && i < v.nb; i++) {
        const uint8_t *e = v.hdr + 32 + 32 * i;
        v.b[i].roff = rd64(e); v.b[i].coff = rd64(e + 8); v.b[i].rsize = rd32(e + 16); v.b[i].csize = rd32(e + 20); v.b[i].type = e[24];
        if (i && v.b[i].roff < v.b[i - 1].roff) ok = 0;
    }
    if (ok) { int nm = 0, nmo = 0; v.vbase = (v.osize + 15) & ~15ull; select_models(&v, A, mark, &nm, &nmo); }
    uint8_t *blk = NULL; uint32_t blkn = 0; int cur = -1;          /* the last block decoded */
    uint8_t *d = NULL; size_t dcap = 0;
    unsigned cnt = 0;
    for (int mi = 0; ok && mi < A->n; mi++) {
        Mdl *m = &A->m[mi];
        g_pass_seen++; cnt++;
        if (m->nsize) continue;
        if (!v.msel[mi]) { size_set(m, m->size); continue; }        /* served as it is: its size stays */
        size_t want = 4096 < m->size ? 4096 : m->size, have = 0;
        int64_t r = -1;
        for (int round = 0; round < 3 && r < 0; round++) {
            if (want > dcap) { uint8_t *nd = realloc(d, want); if (!nd) break; d = nd; dcap = want; }   /* keeps the bytes already read */
            uint64_t pos = m->off + have, end = m->off + want;
            for (int bi = blk_find(&v, pos); bi >= 0 && bi < v.nb && pos < end; bi++) {
                Blk *k = &v.b[bi];
                if (bi != cur) {
                    if (blkn < k->rsize) { free(blk); blk = malloc(k->rsize); blkn = blk ? k->rsize : 0; }
                    if (!blk || blk_decode(&v, bi, blk)) { cur = -1; break; }
                    cur = bi; g_pass_blocks++;
                }
                uint64_t x = pos - k->roff, y = (end < k->roff + k->rsize ? end : k->roff + k->rsize) - k->roff;
                memcpy(d + (pos - m->off), blk + x, (size_t)(y - x)); pos = k->roff + y;
            }
            if (pos != end) break;
            have = want;
            r = lowlod_new_size(d, have, m->size, m->q | (m->chr ? 16 : 0) | (m->chr == 2 ? 32 : 0));
            if (r < 0 && have >= 36 + 16) {                         /* more: the section table, then the three sections the size depends on */
                size_t ns = rd16(d + 36 + 12), need = 36 + 16 + 12 * ns;
                if (ns > 64) break;
                if (need <= have) {
                    for (size_t i = 0; i < ns; i++) {
                        uint32_t tg = rd32(d + 36 + 16 + 12 * i), so = rd32(d + 36 + 20 + 12 * i), sz = rd32(d + 36 + 24 + 12 * i);
                        if (tg == T_LOOK || tg == T_MESH || tg == T_BUILT) { size_t e = 36 + (size_t)so + sz; if (e > need) need = e; }
                    }
                }
                if (need > m->size) need = m->size;
                if (need <= want) break;
                want = need;
            }
        }
        if (r == 0) size_set(m, m->size);
        else if (r > 0 && r < m->size) size_set(m, (uint32_t)r);
    }
    g_pass_seen += (unsigned)A->n - cnt;
    free(d); free(blk); free(mark); free(v.msel); free(v.b); free(v.hdr); free(v.tmp); if (v.fd >= 0) close(v.fd);
}
static void *pass_worker(void *arg) {
    (void)arg;
    for (int a; (a = g_pass_next++) < g_narch; ) pass_archive(a);
    return NULL;
}
/* the size pass's progress for the on-screen bar (jni64.c): 0..1000, -1 when it is not running */
int rt64_lowlod_progress(void) {
    if (!g_pass_running || !g_nby) return -1;
    unsigned v = g_pass_seen; if (v > g_nby) v = (unsigned)g_nby;
    return (int)(1000ull * v / g_nby);
}
static void sizes_pass(void) {
    const char *e = getenv("RT64_LOWLOD_PASS");
    if (e && *e == '0') return;
    if (!g_by_ti) return;
    unsigned todo = 0; for (size_t i = 0; i < g_nby; i++) todo += !g_by_ti[i]->nsize;
    if (!todo) return;
    struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
    rt64_log("lowlod: working out the rewritten size of %u models (first start only)", todo);
    g_pass_seen = 0; g_pass_next = 0; g_pass_running = 1;
    long nc = sysconf(_SC_NPROCESSORS_ONLN); int nt = nc > 4 ? 4 : nc > 1 ? (int)nc : 1;
    pthread_t t[4]; int nst = 0;
    for (int i = 1; i < nt; i++) {
        pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 1 << 20);
        if (!pthread_create(&t[nst], &at, pass_worker, NULL)) nst++;
        pthread_attr_destroy(&at);
    }
    pass_worker(NULL);
    for (int i = 0; i < nst; i++) pthread_join(t[i], NULL);
    g_pass_running = 0; rt64_lowlod_pass_done = 1;
    sizes_save();
    clock_gettime(CLOCK_MONOTONIC, &t1);
    unsigned smaller = 0; for (size_t i = 0; i < g_nby; i++) smaller += g_by_ti[i]->nsize && g_by_ti[i]->nsize < g_by_ti[i]->size;
    rt64_log("lowlod: sizes worked out in %.1f s (%u blocks read, %d threads): %u of %zu models known, %u of them smaller",
             (double)(t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9, (unsigned)g_pass_blocks, nst + 1, (unsigned)g_sz_known, g_nby, smaller);
}

/* 0.1.133 (TJ: faster loading/streaming): rewritten models and blocks are built OUTSIDE the archive's lock. Up to
 * 0.1.132 the whole build (reading and decoding the original blocks, rewriting and simplifying the model, coding the
 * literal block) ran under v->lk, so every reader of a rewritten block of that archive queued behind it; the
 * models live in a few archives (g00s000-008), so model loading was close to one thread. Now the lock only covers
 * the caches: a reader takes a cached entry (ref + 1, released after its copy), or marks the model / block as
 * being built, builds it unlocked (per-thread scratch), and puts it in the cache; a second reader asking for the
 * same one meanwhile waits for that build instead of doing it twice. A model build never waits for a block, so
 * no reader waits in a cycle. Cache entries in use are never evicted; a finished build waits for an entry to be
 * let go (holders only copy from it, then release) rather than go uncached, so a model spread over many blocks
 * is built once, not once per block. */
static _Atomic uint64_t g_vb_built, g_vb_ns, g_vb_wait_ns, g_vb_hits; static _Atomic int g_vb_now, g_vb_peak;
static uint64_t mono_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static int bld_has(const int *l, int x) { for (int i = 0; i < VBUILD_N; i++) if (l[i] == x) return 1; return 0; }
static void bld_put(int *l, int x) { for (int i = 0; i < VBUILD_N; i++) if (l[i] == -1) { l[i] = x; return; } }
static void bld_drop(int *l, int x) { for (int i = 0; i < VBUILD_N; i++) if (l[i] == x) { l[i] = -1; return; } }
static void vbuild_init(VArch *v) {
    pthread_mutex_init(&v->lk, NULL); pthread_cond_init(&v->cv, NULL);
    for (int i = 0; i < VBUILD_N; i++) v->bld_m[i] = v->bld_b[i] = -1;
}
/* the rewritten model mi, built unlocked; NULL if it could not be read */
static uint8_t *model_build(VArch *v, int mi) {
    Mdl *m = &g_arch[v->ai].m[mi];
    uint8_t *d = malloc(m->size);
    if (!d) return NULL;
    int b0 = blk_find(v, m->off);
    uint64_t pos = m->off, end = m->off + m->size;
    uint8_t *blk = NULL; uint32_t blkn = 0;
    for (int bi = b0; bi >= 0 && bi < v->nb && pos < end; bi++) {
        Blk *k = &v->b[bi];
        if (blkn < k->rsize) { free(blk); blk = malloc(k->rsize); blkn = blk ? k->rsize : 0; }
        if (!blk || blk_decode(v, bi, blk)) { free(blk); free(d); return NULL; }
        uint64_t a = pos - k->roff, e = (end < k->roff + k->rsize ? end : k->roff + k->rsize) - k->roff;
        memcpy(d + (pos - m->off), blk + a, (size_t)(e - a)); pos = k->roff + e;
    }
    free(blk);
    if (pos != end) { free(d); return NULL; }
    int pr = rt64_lowlod_patch_model(d, m->size, m->q | (m->chr ? 16 : 0) | (m->chr == 2 ? 32 : 0));
    if (pr) { if (m->chr) g_st_chars++; size_note(m, d); }
    if (m->tsize && m->tsize < m->size && (!pr || 36 + (uint64_t)rd32(d + 36 + 8) > m->tsize)) {
        static _Atomic int warned;
        if (warned++ < 8) rt64_log("lowlod: ERROR model at %llu in %s: rewritten to %u bytes, the toc says %u (%s)", (unsigned long long)m->off, g_arch[v->ai].name,
                                   pr ? 36 + rd32(d + 36 + 8) : m->size, m->tsize, pr ? "bigger" : "not rewritten");
    }
    return d;
}
/* the rewritten model mi: *slot = its cache entry (release with model_release), or -1 = the caller's own copy */
static uint8_t *model_acquire(VArch *v, int mi, int *slot) {
    pthread_mutex_lock(&v->lk);
    for (;;) {
        for (int i = 0; i < 4; i++) if (v->mc[i].data && v->mc[i].mi == mi) { v->mc[i].ref++; *slot = i; uint8_t *d = v->mc[i].data; pthread_mutex_unlock(&v->lk); return d; }
        if (!bld_has(v->bld_m, mi)) break;
        uint64_t w0 = mono_ns(); pthread_cond_wait(&v->cv, &v->lk); g_vb_wait_ns += mono_ns() - w0;
    }
    bld_put(v->bld_m, mi);
    pthread_mutex_unlock(&v->lk);
    uint8_t *d = model_build(v, mi);
    pthread_mutex_lock(&v->lk);
    *slot = -1;
    while (d && *slot < 0) {
        for (int t = 0; t < 4; t++) {
            int i = (v->mc_next + t) % 4;
            if (v->mc[i].data && v->mc[i].ref) continue;
            free(v->mc[i].data); v->mc[i].data = d; v->mc[i].mi = mi; v->mc[i].n = g_arch[v->ai].m[mi].size; v->mc[i].ref = 1;
            v->mc_next = (i + 1) % 4; *slot = i; break;
        }
        if (*slot < 0) pthread_cond_wait(&v->cv, &v->lk);
    }
    bld_drop(v->bld_m, mi);                                   /* only now: whoever waited for it finds it cached */
    pthread_cond_broadcast(&v->cv);
    pthread_mutex_unlock(&v->lk);
    return d;
}
static void model_release(VArch *v, int slot, uint8_t *d) {
    if (slot < 0) { free(d); return; }
    pthread_mutex_lock(&v->lk); if (!--v->mc[slot].ref) pthread_cond_broadcast(&v->cv); pthread_mutex_unlock(&v->lk);
}
/* rewritten block bi as a literal-only LZ4 block, built unlocked; *n its size */
static uint8_t *vblock_build(VArch *v, int bi, uint32_t *n) {
    Blk *k = &v->b[bi];
    uint8_t *raw = malloc(k->rsize), *enc = malloc(lit_size(k->rsize));
    if (!raw || !enc || blk_decode(v, bi, raw)) { free(raw); free(enc); return NULL; }
    /* overwrite the parts of rewritten models that fall in this block */
    ArchModels *A = &g_arch[v->ai];
    int lo = 0, hi = A->n;                                  /* first model ending after the block start */
    while (lo < hi) { int mid = (lo + hi) / 2; if (A->m[mid].off + A->m[mid].size <= k->roff) lo = mid + 1; else hi = mid; }
    for (int mi = lo; mi < A->n && A->m[mi].off < k->roff + k->rsize; mi++) {
        if (!v->msel[mi]) continue;                         /* not rewritten: its other blocks are served as they are */
        int slot; uint8_t *d = model_acquire(v, mi, &slot);
        if (!d) continue;                                   /* could not rebuild: the original bytes stay */
        uint64_t a = A->m[mi].off > k->roff ? A->m[mi].off : k->roff;
        uint64_t e = A->m[mi].off + A->m[mi].size < k->roff + k->rsize ? A->m[mi].off + A->m[mi].size : k->roff + k->rsize;
        memcpy(raw + (a - k->roff), d + (a - A->m[mi].off), (size_t)(e - a));
        model_release(v, slot, d);
    }
    /* 0.1.119: cut the shrunk models' tails out (the toc the game got lists the archive without them) */
    uint32_t rs = k->rsize;
    if (A->nrm) {
        uint64_t cut0 = removed_before(A, k->roff), cut1 = removed_before(A, k->roff + k->rsize);
        if (cut1 > cut0) {
            uint32_t w = 0;
            for (uint32_t x = 0; x < k->rsize; ) {
                uint64_t g = k->roff + x;
                /* the range holding g, if any */
                int lo = 0, hi = A->nrm;
                while (lo < hi) { int mid = (lo + hi) / 2; if (A->rm_lo[mid] + A->rm_len[mid] <= g) lo = mid + 1; else hi = mid; }
                if (lo < A->nrm && A->rm_lo[lo] <= g) { uint64_t e = A->rm_lo[lo] + A->rm_len[lo]; x = (uint32_t)((e < k->roff + k->rsize ? e : k->roff + k->rsize) - k->roff); continue; }
                uint64_t nx = lo < A->nrm && A->rm_lo[lo] < k->roff + k->rsize ? A->rm_lo[lo] - k->roff : k->rsize;
                memmove(raw + w, raw + x, (size_t)(nx - x)); w += (uint32_t)(nx - x); x = (uint32_t)nx;
            }
            rs = w;
        }
    }
    uint32_t en = lit_encode(raw, rs, enc);
    free(raw);
    *n = en; return enc;
}
static const uint8_t *vblock_acquire(VArch *v, int bi, uint32_t *n, int *slot) {
    pthread_mutex_lock(&v->lk);
    for (;;) {
        for (int i = 0; i < 4; i++) if (v->bc[i].data && v->bc[i].bi == bi) {
            v->bc[i].ref++; *slot = i; *n = v->bc[i].n; const uint8_t *e = v->bc[i].data; pthread_mutex_unlock(&v->lk); g_vb_hits++; return e;
        }
        if (!bld_has(v->bld_b, bi)) break;
        uint64_t w0 = mono_ns(); pthread_cond_wait(&v->cv, &v->lk); g_vb_wait_ns += mono_ns() - w0;
    }
    bld_put(v->bld_b, bi);
    pthread_mutex_unlock(&v->lk);
    int now = ++g_vb_now; { int pk = g_vb_peak; while (now > pk && !atomic_compare_exchange_weak(&g_vb_peak, &pk, now)) { } }
    uint64_t t0 = mono_ns();
    uint32_t en = 0; uint8_t *e = vblock_build(v, bi, &en);
    g_vb_ns += mono_ns() - t0; g_vb_now--; g_vb_built++;
    pthread_mutex_lock(&v->lk);
    *slot = -1;
    while (e && *slot < 0) {
        for (int t = 0; t < 4; t++) {
            int i = (v->bc_next + t) % 4;
            if (v->bc[i].data && v->bc[i].ref) continue;
            free(v->bc[i].data); v->bc[i].data = e; v->bc[i].bi = bi; v->bc[i].n = en; v->bc[i].ref = 1;
            v->bc_next = (i + 1) % 4; *slot = i; break;
        }
        if (*slot < 0) pthread_cond_wait(&v->cv, &v->lk);
    }
    bld_drop(v->bld_b, bi);
    pthread_cond_broadcast(&v->cv);
    pthread_mutex_unlock(&v->lk);
    *n = en; return e;
}
static void vblock_release(VArch *v, int slot, const uint8_t *e) {
    if (slot < 0) { free((void *)e); return; }
    pthread_mutex_lock(&v->lk); if (!--v->bc[slot].ref) pthread_cond_broadcast(&v->cv); pthread_mutex_unlock(&v->lk);
}

static VArch *g_va[64];
static pthread_mutex_t g_va_lk = PTHREAD_MUTEX_INITIALIZER;

/* host path of an opened file -> its virtual archive (NULL: read it as it is) */
void *rt64_lowlod_open(const char *host) {
    if (g_on == 0) return NULL;
    const char *base = strrchr(host, '/'); base = base ? base + 1 : host;
    if (!strcasestr(host, "asset_archive") || (strncasecmp(base, "g", 1) && strcasecmp(base, "toc"))) return NULL;
    if (g_on < 0) {
        pthread_mutex_lock(&g_va_lk);
        if (!g_dir[0]) snprintf(g_dir, sizeof g_dir, "%.*s", (int)(base - host - 1), host);
        pthread_mutex_unlock(&g_va_lk);
    }
    pthread_once(&g_once, load_index);
    if (!g_on || !g_narch) return NULL;
    if (!strcasecmp(base, "toc")) {                         /* 0.1.115: the toc with rewritten model sizes */
        static VArch *tv; static int tried;
        pthread_mutex_lock(&g_va_lk);
        if (!tried) {
            tried = 1;
            sizes_pass();
            size_t n = 0; uint8_t *t = toc_build(host, &n);
            VArch *v = t ? calloc(1, sizeof *v) : NULL;
            if (v) {
                v->fd = -1; v->ai = -1; v->hdr = t; v->hdr_end = (uint32_t)n; v->osize = v->vbase = v->vsize = n;
                vbuild_init(v); tv = v;
                rt64_log("lowlod: toc given to the game with %u models at their rewritten size (of %zu)", (unsigned)g_sz_applied, g_nby);
            } else { free(t); rt64_log("lowlod: toc read as it is (no rewritten sizes known yet, or RT64_LOWLOD_TOC=0)"); }
        }
        pthread_mutex_unlock(&g_va_lk);
        return tv;
    }
    int ai = -1;
    for (int a = 0; a < g_narch && a < 64; a++) if (!strcasecmp(base, g_arch[a].name)) { ai = a; break; }
    if (ai < 0 || !g_arch[ai].n) return NULL;
    pthread_mutex_lock(&g_va_lk);
    if (g_va[ai]) { pthread_mutex_unlock(&g_va_lk); return g_va[ai]; }
    VArch *v = calloc(1, sizeof *v);
    int fd = open(host, O_RDONLY | O_CLOEXEC);
    struct stat st; uint8_t h[32];
    if (!v || fd < 0 || fstat(fd, &st) || pread(fd, h, 32, 0) != 32 || memcmp(h, "DSAR", 4)) goto fail;
    v->fd = fd; v->ai = ai; v->osize = (uint64_t)st.st_size;
    v->hdr_end = rd32(h + 12);
    if (v->hdr_end < 32 || (v->hdr_end - 32) % 32 || v->hdr_end > (64u << 20)) goto fail;
    v->hdr = malloc(v->hdr_end);
    if (!v->hdr || pread(fd, v->hdr, v->hdr_end, 0) != (ssize_t)v->hdr_end) goto fail;
    v->nb = (int)((v->hdr_end - 32) / 32);
    v->b = calloc((size_t)v->nb, sizeof *v->b);
    if (!v->b) goto fail;
    for (int i = 0; i < v->nb; i++) {
        const uint8_t *e = v->hdr + 32 + 32 * i;
        v->b[i].roff = rd64(e); v->b[i].coff = rd64(e + 8); v->b[i].rsize = rd32(e + 16); v->b[i].csize = rd32(e + 20); v->b[i].type = e[24];
        if (i && v->b[i].roff < v->b[i - 1].roff) goto fail;
    }
    /* blocks to rewrite: those holding models whose blocks are all LZ4 (or stored) */
    uint8_t *mark = calloc((size_t)v->nb, 1);
    ArchModels *A = &g_arch[ai];
    v->msel = calloc((size_t)A->n + 1, 1);
    if (!mark || !v->msel) { free(mark); goto fail; }
    v->vbase = (v->osize + 15) & ~15ull;
    int nmark = 0, nmodels = 0;
    select_models(v, A, mark, &nmark, &nmodels);
    /* a model whose size the toc lowered must be served rewritten (the size pass only lowers those) */
    for (int mi = 0; mi < A->n; mi++)
        if (A->m[mi].tsize && A->m[mi].tsize < A->m[mi].size && !v->msel[mi])
            rt64_log("lowlod: ERROR %s: model at %llu has a lowered size but is not rewritten", A->name, (unsigned long long)A->m[mi].off);
    v->vb = malloc(sizeof(int) * (size_t)(v->nb + 1)); v->vcoff = malloc(sizeof(uint64_t) * (size_t)(v->nb + 1)); v->vrs = malloc(sizeof(uint32_t) * (size_t)(v->nb + 1));
    uint8_t *nh = malloc(32 + 32 * (size_t)v->nb);
    if (!v->vb || !v->vcoff || !v->vrs || !nh || (A->nrm && rd32(v->hdr + 8) != (uint32_t)v->nb)) { free(nh); free(mark); goto fail; }
    /* 0.1.119: the block table of the packed archive: every block keeps its place in the file unless it
     * holds rewritten bytes (then it is rebuilt, after the end of the file); its uncompressed range moves
     * down by what was cut before it and shrinks by what was cut inside it; blocks cut away entirely go */
    memcpy(nh, v->hdr, 32);
    uint64_t at = v->vbase; int nb2 = 0, dropped = 0;
    for (int bi = 0; bi < v->nb; bi++) {
        uint64_t c0 = removed_before(A, v->b[bi].roff), c1 = removed_before(A, v->b[bi].roff + v->b[bi].rsize);
        uint32_t rs = v->b[bi].rsize - (uint32_t)(c1 - c0);
        if (!rs) { dropped++; continue; }
        uint8_t *e = nh + 32 + 32 * (size_t)nb2;
        memcpy(e, v->hdr + 32 + 32 * (size_t)bi, 32);
        wr64(e, v->b[bi].roff - c0); wr32(e + 16, rs);
        if (mark[bi] || c1 > c0) {
            v->vb[v->nvb] = bi; v->vcoff[v->nvb] = at; v->vrs[v->nvb] = rs; v->nvb++;
            uint32_t cs = lit_size(rs);
            wr64(e + 8, at); wr32(e + 20, cs); e[24] = 3;
            at += cs;
        }
        nb2++;
    }
    free(mark);
    wr32(nh + 8, (uint32_t)nb2); wr32(nh + 12, 32 + 32 * (uint32_t)nb2);
    if (A->nrm) wr64(nh + 16, rd64(nh + 16) - A->rm_cum[A->nrm - 1]);   /* 0.1.120: total uncompressed size (sum of block sizes) */
    free(v->hdr); v->hdr = nh; v->hdr_end = 32 + 32 * (uint32_t)nb2;
    v->vsize = at;
    if (A->nrm) rt64_log("lowlod: %s: %.1f MB of shrunk models cut out, %d blocks dropped; assets after them moved down to match the toc",
                         A->name, (double)A->rm_cum[A->nrm - 1] / 1048576.0, dropped);
    vbuild_init(v);
    g_va[ai] = v;
    pthread_mutex_unlock(&g_va_lk);
    rt64_log("lowlod: %s: %d of %d models rewritten as read (%d of %d blocks served rebuilt; file seen as %.0f MB, really %.0f MB)",
             g_arch[ai].name, nmodels, A->n, v->nvb, v->nb, (double)v->vsize / 1048576.0, (double)v->osize / 1048576.0);
    return v;
fail:
    if (fd >= 0) close(fd);
    if (v) { free(v->hdr); free(v->b); free(v->vb); free(v->vcoff); free(v->vrs); free(v->msel); free(v); }
    pthread_mutex_unlock(&g_va_lk);
    rt64_log("lowlod: %s: archive not recognised, read as it is", base);
    return NULL;
}
uint64_t rt64_lowlod_size(void *va) { return ((VArch *)va)->vsize; }

ssize_t rt64_lowlod_read(void *va, void *buf, size_t n, uint64_t off) {
    VArch *v = va; uint8_t *o = buf; size_t done = 0;
    /* 0.1.111: the lock only covers the rewritten blocks (shared caches); header copies and plain reads
       run unlocked, so the I/O workers no longer queue behind each other on one archive */
    while (done < n && off < v->vsize) {
        size_t want = n - done;
        if (off < v->hdr_end) {
            size_t c = (size_t)(v->hdr_end - off) < want ? (size_t)(v->hdr_end - off) : want;
            memcpy(o + done, v->hdr + off, c); done += c; off += c;
        } else if (off < v->osize) {
            size_t c = (size_t)(v->osize - off) < want ? (size_t)(v->osize - off) : want;
            { void rt64_io_ra(int); rt64_io_ra(v->fd); }   /* 0.1.139 (k32_file.c) */
            ssize_t r = pread(v->fd, o + done, c, (off_t)off);
            if (r < 0) { if (errno == EINTR) continue; break; }
            if (r == 0) break;
            { void rt64_io_nocache(int, int64_t, size_t); rt64_io_nocache(v->fd, (int64_t)off, (size_t)r); }   /* 0.1.114 */
            done += (size_t)r; off += (uint64_t)r;
        } else if (off < v->vbase) {
            size_t c = (size_t)(v->vbase - off) < want ? (size_t)(v->vbase - off) : want;
            memset(o + done, 0, c); done += c; off += c;
        } else {
            int lo = 0, hi = v->nvb - 1, j = -1;
            while (lo <= hi) { int mid = (lo + hi) / 2; if (v->vcoff[mid] <= off) { j = mid; lo = mid + 1; } else hi = mid - 1; }
            if (j < 0) break;
            uint32_t en = 0; size_t c = 0; int slot;
            const uint8_t *e = vblock_acquire(v, v->vb[j], &en, &slot);   /* 0.1.133: built outside v->lk */
            uint64_t a = off - v->vcoff[j];
            if (e && a < en) { c = (size_t)(en - a) < want ? (size_t)(en - a) : want; memcpy(o + done, e + a, c); }
            if (e) vblock_release(v, slot, e);
            if (!c) break;
            done += c; off += c;
        }
    }
    return (ssize_t)done;
}

void rt64_lowlod_report(void) {
    if (g_on != 1) return;
    static uint64_t last;
    uint64_t m = g_st_models;
    sizes_save();
    if (m == last) return;
    last = m;
    rt64_log("lowlod: %llu models rewritten so far (%llu of them characters, %llu left alone); their geometry %.1f MB -> %.1f MB; rewritten sizes known for next start: %u of %zu",
             (unsigned long long)m, (unsigned long long)g_st_chars, (unsigned long long)g_st_skipped, (double)g_st_before / 1048576.0, (double)g_st_after / 1048576.0,
             (unsigned)g_sz_known, g_nby);
    if (g_st_skin_nobuf + g_st_skin_buf + g_st_skin_left)
        rt64_log("lowlod: skinned models rewritten: %llu that had no weight buffer before, %llu that had one; Spider-Man models read at full detail: %llu",
                 (unsigned long long)g_st_skin_nobuf, (unsigned long long)g_st_skin_buf, (unsigned long long)g_st_skin_left);
    if (g_vb_built) rt64_log("lowlod: %llu shrunk blocks built in %.1f s of reader time (up to %d at once; %llu served from cache; %.1f s waiting for another reader's build)",
                             (unsigned long long)g_vb_built, g_vb_ns / 1e9, (int)g_vb_peak, (unsigned long long)g_vb_hits, g_vb_wait_ns / 1e9);
    if (g_st_same_n) rt64_log("lowlod: %llu models read as they are (nothing to drop); their geometry %.1f MB",
                              (unsigned long long)g_st_same_n, (double)g_st_same_b / 1048576.0);
    if (g_st_boxlod) rt64_log("lowlod: %llu looks had a box as their lowest detail level; one level up kept instead", (unsigned long long)g_st_boxlod);
    if (g_st_dv_before) rt64_log("lowlod: simplified meshes (1/%d): %llu vertices -> %llu", g_decim,
                                 (unsigned long long)g_st_dv_before, (unsigned long long)g_st_dv_after);
}

/* 0.1.130 (TJ: some objects stay cubes for good): the game's model load callback f_14177F0F0 returned false.
 * Hand edit in gen64 fn_002EF.c at L_14177F1B6 (lift64.py PRE_PATCH note). p = the model data the game was given
 * (36-byte model header + DAT1, or DAT1). Logs the first 300: its size, Built counts, which sections the load
 * path looks up are missing, and the toc entries of the models that size matches (rewritten or original). */
void rt64_model_load_fail(uint64_t data, uint64_t model) {
    static int n;
    int k = __atomic_fetch_add(&n, 1, __ATOMIC_RELAXED);
    if (k >= 300) { if (k == 300) rt64_log("lowlod: model load failures: more than 300, no more logged"); return; }
    const uint8_t *p = (const uint8_t *)(uintptr_t)data;
    if (!p) { rt64_log("lowlod: model load FAILED (no data), model object %#llx", (unsigned long long)model); return; }
    const uint8_t *d = p; uint32_t hdr = 0;
    if (rd32(p) == MODEL_MAGIC) { d = p + 36; hdr = 36; }
    if (rd32(d) != 0x44415431u) { rt64_log("lowlod: model load FAILED, data %#llx is not a model (starts %08x %08x)", (unsigned long long)data, rd32(p), rd32(p + 4)); return; }
    uint32_t dsz = rd32(d + 8); int ns = rd16(d + 12);
    static const uint32_t need[] = { T_LOOK, T_MESH, T_BUILT, T_IDX, T_VTX, 0x90CDB60Cu, 0x15DF9D3Bu, 0xEE31971Cu, 0xDCC88A19u, 0x0AD3A708u, 0x3250BB80u };
    char miss[256]; int ml = 0; miss[0] = 0;
    uint32_t nidx = 0, nvtx = 0;
    for (size_t j = 0; j < sizeof need / sizeof need[0]; j++) {
        int found = 0;
        for (int i = 0; i < ns && i < 64; i++) if (rd32(d + 16 + 12 * i) == need[j]) {
            found = 1;
            if (need[j] == T_BUILT && rd32(d + 24 + 12 * i) >= 0x6c) { uint32_t o = rd32(d + 20 + 12 * i); nidx = rd32(d + o + 0x64); nvtx = rd32(d + o + 0x68); }
        }
        if (!found && ml < 240) ml += snprintf(miss + ml, sizeof miss - ml, " %08x", need[j]);
    }
    char who[200]; int wl = 0; who[0] = 0; int hits = 0;
    for (int a = 0; a < g_narch && hits < 4; a++) for (int i = 0; i < g_arch[a].n && hits < 4; i++) {
        const Mdl *m = &g_arch[a].m[i];
        if ((m->nsize && m->nsize == 36 + dsz) || m->size == 36 + dsz) { wl += snprintf(who + wl, sizeof who - wl, " %s#%u%s", g_arch[a].name, m->ti, m->nsize && m->nsize < m->size ? "(rewritten)" : ""); hits++; }
    }
    rt64_log("lowlod: model load FAILED: DAT1 %u bytes%s, %d sections, Built indices %u vertices %u; missing:%s; toc entries of that size:%s",
             dsz, hdr ? " (with header)" : "", ns, nidx, nvtx, ml ? miss : " none", hits ? who : " none");
}
