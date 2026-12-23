/* bcrypt.dll for the 64-bit runtime: AES (GCM, CBC, ECB) and the RNG.
 *
 * The game opens "AES" with ChainingModeGCM (0x14169eb30) for save data
 * ("Decryption error", "Missing decryption header/footer", "SAVE:Transfer:
 * Encrypt failed"), so this is a real implementation with Windows' NTSTATUS
 * codes, not a stub. Self-contained C: table AES (FIPS-197) and GHASH with a
 * 4-bit table (NIST SP 800-38D); no OpenSSL on Android. Checked against NIST
 * GCM vectors and Python's cryptography in test/bcrypt_test.c.
 *
 * Handles are runtime-owned objects (the core's guest heap when present, so
 * the game never holds a tagged Android malloc pointer). The caller's
 * pbKeyObject buffer, if any, is not used: the key lives in our handle, which
 * Windows allows (the buffer is only "may be used"). GCM chaining
 * (BCRYPT_AUTH_MODE_CHAIN_CALLS_FLAG) keeps its running state in the key
 * handle, one chain per key at a time.
 *
 * Exports: BCryptOpenAlgorithmProvider, BCryptCloseAlgorithmProvider,
 * BCryptSetProperty, BCryptGetProperty, BCryptGenerateSymmetricKey,
 * BCryptImportKey, BCryptExportKey, BCryptDestroyKey, BCryptEncrypt,
 * BCryptDecrypt, BCryptGenRandom. */
#include "win64_shim.h"
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/random.h>
#include <pthread.h>

typedef int32_t NTSTATUS;
typedef uint32_t ULONG;
#define STATUS_SUCCESS            ((NTSTATUS)0x00000000)
#define STATUS_INVALID_HANDLE     ((NTSTATUS)0xC0000008)
#define STATUS_INVALID_PARAMETER  ((NTSTATUS)0xC000000D)
#define STATUS_NO_MEMORY          ((NTSTATUS)0xC0000017)
#define STATUS_BUFFER_TOO_SMALL   ((NTSTATUS)0xC0000023)
#define STATUS_NOT_SUPPORTED      ((NTSTATUS)0xC00000BB)
#define STATUS_INVALID_BUFFER_SIZE ((NTSTATUS)0xC0000206)
#define STATUS_NOT_FOUND          ((NTSTATUS)0xC0000225)
#define STATUS_AUTH_TAG_MISMATCH  ((NTSTATUS)0xC000A002)
#define STATUS_DATA_ERROR         ((NTSTATUS)0xC000003E)

#define BCRYPT_BLOCK_PADDING              0x00000001u
#define BCRYPT_USE_SYSTEM_PREFERRED_RNG   0x00000002u
#define BCRYPT_AUTH_MODE_CHAIN_CALLS_FLAG 0x00000001u
#define BCRYPT_AUTH_MODE_IN_PROGRESS_FLAG 0x00000002u
#define BCRYPT_KEY_DATA_BLOB_MAGIC        0x4d42444bu   /* "KDBM" */
#define BCRYPT_KEY_DATA_BLOB_VERSION1     1u

/* BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO, Win64 layout (88 bytes) */
typedef struct {
    ULONG cbSize, dwInfoVersion;
    uint8_t *pbNonce; ULONG cbNonce;
    uint8_t *pbAuthData; ULONG cbAuthData;
    uint8_t *pbTag; ULONG cbTag;
    uint8_t *pbMacContext; ULONG cbMacContext;
    ULONG cbAAD; uint64_t cbData; ULONG dwFlags;
} AUTH_INFO;
_Static_assert(sizeof(AUTH_INFO) == 88, "BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO is 88 bytes on Win64");

