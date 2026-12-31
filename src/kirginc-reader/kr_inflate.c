#include "kr_inflate.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    const uint8_t *in;
    size_t         len;
    size_t         pos;
    uint64_t       bitbuf;
    int            bitcnt;
} kr_bitreader;

typedef struct {
    int      counts[16];
    uint16_t syms[320];
    int      max_len;
} kr_huff;

typedef struct {
    uint8_t        *win;
    size_t          wpos;
    size_t          flush_pos;
    size_t          max_out;
    size_t          total_out;
    size_t          total_member;
    int             check_mode; /* 0=yok, 1=crc32, 2=adler32 */
    uint32_t        crc;
    uint32_t        adler;
    kr_inf_sink_fn  sink;
    void           *sink_ctx;
} kr_inf_state;

static uint32_t g_crc_tab[256];
static int      g_crc_ready = 0;

static void crc_init_tab(void) {
    if (g_crc_ready) return;
    for (uint32_t i = 0; i < 256u; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        g_crc_tab[i] = c;
    }
    g_crc_ready = 1;
}

static uint32_t crc32_update(uint32_t crc, const uint8_t *buf, size_t len) {
    for (size_t i = 0; i < len; i++) {
        crc = g_crc_tab[(crc ^ buf[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc;
}

static uint32_t adler32_update(uint32_t adler, const uint8_t *buf, size_t len) {
    uint32_t s1 = adler & 0xFFFFu;
    uint32_t s2 = (adler >> 16) & 0xFFFFu;
    for (size_t i = 0; i < len; i++) {
        s1 += buf[i];
        if (s1 >= 65521u) s1 -= 65521u;
        s2 += s1;
        if (s2 >= 65521u) s2 -= 65521u;
    }
    return (s2 << 16) | s1;
}

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int br_read(kr_bitreader *br, int n, uint32_t *out) {
    if (n == 0) {
        *out = 0;
        return 0;
    }
    while (br->bitcnt < n && br->pos < br->len) {
        br->bitbuf |= ((uint64_t)br->in[br->pos++]) << br->bitcnt;
        br->bitcnt += 8;
    }
    if (br->bitcnt < n) return -1;
    *out = (uint32_t)(br->bitbuf & ((1ULL << n) - 1ULL));
    br->bitbuf >>= n;
    br->bitcnt -= n;
    return 0;
}

static void br_align(kr_bitreader *br) {
    int drop = br->bitcnt & 7;
    br->bitbuf >>= drop;
    br->bitcnt -= drop;
    size_t back = (size_t)(br->bitcnt >> 3);
    if (back <= br->pos) br->pos -= back;
    br->bitbuf = 0;
    br->bitcnt = 0;
}

static int huff_build(kr_huff *h, const uint8_t *lens, int num_syms) {
    memset(h, 0, sizeof(*h));
    for (int i = 0; i < num_syms; i++) {
        if (lens[i] > 15) return -1;
        h->counts[lens[i]]++;
        if (lens[i] > h->max_len) h->max_len = lens[i];
    }
    if (h->max_len == 0) return 0;
    int left = 1;
    for (int len = 1; len <= 15; len++) {
        left <<= 1;
        left -= h->counts[len];
        if (left < 0) return -1;
    }
    int offs[16];
    offs[0] = 0;
    offs[1] = 0;
    for (int len = 1; len < 15; len++) {
        offs[len + 1] = offs[len] + h->counts[len];
    }
    for (int sym = 0; sym < num_syms; sym++) {
        if (lens[sym] != 0) {
            h->syms[offs[lens[sym]]++] = (uint16_t)sym;
        }
    }
    return 0;
}

static int huff_decode(kr_bitreader *br, const kr_huff *h, int *out_sym) {
    int code = 0;
    int first = 0;
    int index = 0;
    for (int len = 1; len <= h->max_len; len++) {
        uint32_t bit = 0;
        if (br_read(br, 1, &bit) != 0) return -1;
        code |= (int)bit;
        int count = h->counts[len];
        if (code - count < first) {
            *out_sym = h->syms[index + (code - first)];
            return 0;
        }
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

static int st_flush(kr_inf_state *st) {
    if (st->flush_pos < st->wpos) {
        size_t n = st->wpos - st->flush_pos;
        const uint8_t *ptr = st->win + st->flush_pos;
        if (st->check_mode == 1) st->crc = crc32_update(st->crc, ptr, n);
        else if (st->check_mode == 2) st->adler = adler32_update(st->adler, ptr, n);
        if (st->sink && st->sink(st->sink_ctx, ptr, n) != 0) return -3;
        st->flush_pos = st->wpos;
    }
    return 0;
}

static int st_emit(kr_inf_state *st, uint8_t b) {
    if (st->total_out >= st->max_out) return -2;
    st->win[st->wpos++] = b;
    st->total_out++;
    st->total_member++;
    if (st->wpos == 32768u) {
        int rc = st_flush(st);
        if (rc != 0) return rc;
        st->wpos = 0;
        st->flush_pos = 0;
    }
    return 0;
}

static int inflate_codes(kr_bitreader *br, kr_inf_state *st,
                         const kr_huff *ll_h, const kr_huff *d_h) {
    static const uint16_t lbase[29] = {
        3,4,5,6,7,8,9,10, 11,13,15,17, 19,23,27,31,
        35,43,51,59, 67,83,99,115, 131,163,195,227, 258
    };
    static const uint8_t lext[29] = {
        0,0,0,0,0,0,0,0, 1,1,1,1, 2,2,2,2,
        3,3,3,3, 4,4,4,4, 5,5,5,5, 0
    };
    static const uint16_t dbase[30] = {
        1,2,3,4, 5,7, 9,13, 17,25, 33,49, 65,97, 129,193,
        257,385, 513,769, 1025,1537, 2049,3073, 4097,6145, 8193,12289,
        16385,24577
    };
    static const uint8_t dext[30] = {
        0,0,0,0, 1,1, 2,2, 3,3, 4,4, 5,5, 6,6,
        7,7, 8,8, 9,9, 10,10, 11,11, 12,12, 13,13
    };

    for (;;) {
        int sym = 0;
        if (huff_decode(br, ll_h, &sym) != 0) return -1;
        if (sym < 256) {
            int rc = st_emit(st, (uint8_t)sym);
            if (rc != 0) return rc;
        } else if (sym == 256) {
            return 0;
        } else {
            int li = sym - 257;
            if (li < 0 || li >= 29) return -1;
            uint32_t ex = 0;
            if (br_read(br, lext[li], &ex) != 0) return -1;
            uint32_t length = lbase[li] + ex;

            int dsym = 0;
            if (huff_decode(br, d_h, &dsym) != 0) return -1;
            if (dsym < 0 || dsym >= 30) return -1;
            if (br_read(br, dext[dsym], &ex) != 0) return -1;
            uint32_t dist = dbase[dsym] + ex;
            if (dist == 0 || dist > 32768u || (size_t)dist > st->total_member) return -1;

            for (uint32_t k = 0; k < length; k++) {
                uint8_t b = st->win[(st->wpos - (size_t)dist) & 32767u];
                int rc = st_emit(st, b);
                if (rc != 0) return rc;
            }
        }
    }
}

static int inflate_stored(kr_bitreader *br, kr_inf_state *st) {
    br_align(br);
    if (br->pos + 4 > br->len) return -1;
    uint32_t slen = (uint32_t)br->in[br->pos] | ((uint32_t)br->in[br->pos + 1] << 8);
    uint32_t nlen = (uint32_t)br->in[br->pos + 2] | ((uint32_t)br->in[br->pos + 3] << 8);
    br->pos += 4;
    if ((slen ^ 0xFFFFu) != nlen) return -1;
    if (br->pos + slen > br->len) return -1;
    for (uint32_t i = 0; i < slen; i++) {
        int rc = st_emit(st, br->in[br->pos++]);
        if (rc != 0) return rc;
    }
    return 0;
}

static int inflate_fixed(kr_bitreader *br, kr_inf_state *st) {
    uint8_t ll[288], dl[32];
    int i;
    for (i = 0; i < 144; i++) ll[i] = 8;
    for (; i < 256; i++) ll[i] = 9;
    for (; i < 280; i++) ll[i] = 7;
    for (; i < 288; i++) ll[i] = 8;
    for (i = 0; i < 32; i++) dl[i] = 5;

    kr_huff ll_h, d_h;
    if (huff_build(&ll_h, ll, 288) != 0 || huff_build(&d_h, dl, 32) != 0) return -1;
    return inflate_codes(br, st, &ll_h, &d_h);
}

static int inflate_dynamic(kr_bitreader *br, kr_inf_state *st) {
    static const uint8_t order[19] = {
        16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15
    };
    uint32_t v = 0;
    if (br_read(br, 5, &v) != 0) return -1;
    int hlit = (int)v + 257;
    if (br_read(br, 5, &v) != 0) return -1;
    int hdist = (int)v + 1;
    if (br_read(br, 4, &v) != 0) return -1;
    int hclen = (int)v + 4;
    if (hlit > 286 || hdist > 30) return -1;

    uint8_t cl[19];
    memset(cl, 0, sizeof(cl));
    for (int i = 0; i < hclen; i++) {
        if (br_read(br, 3, &v) != 0) return -1;
        cl[order[i]] = (uint8_t)v;
    }
    kr_huff cl_h;
    if (huff_build(&cl_h, cl, 19) != 0) return -1;

    int total = hlit + hdist;
    uint8_t lens[320];
    int idx = 0;
    while (idx < total) {
        int sym = 0;
        if (huff_decode(br, &cl_h, &sym) != 0) return -1;
        if (sym < 16) {
            lens[idx++] = (uint8_t)sym;
        } else {
            uint8_t val = 0;
            int rep = 0;
            if (sym == 16) {
                if (idx == 0 || br_read(br, 2, &v) != 0) return -1;
                val = lens[idx - 1];
                rep = 3 + (int)v;
            } else if (sym == 17) {
                if (br_read(br, 3, &v) != 0) return -1;
                rep = 3 + (int)v;
            } else if (sym == 18) {
                if (br_read(br, 7, &v) != 0) return -1;
                rep = 11 + (int)v;
            } else {
                return -1;
            }
            if (idx + rep > total) return -1;
            while (rep-- > 0) lens[idx++] = val;
        }
    }

    kr_huff ll_h, d_h;
    if (huff_build(&ll_h, lens, hlit) != 0 ||
        huff_build(&d_h, lens + hlit, hdist) != 0) {
        return -1;
    }
    return inflate_codes(br, st, &ll_h, &d_h);
}

static int inflate_raw_member(kr_bitreader *br, kr_inf_state *st) {
    st->wpos = 0;
    st->flush_pos = 0;
    st->total_member = 0;
    st->crc = 0xFFFFFFFFu;
    st->adler = 1u;

    uint32_t bfinal = 0;
    do {
        uint32_t btype = 0;
        if (br_read(br, 1, &bfinal) != 0) return -1;
        if (br_read(br, 2, &btype) != 0) return -1;
        int rc = -1;
        if (btype == 0) rc = inflate_stored(br, st);
        else if (btype == 1) rc = inflate_fixed(br, st);
        else if (btype == 2) rc = inflate_dynamic(br, st);
        else rc = -1;
        if (rc != 0) return rc;
    } while (!bfinal);

    return st_flush(st);
}

int kr_inflate_auto(
    kr_content_enc  enc,
    const uint8_t  *in,
    size_t          in_len,
    size_t          max_out,
    kr_inf_sink_fn  sink,
    void           *sink_ctx,
    size_t         *out_total
) {
    if (out_total) *out_total = 0;
    if (enc == KR_ENC_IDENTITY) {
        if (in_len > max_out) return -2;
        if (in_len > 0 && sink && sink(sink_ctx, in, in_len) != 0) return -3;
        if (out_total) *out_total = in_len;
        return 0;
    }
    if (enc != KR_ENC_GZIP && enc != KR_ENC_DEFLATE) return -1;
    if (!in && in_len > 0) return -1;

    crc_init_tab();
    uint8_t *win = (uint8_t *)malloc(32768u);
    if (!win) return -3;

    kr_inf_state st;
    memset(&st, 0, sizeof(st));
    st.win = win;
    st.max_out = max_out;
    st.sink = sink;
    st.sink_ctx = sink_ctx;

    kr_bitreader br;
    memset(&br, 0, sizeof(br));
    br.in = in;
    br.len = in_len;

    int rc = 0;
    if (enc == KR_ENC_GZIP) {
        st.check_mode = 1;
        if (in_len < 18) { rc = -1; goto done; }
        do {
            size_t hstart = br.pos;
            if (br.pos + 10 > br.len) { rc = -1; goto done; }
            if (in[br.pos] != 0x1Fu || in[br.pos + 1] != 0x8Bu || in[br.pos + 2] != 8u) {
                rc = -1;
                goto done;
            }
            uint8_t flg = in[br.pos + 3];
            if ((flg & 0xE0u) != 0u) { rc = -1; goto done; }
            br.pos += 10;
            if (flg & 0x04u) {
                if (br.pos + 2 > br.len) { rc = -1; goto done; }
                size_t xlen = (size_t)in[br.pos] | ((size_t)in[br.pos + 1] << 8);
                br.pos += 2;
                if (br.pos + xlen > br.len) { rc = -1; goto done; }
                br.pos += xlen;
            }
            if (flg & 0x08u) {
                while (br.pos < br.len && in[br.pos] != 0) br.pos++;
                if (br.pos >= br.len) { rc = -1; goto done; }
                br.pos++;
            }
            if (flg & 0x10u) {
                while (br.pos < br.len && in[br.pos] != 0) br.pos++;
                if (br.pos >= br.len) { rc = -1; goto done; }
                br.pos++;
            }
            if (flg & 0x02u) {
                if (br.pos + 2 > br.len) { rc = -1; goto done; }
                uint32_t hcrc = ~crc32_update(0xFFFFFFFFu, in + hstart, br.pos - hstart);
                uint32_t got = (uint32_t)in[br.pos] | ((uint32_t)in[br.pos + 1] << 8);
                if ((hcrc & 0xFFFFu) != got) { rc = -1; goto done; }
                br.pos += 2;
            }
            rc = inflate_raw_member(&br, &st);
            if (rc != 0) goto done;
            br_align(&br);
            if (br.pos + 8 > br.len) { rc = -1; goto done; }
            uint32_t tcrc = rd_le32(in + br.pos);
            uint32_t tsz = rd_le32(in + br.pos + 4);
            br.pos += 8;
            if ((~st.crc) != tcrc || (uint32_t)(st.total_member & 0xFFFFFFFFu) != tsz) {
                rc = -1;
                goto done;
            }
        } while (br.pos + 10 <= br.len && in[br.pos] == 0x1Fu && in[br.pos + 1] == 0x8Bu);
    } else {
        int is_zlib = 0;
        if (in_len >= 6) {
            uint8_t cmf = in[0], flg = in[1];
            if ((cmf & 0x0Fu) == 8u && (cmf >> 4) <= 7u &&
                (((uint16_t)cmf << 8) | flg) % 31u == 0u) {
                is_zlib = 1;
                if (flg & 0x20u) { rc = -1; goto done; }
            }
        }
        if (is_zlib) {
            st.check_mode = 2;
            br.pos = 2;
            rc = inflate_raw_member(&br, &st);
            if (rc != 0) goto done;
            br_align(&br);
            if (br.pos + 4 > br.len) { rc = -1; goto done; }
            if (st.adler != rd_be32(in + br.pos)) { rc = -1; goto done; }
        } else {
            st.check_mode = 0;
            br.pos = 0;
            rc = inflate_raw_member(&br, &st);
        }
    }

done:
    if (out_total) *out_total = st.total_out;
    free(win);
    return rc;
}
