/* Host test for runtime/win64/bcrypt.c.
 *   cc -O2 -D_GNU_SOURCE -I runtime/win64 runtime/win64/test/bcrypt_test.c runtime/win64/bcrypt.c -lpthread -o bcrypt_test
 *   ./bcrypt_test [vectors.txt]
 * Checks FIPS-197 AES blocks, NIST GCM test cases (McGrew-Viega 1-6, 13, 16),
 * the Windows API behaviour (size queries, short buffers, tag mismatch,
 * handles, chaining, key blobs, RNG), and, given a vectors file made by
 * Python's cryptography (gcm / cbcpad / ecbpad lines), every vector in it. */
#include "win64_shim.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <time.h>

typedef int32_t NTSTATUS; typedef uint32_t ULONG;
typedef struct {
    ULONG cbSize, dwInfoVersion; uint8_t *pbNonce; ULONG cbNonce; uint8_t *pbAuthData; ULONG cbAuthData;
    uint8_t *pbTag; ULONG cbTag; uint8_t *pbMacContext; ULONG cbMacContext; ULONG cbAAD; uint64_t cbData; ULONG dwFlags;
} AUTH_INFO;
NTSTATUS w64_BCryptOpenAlgorithmProvider(void **, const WCHAR *, const WCHAR *, ULONG);
NTSTATUS w64_BCryptCloseAlgorithmProvider(void *, ULONG);
NTSTATUS w64_BCryptSetProperty(void *, const WCHAR *, const uint8_t *, ULONG, ULONG);
NTSTATUS w64_BCryptGetProperty(void *, const WCHAR *, uint8_t *, ULONG, ULONG *, ULONG);
NTSTATUS w64_BCryptGenerateSymmetricKey(void *, void **, uint8_t *, ULONG, const uint8_t *, ULONG, ULONG);
NTSTATUS w64_BCryptImportKey(void *, void *, const WCHAR *, void **, uint8_t *, ULONG, const uint8_t *, ULONG, ULONG);
NTSTATUS w64_BCryptExportKey(void *, void *, const WCHAR *, uint8_t *, ULONG, ULONG *, ULONG);
NTSTATUS w64_BCryptDestroyKey(void *);
NTSTATUS w64_BCryptEncrypt(void *, const uint8_t *, ULONG, void *, uint8_t *, ULONG, uint8_t *, ULONG, ULONG *, ULONG);
NTSTATUS w64_BCryptDecrypt(void *, const uint8_t *, ULONG, void *, uint8_t *, ULONG, uint8_t *, ULONG, ULONG *, ULONG);
NTSTATUS w64_BCryptGenRandom(void *, uint8_t *, ULONG, ULONG);
void w64_log(const char *f, ...) { va_list a; va_start(a, f); fputs("  [log] ", stdout); vprintf(f, a); va_end(a); putchar('\n'); }
void w64_set_last_error(DWORD e) { (void)e; }

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)
static const WCHAR *W(const char *s) {          /* small ring of wide strings */
    static WCHAR ring[8][64]; static int n; WCHAR *w = ring[n++ & 7]; int i = 0;
    for (; s[i]; i++) w[i] = (WCHAR)s[i]; w[i] = 0; return w;
}
static size_t unhex(const char *h, uint8_t *out) {
    if (!strcmp(h, "-")) return 0;
    size_t n = strlen(h) / 2;
    for (size_t i = 0; i < n; i++) { unsigned v; sscanf(h + 2 * i, "%2x", &v); out[i] = (uint8_t)v; }
    return n;
}
static void *alg(const char *mode) {
    void *a = NULL;
    CHECK(w64_BCryptOpenAlgorithmProvider(&a, W("AES"), NULL, 0) == 0);
    const WCHAR *m = W(mode);
    ULONG cb = 0; while (m[cb]) cb++;
    CHECK(w64_BCryptSetProperty(a, W("ChainingMode"), (const uint8_t *)m, (cb + 1) * 2, 0) == 0);
    return a;
}
static void *key(void *a, const uint8_t *k, ULONG n) { void *h = NULL; CHECK(w64_BCryptGenerateSymmetricKey(a, &h, NULL, 0, k, n, 0) == 0); return h; }
static void ai_init(AUTH_INFO *ai, uint8_t *iv, ULONG ivn, uint8_t *aad, ULONG an, uint8_t *tag, ULONG tn) {
    memset(ai, 0, sizeof *ai); ai->cbSize = sizeof *ai; ai->dwInfoVersion = 1;
    ai->pbNonce = iv; ai->cbNonce = ivn; ai->pbAuthData = an ? aad : NULL; ai->cbAuthData = an; ai->pbTag = tag; ai->cbTag = tn;
}