/* ------------------------------------------------------------------ AES */
static uint8_t SBOX[256], INV[256];
static uint32_t TE[4][256], TD[4][256];
static int g_tables;
static uint8_t xt(uint8_t a) { return (uint8_t)((a << 1) ^ ((a & 0x80) ? 0x1b : 0)); }
static uint8_t gmul(uint8_t a, uint8_t b) { uint8_t r = 0; while (b) { if (b & 1) r ^= a; a = xt(a); b >>= 1; } return r; }
static uint32_t rotr8(uint32_t v) { return (v >> 8) | (v << 24); }
static void aes_tables(void) {
    if (__atomic_load_n(&g_tables, __ATOMIC_ACQUIRE)) return;
    /* S-box from the multiplicative inverse and the affine map */
    uint8_t p = 1, q = 1;
    do {
        p = (uint8_t)(p ^ (p << 1) ^ ((p & 0x80) ? 0x1b : 0));
        q ^= q << 1; q ^= q << 2; q ^= q << 4; if (q & 0x80) q ^= 0x09;
        uint8_t x = (uint8_t)(q ^ (q << 1 | q >> 7) ^ (q << 2 | q >> 6) ^ (q << 3 | q >> 5) ^ (q << 4 | q >> 4));
        SBOX[p] = x ^ 0x63;
    } while (p != 1);
    SBOX[0] = 0x63;
    for (int i = 0; i < 256; i++) INV[SBOX[i]] = (uint8_t)i;
    for (int i = 0; i < 256; i++) {
        uint8_t s = SBOX[i], v = INV[i];
        uint32_t e = (uint32_t)gmul(s, 2) | (uint32_t)s << 8 | (uint32_t)s << 16 | (uint32_t)gmul(s, 3) << 24;
        uint32_t d = (uint32_t)gmul(v, 14) | (uint32_t)gmul(v, 9) << 8 | (uint32_t)gmul(v, 13) << 16 | (uint32_t)gmul(v, 11) << 24;
        for (int t = 0; t < 4; t++) { TE[t][i] = e; TD[t][i] = d; e = (e << 8) | (e >> 24); d = (d << 8) | (d >> 24); }
    }
    __atomic_store_n(&g_tables, 1, __ATOMIC_RELEASE);
}
typedef struct { int nr; uint32_t ek[60], dk[60]; } Aes;
static uint32_t ld32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void st32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t subw(uint32_t w) {
    return (uint32_t)SBOX[w & 255] | (uint32_t)SBOX[w >> 8 & 255] << 8 | (uint32_t)SBOX[w >> 16 & 255] << 16 | (uint32_t)SBOX[w >> 24] << 24;
}
static void aes_init(Aes *a, const uint8_t *key, int len) {
    aes_tables();
    int nk = len / 4; a->nr = nk + 6;
    int tot = 4 * (a->nr + 1);
    uint8_t rc = 1;
    for (int i = 0; i < nk; i++) a->ek[i] = ld32(key + 4 * i);
    for (int i = nk; i < tot; i++) {
        uint32_t t = a->ek[i - 1];
        if (i % nk == 0) { t = subw(rotr8(t)) ^ rc; rc = xt(rc); }
        else if (nk > 6 && i % nk == 4) t = subw(t);
        a->ek[i] = a->ek[i - nk] ^ t;
    }
    /* equivalent inverse cipher key schedule */
    for (int r = 0; r <= a->nr; r++)
        for (int c = 0; c < 4; c++) {
            uint32_t w = a->ek[4 * (a->nr - r) + c];
            if (r > 0 && r < a->nr)
                w = TD[0][SBOX[w & 255]] ^ TD[1][SBOX[w >> 8 & 255]] ^ TD[2][SBOX[w >> 16 & 255]] ^ TD[3][SBOX[w >> 24]];
            a->dk[4 * r + c] = w;
        }
}
static void aes_enc(const Aes *a, const uint8_t in[16], uint8_t out[16]) {
    uint32_t s0 = ld32(in) ^ a->ek[0], s1 = ld32(in + 4) ^ a->ek[1], s2 = ld32(in + 8) ^ a->ek[2], s3 = ld32(in + 12) ^ a->ek[3];
    const uint32_t *k = a->ek + 4;
    for (int r = 1; r < a->nr; r++, k += 4) {
        uint32_t t0 = TE[0][s0 & 255] ^ TE[1][s1 >> 8 & 255] ^ TE[2][s2 >> 16 & 255] ^ TE[3][s3 >> 24] ^ k[0];
        uint32_t t1 = TE[0][s1 & 255] ^ TE[1][s2 >> 8 & 255] ^ TE[2][s3 >> 16 & 255] ^ TE[3][s0 >> 24] ^ k[1];
        uint32_t t2 = TE[0][s2 & 255] ^ TE[1][s3 >> 8 & 255] ^ TE[2][s0 >> 16 & 255] ^ TE[3][s1 >> 24] ^ k[2];
        uint32_t t3 = TE[0][s3 & 255] ^ TE[1][s0 >> 8 & 255] ^ TE[2][s1 >> 16 & 255] ^ TE[3][s2 >> 24] ^ k[3];
        s0 = t0; s1 = t1; s2 = t2; s3 = t3;
    }
#define FB(a0, a1, a2, a3) ((uint32_t)SBOX[(a0) & 255] | (uint32_t)SBOX[(a1) >> 8 & 255] << 8 | (uint32_t)SBOX[(a2) >> 16 & 255] << 16 | (uint32_t)SBOX[(a3) >> 24] << 24)
    st32(out, FB(s0, s1, s2, s3) ^ k[0]); st32(out + 4, FB(s1, s2, s3, s0) ^ k[1]);
    st32(out + 8, FB(s2, s3, s0, s1) ^ k[2]); st32(out + 12, FB(s3, s0, s1, s2) ^ k[3]);
#undef FB
}
static void aes_dec(const Aes *a, const uint8_t in[16], uint8_t out[16]) {
    uint32_t s0 = ld32(in) ^ a->dk[0], s1 = ld32(in + 4) ^ a->dk[1], s2 = ld32(in + 8) ^ a->dk[2], s3 = ld32(in + 12) ^ a->dk[3];
    const uint32_t *k = a->dk + 4;
    for (int r = 1; r < a->nr; r++, k += 4) {
        uint32_t t0 = TD[0][s0 & 255] ^ TD[1][s3 >> 8 & 255] ^ TD[2][s2 >> 16 & 255] ^ TD[3][s1 >> 24] ^ k[0];
        uint32_t t1 = TD[0][s1 & 255] ^ TD[1][s0 >> 8 & 255] ^ TD[2][s3 >> 16 & 255] ^ TD[3][s2 >> 24] ^ k[1];
        uint32_t t2 = TD[0][s2 & 255] ^ TD[1][s1 >> 8 & 255] ^ TD[2][s0 >> 16 & 255] ^ TD[3][s3 >> 24] ^ k[2];
        uint32_t t3 = TD[0][s3 & 255] ^ TD[1][s2 >> 8 & 255] ^ TD[2][s1 >> 16 & 255] ^ TD[3][s0 >> 24] ^ k[3];
        s0 = t0; s1 = t1; s2 = t2; s3 = t3;
    }
#define IB(a0, a1, a2, a3) ((uint32_t)INV[(a0) & 255] | (uint32_t)INV[(a1) >> 8 & 255] << 8 | (uint32_t)INV[(a2) >> 16 & 255] << 16 | (uint32_t)INV[(a3) >> 24] << 24)
    st32(out, IB(s0, s3, s2, s1) ^ k[0]); st32(out + 4, IB(s1, s0, s3, s2) ^ k[1]);
    st32(out + 8, IB(s2, s1, s0, s3) ^ k[2]); st32(out + 12, IB(s3, s2, s1, s0) ^ k[3]);
#undef IB
}

