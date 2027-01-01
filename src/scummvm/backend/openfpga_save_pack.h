/*
 * openfpga_save_pack.h -- zero-run packing for saves larger than a slot.
 *
 * SCUMM v7 saves are mostly zero bytes and can outgrow the 256 KB slot. Format:
 * u32 raw size, then records of u16 literal count, u16 zero count, literals.
 * All little endian. Plain C++ without ScummVM types, so it can be tested on a PC.
 */
#ifndef OPENFPGA_SAVE_PACK_H
#define OPENFPGA_SAVE_PACK_H

#include <stdint.h>
#include <string.h>

static inline void savePackPut16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline uint32_t savePackGet16(const uint8_t *p) { return p[0] | ((uint32_t)p[1] << 8); }

/* Returns the packed size, or 0 if it does not fit in dstCap. */
static inline uint32_t savePack(uint8_t *dst, uint32_t dstCap, const uint8_t *src, uint32_t srcLen) {
    const uint32_t kMinRun = 8, kMaxCount = 0xFFFF;
    uint32_t out = 4, in = 0;
    if (dstCap < 4) return 0;
    savePackPut16(dst, srcLen & 0xFFFF);
    savePackPut16(dst + 2, srcLen >> 16);
    while (in < srcLen) {
        const uint32_t lit = in;
        uint32_t zeros = 0;
        while (in < srcLen && in - lit < kMaxCount) {
            zeros = 0;
            while (in + zeros < srcLen && zeros < kMaxCount && src[in + zeros] == 0) zeros++;
            if (zeros >= kMinRun) break;
            in += zeros ? zeros : 1;
            zeros = 0;
        }
        /* the short-run step above may overshoot the literal limit */
        if (in - lit > kMaxCount) in = lit + kMaxCount;
        const uint32_t litLen = in - lit;
        if (dstCap - out < 4 || dstCap - out - 4 < litLen) return 0;
        savePackPut16(dst + out, litLen);
        savePackPut16(dst + out + 2, zeros);
        memcpy(dst + out + 4, src + lit, litLen);
        out += 4 + litLen;
        in += zeros;
    }
    return out;
}

/* Raw size stored in a packed payload, 0 if there is none. */
static inline uint32_t savePackRawSize(const uint8_t *src, uint32_t srcLen) {
    return srcLen < 4 ? 0 : savePackGet16(src) | (savePackGet16(src + 2) << 16);
}

/* True only if src decodes to exactly rawLen bytes. */
static inline bool saveUnpack(uint8_t *dst, uint32_t rawLen, const uint8_t *src, uint32_t srcLen) {
    uint32_t in = 4, out = 0;
    while (in < srcLen) {
        if (srcLen - in < 4) return false;
        const uint32_t lit = savePackGet16(src + in), zeros = savePackGet16(src + in + 2);
        in += 4;
        if (lit > srcLen - in || lit > rawLen - out) return false;
        memcpy(dst + out, src + in, lit);
        in += lit; out += lit;
        if (zeros > rawLen - out) return false;
        memset(dst + out, 0, zeros);
        out += zeros;
    }
    return out == rawLen;
}

/*
 * LZ packing, for a save that is too large even without its zero bytes. Format:
 * u32 raw size, then tokens. A token below 0x80 is followed by token + 1
 * literals; otherwise it copies (token & 0x7F) + 4 bytes from the u16 distance
 * that follows. "head" is work memory for SAVE_LZ_HASH positions.
 */
#define SAVE_LZ_HASH 8192

static inline uint32_t saveLzHash(const uint8_t *p) {
    const uint32_t v = p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    return (v * 2654435761u) >> 19;
}

/* Returns the packed size, or 0 if it does not fit in dstCap. */
static inline uint32_t saveLzPack(uint8_t *dst, uint32_t dstCap, const uint8_t *src, uint32_t srcLen, uint32_t *head) {
    uint32_t out = 4, in = 0, lit = 0;
    if (dstCap < 4) return 0;
    savePackPut16(dst, srcLen & 0xFFFF);
    savePackPut16(dst + 2, srcLen >> 16);
    memset(head, 0, SAVE_LZ_HASH * sizeof(*head)); /* position + 1, 0 = none */
    for (;;) {
        uint32_t len = 0, dist = 0;
        if (in < srcLen && srcLen - in >= 4) {
            uint32_t *h = &head[saveLzHash(src + in)];
            if (*h && in - (*h - 1) <= 0xFFFF) {
                const uint32_t from = *h - 1;
                const uint32_t max = srcLen - in < 131 ? srcLen - in : 131;
                while (len < max && src[from + len] == src[in + len]) len++;
                dist = in - from;
            }
            *h = in + 1;
        }
        if (len >= 4 || in == srcLen) {
            while (lit < in) {
                const uint32_t n = in - lit < 128 ? in - lit : 128;
                if (dstCap - out < n + 1) return 0;
                dst[out++] = (uint8_t)(n - 1);
                memcpy(dst + out, src + lit, n);
                out += n;
                lit += n;
            }
            if (in == srcLen) return out;
            if (dstCap - out < 3) return 0;
            dst[out] = (uint8_t)(0x80 | (len - 4));
            savePackPut16(dst + out + 1, dist);
            out += 3;
            in += len;
            lit = in;
        } else {
            in++;
        }
    }
}

/* True only if src decodes to exactly rawLen bytes. */
static inline bool saveLzUnpack(uint8_t *dst, uint32_t rawLen, const uint8_t *src, uint32_t srcLen) {
    uint32_t in = 4, out = 0;
    while (in < srcLen) {
        const uint8_t t = src[in++];
        if (t < 0x80) {
            const uint32_t n = t + 1u;
            if (n > srcLen - in || n > rawLen - out) return false;
            memcpy(dst + out, src + in, n);
            in += n;
            out += n;
        } else {
            const uint32_t n = (t & 0x7Fu) + 4;
            if (srcLen - in < 2) return false;
            const uint32_t dist = savePackGet16(src + in);
            in += 2;
            if (dist == 0 || dist > out || n > rawLen - out) return false;
            for (uint32_t i = 0; i < n; i++, out++) dst[out] = dst[out - dist];
        }
    }
    return out == rawLen;
}

#endif