/* one GCM vector both ways; returns 1 when it matches */
static int gcm_vec(const uint8_t *k, ULONG kn, uint8_t *iv, ULONG ivn, uint8_t *aad, ULONG an,
                   const uint8_t *pt, ULONG pn, const uint8_t *ct, const uint8_t *tag, ULONG tn) {
    void *a = alg("ChainingModeGCM"), *h = key(a, k, kn);
    uint8_t *out = malloc(pn + 1), *back = malloc(pn + 1), t[16]; ULONG r = 0; AUTH_INFO ai; int ok = 1;
    ai_init(&ai, iv, ivn, aad, an, t, tn);
    ok &= w64_BCryptEncrypt(h, pt, pn, &ai, NULL, 0, out, pn, &r, 0) == 0 && r == pn;
    ok &= !memcmp(out, ct, pn) && !memcmp(t, tag, tn);
    ai_init(&ai, iv, ivn, aad, an, (uint8_t *)tag, tn);
    ok &= w64_BCryptDecrypt(h, ct, pn, &ai, NULL, 0, back, pn, &r, 0) == 0 && !memcmp(back, pt, pn);
    w64_BCryptDestroyKey(h); w64_BCryptCloseAlgorithmProvider(a, 0); free(out); free(back);
    return ok;
}