/* ---------------------------------------------------------------- GHASH */
typedef struct { uint64_t hi, lo; } U128;
typedef struct { U128 M[16]; } Ghash;          /* Shoup's 4-bit table of H */
static const uint64_t R4[16] = {
    0x0000, 0x1C20, 0x3840, 0x2460, 0x7080, 0x6CA0, 0x48C0, 0x54E0,
    0xE100, 0xFD20, 0xD940, 0xC560, 0x9180, 0x8DA0, 0xA9C0, 0xB5E0 };
static uint64_t be64(const uint8_t *p) { uint64_t v = 0; for (int i = 0; i < 8; i++) v = v << 8 | p[i]; return v; }
static void pbe64(uint8_t *p, uint64_t v) { for (int i = 7; i >= 0; i--) { p[i] = (uint8_t)v; v >>= 8; } }
static void ghash_init(Ghash *g, const uint8_t h[16]) {
    U128 V = { be64(h), be64(h + 8) };
    g->M[0].hi = g->M[0].lo = 0;
    g->M[8] = V;
    for (int i = 4; i > 0; i >>= 1) {          /* M[i] = M[2i] * x (shift right in GCM's bit order) */
        uint64_t t = (V.lo & 1) ? 0xE100000000000000ull : 0;
        V.lo = V.hi << 63 | V.lo >> 1; V.hi = V.hi >> 1 ^ t;
        g->M[i] = V;
    }
    for (int i = 2; i < 16; i <<= 1)
        for (int j = 1; j < i; j++) { g->M[i + j].hi = g->M[i].hi ^ g->M[j].hi; g->M[i + j].lo = g->M[i].lo ^ g->M[j].lo; }
}
static void ghash_mul(const Ghash *g, uint8_t X[16]) {   /* X = X * H */
    uint64_t zh, zl; int n = X[15] & 15;
    zh = g->M[n].hi; zl = g->M[n].lo;
    for (int i = 15; i >= 0; i--) {
        for (int half = (i == 15) ? 1 : 0; half < 2; half++) {
            n = half ? X[i] >> 4 : X[i] & 15;
            uint64_t rem = zl & 15;
            zl = zh << 60 | zl >> 4; zh = zh >> 4 ^ (R4[rem] << 48);
            zh ^= g->M[n].hi; zl ^= g->M[n].lo;
        }
    }
    pbe64(X, zh); pbe64(X + 8, zl);
}
static void ghash_update(const Ghash *g, uint8_t Y[16], const uint8_t *p, size_t n) {
    while (n) {
        size_t k = n < 16 ? n : 16;
        for (size_t i = 0; i < k; i++) Y[i] ^= p[i];
        ghash_mul(g, Y); p += k; n -= k;
    }
}

/* ---------------------------------------------------------------- handles */
enum { MODE_GCM = 1, MODE_CBC, MODE_ECB };
#define ALG_MAGIC 0x41424331u   /* 'ABC1' */
#define KEY_MAGIC 0x4b424331u   /* 'KBC1' */
#define RNG_ALG   2
typedef struct { uint32_t magic; int kind; int mode; } AlgH;
typedef struct {
    uint32_t magic; int mode; uint8_t key[32]; int keylen;
    Aes aes; Ghash gh;
    /* GCM chain state (BCRYPT_AUTH_MODE_CHAIN_CALLS_FLAG) */
    int chain; uint8_t J0[16], ctr[16], Y[16]; uint64_t alen, clen; uint8_t *chain_ctx;
} KeyH;

