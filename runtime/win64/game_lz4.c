/* LZ4 block decoder for the recompiled game. lift64.py replaces the game's own
 * LZ4_decompress_safe (0x141BC5170, the asset streamer's hottest function) with a call
 * to rt64_lz4_decompress_safe. Same contract as the reference decoder:
 *   returns the number of bytes written to dst, or a negative value for bad input;
 *   never reads past src + srcSize or writes past dst + dstCap.
 * The fast path copies 16 bytes at a time while both buffers have room to spare, and
 * falls back to exact byte copies near the ends. */
#include <stdint.h>
#include <string.h>

static inline void cpy8(uint8_t *d, const uint8_t *s) { memcpy(d, s, 8); }
static inline void cpy16(uint8_t *d, const uint8_t *s) { memcpy(d, s, 16); }

int rt64_lz4_decompress_safe(const char *source, char *dest, int srcSize, int dstCap)
{
    const uint8_t *ip = (const uint8_t *)source, *const iend = ip + srcSize;
    uint8_t *op = (uint8_t *)dest, *const oend = op + dstCap, *const ostart = op;

    if (srcSize < 0 || dstCap < 0) return -1;
    if (dstCap == 0) return (srcSize == 1 && *ip == 0) ? 0 : -1;
    if (srcSize == 0) return -1;

    for (;;) {
        unsigned token = *ip++;
        size_t len = token >> 4;

        /* literals */
        if (len == 15) {
            unsigned b;
            do {
                if (ip >= iend) goto fail;
                b = *ip++; len += b;
            } while (b == 255);
            if (len > (size_t)(iend - ip) || len > (size_t)(oend - op)) goto fail_lit;
        }
        if (len) {
            if (len > (size_t)(iend - ip) || len > (size_t)(oend - op)) goto fail_lit;
            if ((size_t)(iend - ip) >= len + 16 && (size_t)(oend - op) >= len + 16) {
                uint8_t *e = op + len;
                do { cpy16(op, ip); op += 16; ip += 16; } while (op < e);
                ip -= op - e; op = e;
            } else {
                memmove(op, ip, len); op += len; ip += len;
            }
        }
        if (ip == iend) break;                     /* the last sequence has no match */

        /* match */
        if (iend - ip < 2) goto fail;
        size_t off = (size_t)ip[0] | ((size_t)ip[1] << 8);
        ip += 2;
        if (off > (size_t)(op - ostart)) goto fail;   /* offset 0 is let through, as the reference decoder does */
        size_t mlen = token & 15;
        if (mlen == 15) {
            unsigned b;
            do {
                if (ip >= iend) goto fail;
                b = *ip++; mlen += b;
            } while (b == 255);
        }
        mlen += 4;
        if (mlen > (size_t)(oend - op)) goto fail;
        const uint8_t *m = op - off;
        uint8_t *e = op + mlen;
        if (off >= 16 && (size_t)(oend - op) >= mlen + 16) {
            do { cpy16(op, m); op += 16; m += 16; } while (op < e);
        } else if (off >= 8 && (size_t)(oend - op) >= mlen + 8) {
            do { cpy8(op, m); op += 8; m += 8; } while (op < e);
        } else {
            while (op < e) *op++ = *m++;           /* overlapping or near the end */
        }
        op = e;
    }
    return (int)(op - ostart);
fail_lit:
fail:
    return (int)(-(ip - (const uint8_t *)source)) - 1;
}
