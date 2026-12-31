#ifndef KIRLANGIC_IMG_POLICY_H
#define KIRLANGIC_IMG_POLICY_H

#include <stddef.h>
#include <stdint.h>

#define KR_IMG_MAX_DIM         16384u
#define KR_IMG_MAX_RGBA_BYTES  (64ull * 1024ull * 1024ull)
#define KR_IMG_PROG_RAM_LIMIT  (2ull * 1024ull * 1024ull)
#define KR_IMG_PROG_DISK_LIMIT (24ull * 1024ull * 1024ull)
#define KR_IMG_ADAM7_PREV_LIM  (4ull * 1024ull * 1024ull)

typedef enum {
    KR_IMG_FMT_UNKNOWN = 0,
    KR_IMG_FMT_JPEG    = 1,
    KR_IMG_FMT_PNG     = 2
} kr_img_fmt_t;

typedef enum {
    KR_IMG_ACT_REJECT        = 0,
    KR_IMG_ACT_STREAM        = 1,
    KR_IMG_ACT_RAM_FULL      = 2,
    KR_IMG_ACT_DC_PREVIEW    = 3,
    KR_IMG_ACT_ADAM7_PREVIEW = 4
} kr_img_action_t;

typedef enum {
    KR_IMG_PARSE_OK        = 0,
    KR_IMG_PARSE_NEED_MORE = 1,
    KR_IMG_PARSE_BAD_DATA  = 2
} kr_img_parse_t;

typedef struct {
    kr_img_fmt_t    fmt;
    kr_img_action_t action;
    uint32_t width;
    uint32_t height;
    uint8_t  progressive;
    uint8_t  disk_candidate;
    uint8_t  ncomp;
    uint8_t  color_type;
    uint64_t est_bytes;
} kr_img_info_t;