extern void *rt64_heap_alloc(void *heap, uint32_t flags, size_t n) __attribute__((weak));
extern void  rt64_heap_free(void *heap, void *p) __attribute__((weak));
static void *obj_alloc(size_t n) {
    if (rt64_heap_alloc) return rt64_heap_alloc(NULL, 8 /* HEAP_ZERO_MEMORY */, n);
    return calloc(1, n);                           /* host tests without the core */
}
static void obj_free(void *p, size_t n) {
    volatile uint8_t *v = p; for (size_t i = 0; i < n; i++) v[i] = 0;   /* wipe key material */
    if (rt64_heap_free) rt64_heap_free(NULL, p); else free(p);
}
/* Live handles: a stale or foreign handle is rejected with STATUS_INVALID_HANDLE
 * without being dereferenced (open addressing, pointer keys, tombstones). */
#define LIVE_CAP 1024
static void *g_live[LIVE_CAP];
static pthread_mutex_t g_live_lock = PTHREAD_MUTEX_INITIALIZER;
#define TOMB ((void *)1)
static unsigned slot_of(void *p) { uintptr_t v = (uintptr_t)p; v ^= v >> 17; v *= 0x9E3779B97F4A7C15ull; return (unsigned)(v >> 40) % LIVE_CAP; }
static int live_add(void *p) {
    pthread_mutex_lock(&g_live_lock);
    unsigned i = slot_of(p);
    for (unsigned n = 0; n < LIVE_CAP; n++, i = (i + 1) % LIVE_CAP)
        if (!g_live[i] || g_live[i] == TOMB) { g_live[i] = p; pthread_mutex_unlock(&g_live_lock); return 1; }
    pthread_mutex_unlock(&g_live_lock);
    w64_log("bcrypt: more than %d live handles", LIVE_CAP);
    return 0;
}
static int live_find(void *p, int remove) {
    if (!p) return 0;
    pthread_mutex_lock(&g_live_lock);
    unsigned i = slot_of(p); int found = 0;
    for (unsigned n = 0; n < LIVE_CAP && g_live[i]; n++, i = (i + 1) % LIVE_CAP)
        if (g_live[i] == p) { found = 1; if (remove) g_live[i] = TOMB; break; }
    pthread_mutex_unlock(&g_live_lock);
    return found;
}
static AlgH *alg_of(void *h) { AlgH *a = h; return (live_find(h, 0) && a->magic == ALG_MAGIC) ? a : NULL; }
static KeyH *key_of(void *h) { KeyH *k = h; return (live_find(h, 0) && k->magic == KEY_MAGIC) ? k : NULL; }

static int weq(const WCHAR *w, const char *s) {   /* case-insensitive wide == ascii */
    if (!w) return 0;
    for (; *s; s++, w++) { WCHAR a = *w; char b = *s; if (a >= 'a' && a <= 'z') a -= 32; if (b >= 'a' && b <= 'z') b -= 32; if (a != (WCHAR)b) return 0; }
    return *w == 0;
}
static void wlog(const char *what, const WCHAR *w) {
    char b[96]; int i = 0; for (; w && w[i] && i < 95; i++) b[i] = w[i] < 128 ? (char)w[i] : '?'; b[i] = 0;
    w64_log("bcrypt: %s \"%s\"", what, b);
}