int main(int argc, char **argv) {
    uint8_t k[32], iv[128], aad[256], pt[8192], ct[8192], tag[16], out[8192];
    ULONG r;

    /* ---- FIPS-197 appendix C (ECB, one block) */
    {
        const char *K[3] = { "000102030405060708090a0b0c0d0e0f", "000102030405060708090a0b0c0d0e0f1011121314151617",
                             "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f" };
        const char *C[3] = { "69c4e0d86a7b0430d8cdb78070b4c55a", "dda97ca4864cdfe06eaf70a0ec0d7191", "8ea2b7ca516745bfeafc49904b496089" };
        for (int i = 0; i < 3; i++) {
            ULONG kn = (ULONG)unhex(K[i], k); unhex("00112233445566778899aabbccddeeff", pt); unhex(C[i], ct);
            void *a = alg("ChainingModeECB"), *h = key(a, k, kn);
            CHECK(w64_BCryptEncrypt(h, pt, 16, NULL, NULL, 0, out, 16, &r, 0) == 0 && r == 16 && !memcmp(out, ct, 16));
            CHECK(w64_BCryptDecrypt(h, ct, 16, NULL, NULL, 0, out, 16, &r, 0) == 0 && !memcmp(out, pt, 16));
            w64_BCryptDestroyKey(h); w64_BCryptCloseAlgorithmProvider(a, 0);
        }
    }
    /* ---- NIST GCM (McGrew & Viega test cases) */
    {
        const char *P3 = "d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a721c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b391aafd255";
        const char *A4 = "feedfacedeadbeeffeedfacedeadbeefabaddad2";
        struct { const char *k, *iv, *a, *p, *c, *t; int ptrunc; } T[] = {
            { "00000000000000000000000000000000", "000000000000000000000000", "-", "-", "-", "58e2fccefa7e3061367f1d57a4e7455a", 0 },
            { "00000000000000000000000000000000", "000000000000000000000000", "-", "00000000000000000000000000000000",
              "0388dace60b6a392f328c2b971b2fe78", "ab6e47d42cec13bdf53a67b21257bddf", 0 },
            { "feffe9928665731c6d6a8f9467308308", "cafebabefacedbaddecaf888", "-", P3,
              "42831ec2217774244b7221b784d0d49ce3aa212f2c02a4e035c17e2329aca12e21d514b25466931c7d8f6a5aac84aa051ba30b396a0aac973d58e091473f5985",
              "4d5c2af327cd64a62cf35abd2ba6fab4", 0 },
            { "feffe9928665731c6d6a8f9467308308", "cafebabefacedbaddecaf888", A4, P3,
              "42831ec2217774244b7221b784d0d49ce3aa212f2c02a4e035c17e2329aca12e21d514b25466931c7d8f6a5aac84aa051ba30b396a0aac973d58e091",
              "5bc94fbc3221a5db94fae95ae7121a47", 4 },
            { "feffe9928665731c6d6a8f9467308308", "cafebabefacedbad", A4, P3,
              "61353b4c2806934a777ff51fa22a4755699b2a714fcdc6f83766e5f97b6c742373806900e49f24b22b097544d4896b424989b5e1ebac0f07c23f4598",
              "3612d2e79e3b0785561be14aaca2fccb", 4 },
            { "feffe9928665731c6d6a8f9467308308",
              "9313225df88406e555909c5aff5269aa6a7a9538534f7da1e4c303d2a318a728c3c0c95156809539fcf0e2429a6b525416aedbf5a0de6a57a637b39b", A4, P3,
              "8ce24998625615b603a033aca13fb894be9112a5c3a211a8ba262a3cca7e2ca701e4a9a4fba43c90ccdcb281d48c7c6fd62875d2aca417034c34aee5",
              "619cc5aefffe0bfa462af43c1699d050", 4 },
            { "0000000000000000000000000000000000000000000000000000000000000000", "000000000000000000000000", "-", "-", "-",
              "530f8afbc74536b9a963b4f1c4cb738b", 0 },
            { "feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308", "cafebabefacedbaddecaf888", A4, P3,
              "522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa8cb08e48590dbb3da7b08b1056828838c5f61e6393ba7a0abcc9f662",
              "76fc6ece0f4e1768cddf8853bb2d551b", 4 },
        };
        int names[] = { 1, 2, 3, 4, 5, 6, 13, 16 };
        for (unsigned i = 0; i < sizeof T / sizeof *T; i++) {
            ULONG kn = (ULONG)unhex(T[i].k, k), ivn = (ULONG)unhex(T[i].iv, iv), an = (ULONG)unhex(T[i].a, aad);
            ULONG pn = (ULONG)unhex(T[i].p, pt) - (ULONG)T[i].ptrunc; unhex(T[i].c, ct); unhex(T[i].t, tag);
            int ok = gcm_vec(k, kn, iv, ivn, aad, an, pt, pn, ct, tag, 16);
            checks++; if (!ok) { fails++; printf("FAIL NIST GCM test case %d\n", names[i]); }
        }
    }
    /* ---- API behaviour */
    {
        void *a = NULL, *h = NULL;
        CHECK(w64_BCryptOpenAlgorithmProvider(&a, W("DES"), NULL, 0) == (NTSTATUS)0xC0000225);       /* STATUS_NOT_FOUND */
        a = alg("ChainingModeGCM");
        ULONG v = 0, cb = 0;
        CHECK(w64_BCryptGetProperty(a, W("ObjectLength"), (uint8_t *)&v, 4, &cb, 0) == 0 && cb == 4 && v > 0);
        CHECK(w64_BCryptGetProperty(a, W("BlockLength"), (uint8_t *)&v, 4, &cb, 0) == 0 && v == 16);
        CHECK(w64_BCryptGetProperty(a, W("BlockLength"), (uint8_t *)&v, 2, &cb, 0) == (NTSTATUS)0xC0000023 && cb == 4);
        ULONG tl[3]; CHECK(w64_BCryptGetProperty(a, W("AuthTagLength"), (uint8_t *)tl, 12, &cb, 0) == 0 && tl[0] == 12 && tl[1] == 16);
        WCHAR m[32]; CHECK(w64_BCryptGetProperty(a, W("ChainingMode"), (uint8_t *)m, sizeof m, &cb, 0) == 0 && m[12] == 'G' && cb == 32);
        CHECK(w64_BCryptSetProperty(a, W("ChainingMode"), (const uint8_t *)W("ChainingModeXTS"), 32, 0) == (NTSTATUS)0xC00000BB);
        memset(k, 7, 32);
        CHECK(w64_BCryptGenerateSymmetricKey(a, &h, NULL, 0, k, 15, 0) == (NTSTATUS)0xC000000D);      /* bad key length */
        h = key(a, k, 32);
        AUTH_INFO ai; memset(iv, 1, 12); memset(pt, 0x5a, 100);
        ai_init(&ai, iv, 12, NULL, 0, tag, 16);
        CHECK(w64_BCryptEncrypt(h, pt, 100, &ai, NULL, 0, NULL, 0, &r, 0) == 0 && r == 100);       /* size query */
        CHECK(w64_BCryptEncrypt(h, pt, 100, &ai, NULL, 0, out, 99, &r, 0) == (NTSTATUS)0xC0000023);
        CHECK(w64_BCryptEncrypt(h, pt, 100, &ai, NULL, 0, out, 100, &r, 0) == 0);
        memcpy(ct, out, 100);
        uint8_t badtag[16]; memcpy(badtag, tag, 16); badtag[3] ^= 1;
        ai_init(&ai, iv, 12, NULL, 0, badtag, 16);
        CHECK(w64_BCryptDecrypt(h, ct, 100, &ai, NULL, 0, out, 100, &r, 0) == (NTSTATUS)0xC000A002);   /* STATUS_AUTH_TAG_MISMATCH */
        CHECK(out[0] == 0 && out[99] == 0);                                                         /* no plaintext on mismatch */
        ai_init(&ai, iv, 12, NULL, 0, tag, 11);
        CHECK(w64_BCryptEncrypt(h, pt, 100, &ai, NULL, 0, out, 100, &r, 0) == (NTSTATUS)0xC000000D);  /* tag < 12 */
        CHECK(w64_BCryptEncrypt(h, pt, 100, NULL, NULL, 0, out, 100, &r, 0) == (NTSTATUS)0xC000000D);  /* GCM needs the info */
        /* chained calls give the same result as one call */
        uint8_t big[4096], c1[4096], c2[4096], t1[16], t2[16];
        for (int i = 0; i < 4096; i++) big[i] = (uint8_t)(i * 7);
        memset(aad, 3, 20);
        ai_init(&ai, iv, 12, aad, 20, t1, 16);
        CHECK(w64_BCryptEncrypt(h, big, 4000, &ai, NULL, 0, c1, 4000, &r, 0) == 0);
        uint8_t macctx[16];
        ai_init(&ai, iv, 12, aad, 20, t2, 16); ai.pbMacContext = macctx; ai.cbMacContext = 16;
        ai.dwFlags = 1;                                                                            /* CHAIN_CALLS */
        CHECK(w64_BCryptEncrypt(h, big, 1024, &ai, NULL, 0, c2, 1024, &r, 0) == 0 && (ai.dwFlags & 2));
        CHECK(w64_BCryptEncrypt(h, big + 1024, 17, &ai, NULL, 0, c2 + 1024, 17, &r, 0) == (NTSTATUS)0xC0000206);  /* partial block mid-chain */
        CHECK(w64_BCryptEncrypt(h, big + 1024, 2048, &ai, NULL, 0, c2 + 1024, 2048, &r, 0) == 0);
        ai.dwFlags &= ~1u;
        CHECK(w64_BCryptEncrypt(h, big + 3072, 928, &ai, NULL, 0, c2 + 3072, 928, &r, 0) == 0);
        CHECK(!memcmp(c1, c2, 4000) && !memcmp(t1, t2, 16) && !(ai.dwFlags & 2));
        /* chained decrypt with the tag checked at the end */
        ai_init(&ai, iv, 12, aad, 20, t1, 16); ai.dwFlags = 1;
        CHECK(w64_BCryptDecrypt(h, c1, 2048, &ai, NULL, 0, c2, 2048, &r, 0) == 0);
        ai.dwFlags = 0;
        CHECK(w64_BCryptDecrypt(h, c1 + 2048, 1952, &ai, NULL, 0, c2 + 2048, 1952, &r, 0) == 0 && !memcmp(c2, big, 4000));
        /* key blobs round trip */
        uint8_t blob[64]; ULONG bn = 0;
        CHECK(w64_BCryptExportKey(h, NULL, W("KeyDataBlob"), NULL, 0, &bn, 0) == 0 && bn == 44);
        CHECK(w64_BCryptExportKey(h, NULL, W("KeyDataBlob"), blob, 10, &bn, 0) == (NTSTATUS)0xC0000023);
        CHECK(w64_BCryptExportKey(h, NULL, W("KeyDataBlob"), blob, sizeof blob, &bn, 0) == 0 && !memcmp(blob, "KDBM", 4));
        void *h2 = NULL;
        CHECK(w64_BCryptImportKey(a, NULL, W("KeyDataBlob"), &h2, NULL, 0, blob, bn, 0) == 0);
        ai_init(&ai, iv, 12, aad, 20, t2, 16);
        CHECK(w64_BCryptEncrypt(h2, big, 4000, &ai, NULL, 0, c2, 4000, &r, 0) == 0 && !memcmp(c1, c2, 4000) && !memcmp(t1, t2, 16));
        blob[0] ^= 1;
        CHECK(w64_BCryptImportKey(a, NULL, W("KeyDataBlob"), &h2, NULL, 0, blob, bn, 0) == (NTSTATUS)0xC000000D);
        /* handles */
        CHECK(w64_BCryptDestroyKey(h) == 0);
        CHECK(w64_BCryptEncrypt(h, pt, 16, &ai, NULL, 0, out, 16, &r, 0) == (NTSTATUS)0xC0000008);    /* destroyed key */
        CHECK(w64_BCryptDestroyKey(a) == (NTSTATUS)0xC0000008);                                       /* not a key */
        CHECK(w64_BCryptCloseAlgorithmProvider(a, 0) == 0);
        /* RNG */
        uint8_t r1[64] = {0}, r2[64] = {0};
        CHECK(w64_BCryptGenRandom(NULL, r1, 64, 2) == 0);
        CHECK(w64_BCryptGenRandom(NULL, r2, 64, 2) == 0 && memcmp(r1, r2, 64));
        CHECK(w64_BCryptGenRandom(NULL, r1, 64, 0) == (NTSTATUS)0xC0000008);                          /* no handle, no flag */
        void *rng = NULL;
        CHECK(w64_BCryptOpenAlgorithmProvider(&rng, W("RNG"), NULL, 0) == 0 && w64_BCryptGenRandom(rng, r1, 64, 0) == 0);
        w64_BCryptCloseAlgorithmProvider(rng, 0);
    }
    /* ---- Python cryptography cross-check */
    int nv = 0, nvbad = 0;
    if (argc > 1) {
        FILE *f = fopen(argv[1], "r");
        static char line[40000], f1[16], f2[200], f3[400], f4[600], f5[20000], f6[20000], f7[64];
        while (f && fgets(line, sizeof line, f)) {
            int n = sscanf(line, "%15s %199s %399s %599s %19999s %19999s %63s", f1, f2, f3, f4, f5, f6, f7);
            int ok;
            if (!strcmp(f1, "gcm") && n == 7) {
                ULONG kn = (ULONG)unhex(f2, k), ivn = (ULONG)unhex(f3, iv), an = (ULONG)unhex(f4, aad);
                ULONG pn = (ULONG)unhex(f5, pt); unhex(f6, ct); ULONG tn = (ULONG)unhex(f7, tag);
                ok = gcm_vec(k, kn, iv, ivn, aad, an, pt, pn, ct, tag, tn);
            } else if ((!strcmp(f1, "cbcpad") || !strcmp(f1, "ecbpad")) && n == 5) {
                int cbc = f1[0] == 'c';
                ULONG kn = (ULONG)unhex(f2, k); unhex(f3, iv); ULONG pn = (ULONG)unhex(f4, pt), cn = (ULONG)unhex(f5, ct);
                void *a = alg(cbc ? "ChainingModeCBC" : "ChainingModeECB"), *h = key(a, k, kn);
                uint8_t ivc[16]; memcpy(ivc, iv, 16);
                ok = w64_BCryptEncrypt(h, pt, pn, NULL, cbc ? ivc : NULL, cbc ? 16 : 0, out, sizeof out, &r, 1) == 0 && r == cn && !memcmp(out, ct, cn);
                memcpy(ivc, iv, 16);
                ok &= w64_BCryptDecrypt(h, ct, cn, NULL, cbc ? ivc : NULL, cbc ? 16 : 0, out, sizeof out, &r, 1) == 0 && r == pn && !memcmp(out, pt, pn);
                w64_BCryptDestroyKey(h); w64_BCryptCloseAlgorithmProvider(a, 0);
            } else continue;
            nv++; checks++;
            if (!ok) { nvbad++; fails++; if (nvbad < 5) printf("FAIL vector: %.80s\n", line); }
        }
        if (f) fclose(f);
        printf("python vectors: %d checked, %d failed\n", nv, nvbad);
    }
    /* ---- speed (GHASH + CTR), for the log */
    {
        static uint8_t buf[1 << 22]; void *a = alg("ChainingModeGCM"), *h = key(a, k, 32); AUTH_INFO ai;
        ai_init(&ai, iv, 12, NULL, 0, tag, 16);
        struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
        w64_BCryptEncrypt(h, buf, sizeof buf, &ai, NULL, 0, buf, sizeof buf, &r, 0);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double s = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
        printf("AES-256-GCM: %.0f MB/s on this host\n", 4.0 / s);
        w64_BCryptDestroyKey(h); w64_BCryptCloseAlgorithmProvider(a, 0);
    }
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