static inline uint16_t kr_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}
static inline uint32_t kr_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}
static inline void kr_img_fit_box(uint32_t sw, uint32_t sh,
                                  uint32_t mw, uint32_t mh,
                                  uint32_t *ow, uint32_t *oh) {
    if (!sw || !sh || !mw || !mh) { *ow = 0; *oh = 0; return; }
    if (sw <= mw && sh <= mh) { *ow = sw; *oh = sh; return; }
    if ((uint64_t)mw * sh <= (uint64_t)mh * sw) {
        *ow = mw;
        *oh = (uint32_t)(((uint64_t)sh * mw) / sw);
    } else {
        *oh = mh;
        *ow = (uint32_t)(((uint64_t)sw * mh) / sh);
    }
    if (!*ow) *ow = 1;
    if (!*oh) *oh = 1;
}
static inline kr_img_parse_t kr_img_probe_png(const uint8_t *b, size_t n,
                                              kr_img_info_t *out) {
    if (n < 29) return KR_IMG_PARSE_NEED_MORE;
    if (kr_be32(b + 8) != 13u || b[12] != 'I' || b[13] != 'H' ||
        b[14] != 'D' || b[15] != 'R') return KR_IMG_PARSE_BAD_DATA;
    uint32_t w = kr_be32(b + 16), h = kr_be32(b + 20);
    uint8_t bd = b[24], ct = b[25], comp = b[26], filt = b[27], il = b[28];
    if (!w || !h || w > KR_IMG_MAX_DIM || h > KR_IMG_MAX_DIM ||
        comp != 0 || filt != 0 || il > 1) return KR_IMG_PARSE_BAD_DATA;
    if (bd != 1 && bd != 2 && bd != 4 && bd != 8 && bd != 16)
        return KR_IMG_PARSE_BAD_DATA;
    if (ct != 0 && ct != 2 && ct != 3 && ct != 4 && ct != 6)
        return KR_IMG_PARSE_BAD_DATA;
    out->fmt = KR_IMG_FMT_PNG;
    out->width = w; out->height = h;
    out->ncomp = bd; out->color_type = ct; out->progressive = il;
    uint64_t full = (uint64_t)w * h * 4ull;
    if (!il) {
        out->action = (full > KR_IMG_MAX_RGBA_BYTES) ? KR_IMG_ACT_REJECT : KR_IMG_ACT_STREAM;
        out->est_bytes = (out->action == KR_IMG_ACT_REJECT)
            ? full : (2ull * ((uint64_t)w * 4ull + 1ull) + 32768ull);
    } else {
        uint64_t p13 = (uint64_t)((w + 3u) / 4u) * ((h + 3u) / 4u) * 4ull;
        if (full <= KR_IMG_PROG_RAM_LIMIT) { out->action = KR_IMG_ACT_STREAM; out->est_bytes = full; }
        else if (p13 <= KR_IMG_ADAM7_PREV_LIM) { out->action = KR_IMG_ACT_ADAM7_PREVIEW; out->est_bytes = p13; }
        else { out->action = KR_IMG_ACT_REJECT; out->est_bytes = p13; }
    }
    return KR_IMG_PARSE_OK;
}
static inline kr_img_parse_t kr_img_probe_jpeg(const uint8_t *b, size_t n,
                                               kr_img_info_t *out) {
    size_t i = 2;
    while (i < n) {
        if (b[i] != 0xFF) return KR_IMG_PARSE_BAD_DATA;
        while (i < n && b[i] == 0xFF) i++;
        if (i >= n) return KR_IMG_PARSE_NEED_MORE;
        uint8_t mk = b[i++];
        if (mk == 0x00 || mk == 0xD9 || mk == 0xDA) return KR_IMG_PARSE_BAD_DATA;
        if (mk == 0xD8 || (mk >= 0xD0 && mk <= 0xD7) || mk == 0x01) continue;
        if (n - i < 2) return KR_IMG_PARSE_NEED_MORE;
        uint16_t sl = kr_be16(b + i);
        if (sl < 2) return KR_IMG_PARSE_BAD_DATA;
        if (n - i < sl) return KR_IMG_PARSE_NEED_MORE;
        if ((mk >= 0xC0 && mk <= 0xCF) && mk != 0xC4 && mk != 0xC8 && mk != 0xCC) {
            if (mk != 0xC0 && mk != 0xC1 && mk != 0xC2 && mk != 0xC9 && mk != 0xCA) {
                out->fmt = KR_IMG_FMT_JPEG; out->action = KR_IMG_ACT_REJECT;
                return KR_IMG_PARSE_OK;
            }
            if (sl < 11) return KR_IMG_PARSE_BAD_DATA;
            if (b[i + 2] != 8) {
                out->fmt = KR_IMG_FMT_JPEG; out->action = KR_IMG_ACT_REJECT;
                return KR_IMG_PARSE_OK;
            }
            uint32_t h = kr_be16(b + i + 3), w = kr_be16(b + i + 5);
            uint8_t nc = b[i + 7];
            if (!w || !h || w > KR_IMG_MAX_DIM || h > KR_IMG_MAX_DIM ||
                nc < 1 || nc > 4 || sl < 8u + 3u * nc) return KR_IMG_PARSE_BAD_DATA;
            uint32_t hmax = 1, vmax = 1, sum_hv = 0;
            for (uint8_t c = 0; c < nc; c++) {
                uint8_t hv = b[i + 8 + 3 * c + 1];
                uint32_t hs = hv >> 4, vs = hv & 0x0Fu;
                if (!hs || hs > 4 || !vs || vs > 4) return KR_IMG_PARSE_BAD_DATA;
                if (hs > hmax) hmax = hs;
                if (vs > vmax) vmax = vs;
                sum_hv += hs * vs;
            }
            out->fmt = KR_IMG_FMT_JPEG; out->width = w; out->height = h;
            out->ncomp = nc; out->progressive = (mk == 0xC2 || mk == 0xCA) ? 1u : 0u;
            uint64_t mw = 8ull * hmax, mh = 8ull * vmax;
            uint64_t mc = (w + mw - 1ull) / mw, mr = (h + mh - 1ull) / mh;
            uint64_t full = (uint64_t)w * h * 4ull;
            if (!out->progressive) {
                out->est_bytes = mc * mw * mh * 3ull;
                out->action = (full > KR_IMG_MAX_RGBA_BYTES) ? KR_IMG_ACT_REJECT : KR_IMG_ACT_STREAM;
            } else {
                uint64_t cb = mc * mr * sum_hv * 128ull;
                out->est_bytes = cb;
                if (cb < KR_IMG_PROG_RAM_LIMIT) out->action = KR_IMG_ACT_RAM_FULL;
                else {
                    out->action = KR_IMG_ACT_DC_PREVIEW;
                    out->disk_candidate = (cb <= KR_IMG_PROG_DISK_LIMIT) ? 1u : 0u;
                }
            }
            return KR_IMG_PARSE_OK;
        }
        i += sl;
    }
    return KR_IMG_PARSE_NEED_MORE;
}
static inline kr_img_parse_t kr_img_probe(const uint8_t *buf, size_t len,
                                          kr_img_info_t *out) {
    *out = (kr_img_info_t){0};
    if (len < 3) return KR_IMG_PARSE_NEED_MORE;
    if (buf[0] == 0xFF && buf[1] == 0xD8 && buf[2] == 0xFF)
        return kr_img_probe_jpeg(buf, len, out);
    static const uint8_t png_sig[8] = {0x89,'P','N','G',0x0D,0x0A,0x1A,0x0A};
    if (len < 8) return KR_IMG_PARSE_NEED_MORE;
    for (size_t k = 0; k < 8; k++) if (buf[k] != png_sig[k]) return KR_IMG_PARSE_BAD_DATA;
    return kr_img_probe_png(buf, len, out);
}

#endif /* KIRLANGIC_IMG_POLICY_H */