/* --------------------------------------------------------------- the API */
NTSTATUS w64_BCryptOpenAlgorithmProvider(void **ph, const WCHAR *alg, const WCHAR *impl, ULONG flags) {
    (void)impl; (void)flags;
    if (!ph || !alg) return STATUS_INVALID_PARAMETER;
    int kind;
    if (weq(alg, "AES")) kind = 1;
    else if (weq(alg, "RNG")) kind = RNG_ALG;
    else { wlog("algorithm not provided", alg); *ph = NULL; return STATUS_NOT_FOUND; }
    AlgH *a = obj_alloc(sizeof *a); if (!a) return STATUS_NO_MEMORY;
    a->magic = ALG_MAGIC; a->kind = kind; a->mode = MODE_CBC;   /* Windows' default for AES is CBC */
    if (!live_add(a)) { obj_free(a, sizeof *a); return STATUS_NO_MEMORY; }
    *ph = a;
    return STATUS_SUCCESS;
}
NTSTATUS w64_BCryptCloseAlgorithmProvider(void *h, ULONG flags) {
    (void)flags; AlgH *a = alg_of(h); if (!a) return STATUS_INVALID_HANDLE;
    live_find(a, 1); a->magic = 0; obj_free(a, sizeof *a); return STATUS_SUCCESS;
}
static int mode_of_name(const WCHAR *w, ULONG cb) {
    if (!w || cb < 2) return 0;
    WCHAR tmp[40]; ULONG n = cb / 2; if (n > 39) n = 39;
    memcpy(tmp, w, n * 2); tmp[n] = 0;
    if (weq(tmp, "ChainingModeGCM")) return MODE_GCM;
    if (weq(tmp, "ChainingModeCBC")) return MODE_CBC;
    if (weq(tmp, "ChainingModeECB")) return MODE_ECB;
    return 0;
}
NTSTATUS w64_BCryptSetProperty(void *h, const WCHAR *prop, const uint8_t *in, ULONG cb, ULONG flags) {
    (void)flags;
    AlgH *a = alg_of(h); KeyH *k = a ? NULL : key_of(h);
    if (!a && !k) return STATUS_INVALID_HANDLE;
    if (!prop) return STATUS_INVALID_PARAMETER;
    if (weq(prop, "ChainingMode")) {
        if (a && a->kind != 1) return STATUS_NOT_SUPPORTED;
        int m = mode_of_name((const WCHAR *)in, cb);
        if (!m) { wlog("unsupported chaining mode", (const WCHAR *)in); return STATUS_NOT_SUPPORTED; }
        if (a) a->mode = m; else { k->mode = m; k->chain = 0; }
        return STATUS_SUCCESS;
    }
    wlog("SetProperty not supported", prop);
    return STATUS_NOT_SUPPORTED;
}
static NTSTATUS put(uint8_t *out, ULONG cbOut, ULONG *pcb, const void *v, ULONG n) {
    if (pcb) *pcb = n;
    if (!out) return pcb ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
    if (cbOut < n) return STATUS_BUFFER_TOO_SMALL;
    memcpy(out, v, n); return STATUS_SUCCESS;
}
NTSTATUS w64_BCryptGetProperty(void *h, const WCHAR *prop, uint8_t *out, ULONG cbOut, ULONG *pcb, ULONG flags) {
    (void)flags;
    AlgH *a = alg_of(h); KeyH *k = a ? NULL : key_of(h);
    if (!a && !k) return STATUS_INVALID_HANDLE;
    if (!prop) return STATUS_INVALID_PARAMETER;
    if (a && a->kind == RNG_ALG) return STATUS_NOT_SUPPORTED;
    int mode = a ? a->mode : k->mode;
    if (weq(prop, "ObjectLength")) { ULONG v = 0x290; return put(out, cbOut, pcb, &v, 4); }   /* a plausible key-object size; our key lives in the handle */
    if (weq(prop, "BlockLength")) { ULONG v = 16; return put(out, cbOut, pcb, &v, 4); }
    if (weq(prop, "KeyLength") && k) { ULONG v = (ULONG)k->keylen * 8; return put(out, cbOut, pcb, &v, 4); }
    if (weq(prop, "KeyLengths")) { ULONG v[3] = { 128, 256, 64 }; return put(out, cbOut, pcb, v, 12); }
    if (weq(prop, "AuthTagLength")) {
        if (mode != MODE_GCM) return STATUS_NOT_SUPPORTED;
        ULONG v[3] = { 12, 16, 1 }; return put(out, cbOut, pcb, v, 12);
    }
    if (weq(prop, "ChainingMode")) {
        const char *s = mode == MODE_GCM ? "ChainingModeGCM" : mode == MODE_ECB ? "ChainingModeECB" : "ChainingModeCBC";
        WCHAR w[20]; ULONG n = 0; for (; s[n]; n++) w[n] = (WCHAR)s[n]; w[n++] = 0;
        return put(out, cbOut, pcb, w, n * 2);
    }
    if (weq(prop, "AlgorithmName")) { WCHAR w[4] = { 'A', 'E', 'S', 0 }; return put(out, cbOut, pcb, w, 8); }
    wlog("GetProperty not supported", prop);
    return STATUS_NOT_SUPPORTED;
}
static NTSTATUS make_key(AlgH *a, void **phKey, const uint8_t *secret, ULONG cb) {
    if (!phKey || !secret) return STATUS_INVALID_PARAMETER;
    if (cb != 16 && cb != 24 && cb != 32) return STATUS_INVALID_PARAMETER;
    KeyH *k = obj_alloc(sizeof *k); if (!k) return STATUS_NO_MEMORY;
    k->magic = KEY_MAGIC; k->mode = a->mode; k->keylen = (int)cb; memcpy(k->key, secret, cb);
    aes_init(&k->aes, secret, (int)cb);
    uint8_t zero[16] = {0}, H[16]; aes_enc(&k->aes, zero, H); ghash_init(&k->gh, H);
    if (!live_add(k)) { obj_free(k, sizeof *k); return STATUS_NO_MEMORY; }
    *phKey = k;
    return STATUS_SUCCESS;
}
NTSTATUS w64_BCryptGenerateSymmetricKey(void *hAlg, void **phKey, uint8_t *keyObj, ULONG cbKeyObj,
                                        const uint8_t *secret, ULONG cbSecret, ULONG flags) {
    (void)keyObj; (void)cbKeyObj; (void)flags;
    AlgH *a = alg_of(hAlg); if (!a || a->kind != 1) return STATUS_INVALID_HANDLE;
    return make_key(a, phKey, secret, cbSecret);
}
NTSTATUS w64_BCryptImportKey(void *hAlg, void *hImp, const WCHAR *blobType, void **phKey, uint8_t *keyObj,
                             ULONG cbKeyObj, const uint8_t *in, ULONG cbIn, ULONG flags) {
    (void)keyObj; (void)cbKeyObj; (void)flags;
    AlgH *a = alg_of(hAlg); if (!a || a->kind != 1) return STATUS_INVALID_HANDLE;
    if (hImp) { w64_log("bcrypt: ImportKey with a wrapping key not supported"); return STATUS_NOT_SUPPORTED; }
    if (!blobType || !in) return STATUS_INVALID_PARAMETER;
    if (weq(blobType, "KeyDataBlob") || weq(blobType, "OpaqueKeyBlob")) {
        if (cbIn < 12) return STATUS_INVALID_PARAMETER;
        ULONG magic, ver, n; memcpy(&magic, in, 4); memcpy(&ver, in + 4, 4); memcpy(&n, in + 8, 4);
        if (magic != BCRYPT_KEY_DATA_BLOB_MAGIC || ver != BCRYPT_KEY_DATA_BLOB_VERSION1 || 12 + (uint64_t)n > cbIn)
            return STATUS_INVALID_PARAMETER;
        return make_key(a, phKey, in + 12, n);
    }
    wlog("ImportKey blob type not supported", blobType);
    return STATUS_NOT_SUPPORTED;
}
NTSTATUS w64_BCryptExportKey(void *hKey, void *hExp, const WCHAR *blobType, uint8_t *out, ULONG cbOut, ULONG *pcb, ULONG flags) {
    (void)flags;
    KeyH *k = key_of(hKey); if (!k) return STATUS_INVALID_HANDLE;
    if (hExp) { w64_log("bcrypt: ExportKey with a wrapping key not supported"); return STATUS_NOT_SUPPORTED; }
    if (!blobType || !pcb) return STATUS_INVALID_PARAMETER;
    if (!weq(blobType, "KeyDataBlob") && !weq(blobType, "OpaqueKeyBlob")) { wlog("ExportKey blob type not supported", blobType); return STATUS_NOT_SUPPORTED; }
    ULONG n = 12 + (ULONG)k->keylen;
    *pcb = n;
    if (!out) return STATUS_SUCCESS;
    if (cbOut < n) return STATUS_BUFFER_TOO_SMALL;
    ULONG hdr[3] = { BCRYPT_KEY_DATA_BLOB_MAGIC, BCRYPT_KEY_DATA_BLOB_VERSION1, (ULONG)k->keylen };
    memcpy(out, hdr, 12); memcpy(out + 12, k->key, (size_t)k->keylen);
    return STATUS_SUCCESS;
}
NTSTATUS w64_BCryptDestroyKey(void *hKey) {
    KeyH *k = key_of(hKey); if (!k) return STATUS_INVALID_HANDLE;
    live_find(k, 1); k->magic = 0; obj_free(k, sizeof *k); return STATUS_SUCCESS;
}

/* GCM counter mode on n bytes; ctr is the current counter block (incremented before each use). */
static void gcm_inc32(uint8_t c[16]) { for (int i = 15; i >= 12; i--) if (++c[i]) break; }
static void gctr(const Aes *a, uint8_t ctr[16], const uint8_t *in, uint8_t *out, size_t n) {
    uint8_t ks[16];
    while (n) {
        gcm_inc32(ctr); aes_enc(a, ctr, ks);
        size_t k = n < 16 ? n : 16;
        for (size_t i = 0; i < k; i++) out[i] = in[i] ^ ks[i];
        in += k; out += k; n -= k;
    }
}
static void gcm_j0(const KeyH *k, const uint8_t *iv, ULONG n, uint8_t J0[16]) {
    memset(J0, 0, 16);
    if (n == 12) { memcpy(J0, iv, 12); J0[15] = 1; return; }
    ghash_update(&k->gh, J0, iv, n);
    uint8_t L[16] = {0}; pbe64(L + 8, (uint64_t)n * 8);
    for (int i = 0; i < 16; i++) J0[i] ^= L[i];
    ghash_mul(&k->gh, J0);
}
static void gcm_tag(const KeyH *k, uint8_t Y[16], uint64_t alen, uint64_t clen, const uint8_t J0[16], uint8_t T[16]) {
    uint8_t L[16]; pbe64(L, alen * 8); pbe64(L + 8, clen * 8);
    for (int i = 0; i < 16; i++) Y[i] ^= L[i];
    ghash_mul(&k->gh, Y);
    aes_enc(&k->aes, J0, T);
    for (int i = 0; i < 16; i++) T[i] ^= Y[i];
}

static NTSTATUS gcm(KeyH *k, int enc, const uint8_t *in, ULONG cbIn, AUTH_INFO *ai, uint8_t *out, ULONG cbOut, ULONG *pcb) {
    if (!ai || ai->cbSize < sizeof(AUTH_INFO) || ai->dwInfoVersion != 1) return STATUS_INVALID_PARAMETER;
    if (!ai->pbNonce || ai->cbNonce == 0) return STATUS_INVALID_PARAMETER;
    if (!ai->pbTag || ai->cbTag < 12 || ai->cbTag > 16) return STATUS_INVALID_PARAMETER;
    if (ai->cbAuthData && !ai->pbAuthData) return STATUS_INVALID_PARAMETER;
    if (pcb) *pcb = cbIn;
    if (!out) return pcb ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
    if (cbOut < cbIn) return STATUS_BUFFER_TOO_SMALL;
    int chaining = (ai->dwFlags & BCRYPT_AUTH_MODE_CHAIN_CALLS_FLAG) != 0;
    if (chaining && cbIn % 16) return STATUS_INVALID_BUFFER_SIZE;   /* only the last call may be a partial block */
    if (!k->chain) {                                    /* the first (or only) call of a message */
        gcm_j0(k, ai->pbNonce, ai->cbNonce, k->J0);
        memcpy(k->ctr, k->J0, 16); memset(k->Y, 0, 16);
        k->alen = ai->cbAuthData; k->clen = 0;
        ghash_update(&k->gh, k->Y, ai->pbAuthData, ai->cbAuthData);   /* AAD goes in with the first call */
        if (chaining) { k->chain = 1; k->chain_ctx = ai->pbMacContext; ai->dwFlags |= BCRYPT_AUTH_MODE_IN_PROGRESS_FLAG; }
    }
    if (enc) { gctr(&k->aes, k->ctr, in, out, cbIn); ghash_update(&k->gh, k->Y, out, cbIn); }
    else     { ghash_update(&k->gh, k->Y, in, cbIn); gctr(&k->aes, k->ctr, in, out, cbIn); }
    k->clen += cbIn;
    if (chaining) return STATUS_SUCCESS;                /* tag comes with the call that drops the flag */
    k->chain = 0;
    ai->dwFlags &= ~BCRYPT_AUTH_MODE_IN_PROGRESS_FLAG;
    uint8_t T[16]; gcm_tag(k, k->Y, k->alen, k->clen, k->J0, T);
    if (enc) { memcpy(ai->pbTag, T, ai->cbTag); return STATUS_SUCCESS; }
    uint8_t d = 0; for (ULONG i = 0; i < ai->cbTag; i++) d |= T[i] ^ ai->pbTag[i];
    if (d) { memset(out, 0, cbIn); return STATUS_AUTH_TAG_MISMATCH; }
    return STATUS_SUCCESS;
}

static NTSTATUS block_mode(KeyH *k, int enc, const uint8_t *in, ULONG cbIn, uint8_t *iv, ULONG cbIV,
                           uint8_t *out, ULONG cbOut, ULONG *pcb, ULONG flags) {
    int pad = (flags & BCRYPT_BLOCK_PADDING) != 0;
    if (k->mode == MODE_CBC && iv && cbIV != 16) return STATUS_INVALID_PARAMETER;
    if (k->mode == MODE_CBC && !iv) return STATUS_INVALID_PARAMETER;
    ULONG need;
    if (enc) need = pad ? (cbIn / 16 + 1) * 16 : cbIn;
    else need = cbIn;
    if (!pad && cbIn % 16) return STATUS_INVALID_BUFFER_SIZE;
    if (!enc && cbIn % 16) return STATUS_INVALID_BUFFER_SIZE;
    if (pcb) *pcb = need;
    if (!out) return pcb ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
    if (enc && cbOut < need) return STATUS_BUFFER_TOO_SMALL;
    if (!enc && !pad && cbOut < cbIn) return STATUS_BUFFER_TOO_SMALL;   /* padded decrypt checks after unpadding */
    uint8_t blk[16], prev[16];
    if (iv) memcpy(prev, iv, 16);
    if (enc) {
        ULONG full = cbIn / 16 * 16, o = 0;
        for (ULONG i = 0; i < need; i += 16) {
            if (i < full) memcpy(blk, in + i, 16);
            else { ULONG r = cbIn - full; memcpy(blk, in + full, r); memset(blk + r, (int)(16 - r), 16 - r); }
            if (k->mode == MODE_CBC) for (int j = 0; j < 16; j++) blk[j] ^= prev[j];
            aes_enc(&k->aes, blk, out + o);
            if (k->mode == MODE_CBC) memcpy(prev, out + o, 16);
            o += 16;
        }
    } else {
        uint8_t *tmp = pad ? malloc(cbIn ? cbIn : 1) : out;
        if (!tmp) return STATUS_NO_MEMORY;
        for (ULONG i = 0; i < cbIn; i += 16) {
            uint8_t c[16]; memcpy(c, in + i, 16);
            aes_dec(&k->aes, c, tmp + i);
            if (k->mode == MODE_CBC) { for (int j = 0; j < 16; j++) tmp[i + j] ^= prev[j]; memcpy(prev, c, 16); }
        }
        if (pad) {
            uint8_t p = cbIn ? tmp[cbIn - 1] : 0;
            int ok = cbIn >= 16 && p >= 1 && p <= 16;
            for (int j = 1; ok && j <= p; j++) ok = tmp[cbIn - j] == p;
            if (!ok) { free(tmp); return STATUS_DATA_ERROR; }
            need = cbIn - p;
            if (pcb) *pcb = need;
            if (cbOut < need) { free(tmp); return STATUS_BUFFER_TOO_SMALL; }
            memcpy(out, tmp, need); free(tmp);
        }
    }
    if (iv && k->mode == MODE_CBC) memcpy(iv, prev, 16);   /* Windows updates the IV buffer in place */
    return STATUS_SUCCESS;
}

NTSTATUS w64_BCryptEncrypt(void *hKey, const uint8_t *in, ULONG cbIn, void *padInfo, uint8_t *iv, ULONG cbIV,
                           uint8_t *out, ULONG cbOut, ULONG *pcb, ULONG flags) {
    KeyH *k = key_of(hKey); if (!k) return STATUS_INVALID_HANDLE;
    if (cbIn && !in) return STATUS_INVALID_PARAMETER;
    if (k->mode == MODE_GCM) return gcm(k, 1, in, cbIn, padInfo, out, cbOut, pcb);
    return block_mode(k, 1, in, cbIn, iv, cbIV, out, cbOut, pcb, flags);
}
NTSTATUS w64_BCryptDecrypt(void *hKey, const uint8_t *in, ULONG cbIn, void *padInfo, uint8_t *iv, ULONG cbIV,
                           uint8_t *out, ULONG cbOut, ULONG *pcb, ULONG flags) {
    KeyH *k = key_of(hKey); if (!k) return STATUS_INVALID_HANDLE;
    if (cbIn && !in) return STATUS_INVALID_PARAMETER;
    if (k->mode == MODE_GCM) return gcm(k, 0, in, cbIn, padInfo, out, cbOut, pcb);
    return block_mode(k, 0, in, cbIn, iv, cbIV, out, cbOut, pcb, flags);
}

NTSTATUS w64_BCryptGenRandom(void *hAlg, uint8_t *buf, ULONG cb, ULONG flags) {
    if (!(flags & BCRYPT_USE_SYSTEM_PREFERRED_RNG)) {
        AlgH *a = alg_of(hAlg); if (!a) return STATUS_INVALID_HANDLE;
    } else if (hAlg) return STATUS_INVALID_PARAMETER;   /* Windows: the flag needs a NULL handle */
    if (cb && !buf) return STATUS_INVALID_PARAMETER;
    /* 0.1.140: the kernel writes into the game's buffer; page-file memory must be writable for it (core/virt.c) */
    int rt64_pf_pin(void *, size_t, int); void rt64_pf_unpin(void *, size_t);
    int pinned = rt64_pf_pin(buf, cb, 1);
    size_t got = 0;
    while (got < cb) {
        ssize_t r = getrandom(buf + got, cb - got, 0);
        if (r < 0) { if (errno == EINTR) continue; break; }
        got += (size_t)r;
    }
    if (got < cb) {                                       /* old kernels: /dev/urandom */
        int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        while (fd >= 0 && got < cb) { ssize_t r = read(fd, buf + got, cb - got); if (r <= 0) break; got += (size_t)r; }
        if (fd >= 0) close(fd);
    }
    if (pinned) rt64_pf_unpin(buf, cb);
    return got == cb ? STATUS_SUCCESS : STATUS_NOT_SUPPORTED;
}

const W64Shim w64_bcrypt_shims[] = {
    W64_SHIM("bcrypt.dll", BCryptOpenAlgorithmProvider), W64_SHIM("bcrypt.dll", BCryptCloseAlgorithmProvider),
    W64_SHIM("bcrypt.dll", BCryptSetProperty),          W64_SHIM("bcrypt.dll", BCryptGetProperty),
    W64_SHIM("bcrypt.dll", BCryptGenerateSymmetricKey), W64_SHIM("bcrypt.dll", BCryptImportKey),
    W64_SHIM("bcrypt.dll", BCryptExportKey),            W64_SHIM("bcrypt.dll", BCryptDestroyKey),
    W64_SHIM("bcrypt.dll", BCryptEncrypt),              W64_SHIM("bcrypt.dll", BCryptDecrypt),
    W64_SHIM("bcrypt.dll", BCryptGenRandom),
    { NULL, NULL, NULL }
};

extern void rt64_register_shims(const W64Shim *table, int prio) __attribute__((weak));
static void __attribute__((constructor)) bcrypt_register(void) {
    if (rt64_register_shims) rt64_register_shims(w64_bcrypt_shims, 20 /* RT64_PRIO_REAL */);
}
