#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "../../include/kirginc_memfd_v1.h"
#include "img_policy.h"

#include <errno.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include <jpeglib.h>
#include <png.h>

#define KI_IO_SZ 8192u

typedef struct {
    FILE   *fp;
    uint8_t pre[8];
    size_t  pos;
    size_t  len;
} ki_st_t;

typedef struct {
    const char *in_path;
    uint32_t    surec_id;
    uint32_t    asset_id;
    uint32_t    mw;
    uint32_t    mh;
    uint32_t    seq_id;
    int         sock_fd;
} ki_opt_t;

typedef struct {
    kr_img_fmt_t    fmt;
    kr_img_action_t action;
    uint32_t        sw;
    uint32_t        sh;
    uint32_t        ow;
    uint32_t        oh;
    uint64_t        coeff_bytes;
} ki_res_t;

typedef struct {
    struct jpeg_error_mgr p;
    jmp_buf               j;
} ki_je_t;

typedef struct {
    struct jpeg_source_mgr p;
    ki_st_t               *st;
    uint8_t                b[KI_IO_SZ];
    int                    sof;
    int                    eof_sent;
} ki_js_t;

static struct {
    struct jpeg_decompress_struct ci;
    ki_je_t                       je;
    ki_js_t                       js;
    uint8_t                      *row;
    uint32_t                      dsw;
    uint32_t                      dsh;
    uint32_t                      ow;
    uint32_t                      oh;
    uint32_t                      cur_sy;
    int                           nc;
    int                           is_cmyk;
    int                           have_row;
    int                           active;
} gj;

static struct {
    png_structp pn;
    png_infop   in;
    uint8_t    *row;
    uint8_t    *buf;
    png_bytepp  row_ptrs;
    uint32_t    sw;
    uint32_t    sh;
    uint32_t    buf_w;
    uint32_t    buf_h;
    uint32_t    ow;
    uint32_t    oh;
    uint32_t    cur_sy;
    int         have_row;
} gp;

static size_t st_read(ki_st_t *s, uint8_t *d, size_t n) {
    size_t g = 0;
    while (g < n && s->pos < s->len) {
        d[g++] = s->pre[s->pos++];
    }
    if (g < n && s->fp) {
        g += fread(d + g, 1u, n - g, s->fp);
    }
    return g;
}

static uint8_t premul_u8(uint8_t c, uint8_t a) {
    uint32_t v = (uint32_t)c * (uint32_t)a + 127u;
    return (uint8_t)((v + (v >> 8)) >> 8);
}

static double elapsed_ms(const struct timespec *t0, const struct timespec *t1) {
    return (double)(t1->tv_sec - t0->tv_sec) * 1000.0 +
           (double)(t1->tv_nsec - t0->tv_nsec) / 1000000.0;
}

static const char *fmt_name(kr_img_fmt_t f) {
    if (f == KR_IMG_FMT_JPEG) return "jpeg";
    if (f == KR_IMG_FMT_PNG)  return "png";
    return "unknown";
}

static const char *act_name(kr_img_action_t a) {
    switch (a) {
        case KR_IMG_ACT_STREAM:        return "stream";
        case KR_IMG_ACT_RAM_FULL:      return "ram_full";
        case KR_IMG_ACT_DC_PREVIEW:    return "dc_preview";
        case KR_IMG_ACT_ADAM7_PREVIEW: return "adam7_preview";
        default:                       return "reject";
    }
}

static void ds_row_rgba_premul(const uint8_t *s, uint32_t sw,
                               uint8_t *d, uint32_t ow) {
    for (uint32_t x = 0; x < ow; x++) {
        uint32_t sx = (uint32_t)(((uint64_t)x * (uint64_t)sw) / (uint64_t)ow);
        const uint8_t *p = s + (size_t)sx * 4u;
        uint8_t a = p[3];
        d[x * 4u + 0u] = (a == 255u) ? p[0] : premul_u8(p[0], a);
        d[x * 4u + 1u] = (a == 255u) ? p[1] : premul_u8(p[1], a);
        d[x * 4u + 2u] = (a == 255u) ? p[2] : premul_u8(p[2], a);
        d[x * 4u + 3u] = a;
    }
}

static void ds_row_jpeg(const uint8_t *s, uint32_t sw, int nc, int is_cmyk,
                        uint8_t *d, uint32_t ow) {
    for (uint32_t x = 0; x < ow; x++) {
        uint32_t sx = (uint32_t)(((uint64_t)x * (uint64_t)sw) / (uint64_t)ow);
        const uint8_t *p = s + (size_t)sx * (size_t)nc;
        if (is_cmyk && nc == 4) {
            uint32_t k = p[3];
            d[x * 4u + 0u] = (uint8_t)(((uint32_t)p[0] * k + 127u) / 255u);
            d[x * 4u + 1u] = (uint8_t)(((uint32_t)p[1] * k + 127u) / 255u);
            d[x * 4u + 2u] = (uint8_t)(((uint32_t)p[2] * k + 127u) / 255u);
        } else if (nc == 1) {
            d[x * 4u + 0u] = p[0];
            d[x * 4u + 1u] = p[0];
            d[x * 4u + 2u] = p[0];
        } else {
            d[x * 4u + 0u] = p[0];
            d[x * 4u + 1u] = p[1];
            d[x * 4u + 2u] = p[2];
        }
        d[x * 4u + 3u] = 255u;
    }
}

/* ---- JPEG yardimcilari ---- */

static void je_exit(j_common_ptr c) {
    longjmp(((ki_je_t *)c->err)->j, 1);
}

static void je_msg(j_common_ptr c) {
    (void)c;
}

static void js_init(j_decompress_ptr c) {
    ki_js_t *s = (ki_js_t *)c->src;
    s->sof = 1;
    s->eof_sent = 0;
}

static boolean js_fill(j_decompress_ptr c) {
    ki_js_t *s = (ki_js_t *)c->src;
    size_t n = st_read(s->st, s->b, sizeof(s->b));
    if (n == 0) {
        if (s->sof || s->eof_sent) {
            longjmp(((ki_je_t *)c->err)->j, 1);
        }
        s->b[0] = 0xFFu;
        s->b[1] = (uint8_t)JPEG_EOI;
        n = 2u;
        s->eof_sent = 1;
    }
    s->p.next_input_byte = s->b;
    s->p.bytes_in_buffer = n;
    s->sof = 0;
    return TRUE;
}

static void js_skip(j_decompress_ptr c, long nb) {
    ki_js_t *s = (ki_js_t *)c->src;
    if (nb <= 0) return;
    size_t rem = (size_t)nb;
    while (rem > 0) {
        if (s->p.bytes_in_buffer == 0) {
            (void)js_fill(c);
        }
        if (rem < s->p.bytes_in_buffer) {
            s->p.next_input_byte += rem;
            s->p.bytes_in_buffer -= rem;
            return;
        }
        rem -= s->p.bytes_in_buffer;
        s->p.bytes_in_buffer = 0;
    }
}

static void js_term(j_decompress_ptr c) {
    (void)c;
}

static uint64_t jpeg_coeff_bytes(const struct jpeg_decompress_struct *c) {
    uint64_t total = 0;
    int mh = c->max_h_samp_factor > 0 ? c->max_h_samp_factor : 1;
    int mv = c->max_v_samp_factor > 0 ? c->max_v_samp_factor : 1;
    for (int i = 0; i < c->num_components; i++) {
        const jpeg_component_info *ci = &c->comp_info[i];
        uint64_t hs = ci->h_samp_factor > 0 ? (uint64_t)ci->h_samp_factor : 1u;
        uint64_t vs = ci->v_samp_factor > 0 ? (uint64_t)ci->v_samp_factor : 1u;
        uint64_t cw = ((uint64_t)c->image_width * hs + (uint64_t)mh - 1u) / (uint64_t)mh;
        uint64_t ch = ((uint64_t)c->image_height * vs + (uint64_t)mv - 1u) / (uint64_t)mv;
        uint64_t bx = (cw + 7u) / 8u;
        uint64_t by = (ch + 7u) / 8u;
        total += bx * by * 128ull;
    }
    return total;
}

static void gj_cleanup(void) {
    if (gj.active) {
        jpeg_destroy_decompress(&gj.ci);
        gj.active = 0;
    }
    free(gj.row);
    gj.row = NULL;
}

static int jpeg_fill_stream(void *ctx, uint32_t y, uint8_t *dst, uint32_t ow) {
    (void)ctx;
    if (setjmp(gj.je.j)) {
        return -1;
    }
    volatile uint32_t target_sy = (uint32_t)(((uint64_t)y * (uint64_t)gj.dsh) / (uint64_t)gj.oh);
    if (target_sy >= gj.dsh) target_sy = gj.dsh - 1u;
    while (!gj.have_row || gj.cur_sy < target_sy) {
        JSAMPROW rp = (JSAMPROW)gj.row;
        if (jpeg_read_scanlines(&gj.ci, &rp, 1u) != 1u) {
            return -1;
        }
        gj.cur_sy = gj.ci.output_scanline - 1u;
        gj.have_row = 1;
    }
    ds_row_jpeg(gj.row, gj.dsw, gj.nc, gj.is_cmyk, dst, ow);
    return 0;
}

static int decode_jpeg(ki_st_t *st, const ki_opt_t *opt,
                       int *out_fd, ipc_asset_ready_t *out_meta, ki_res_t *res) {
    memset(&gj, 0, sizeof(gj));
    gj.ci.err = jpeg_std_error(&gj.je.p);
    gj.je.p.error_exit = je_exit;
    gj.je.p.output_message = je_msg;

    if (setjmp(gj.je.j)) {
        gj_cleanup();
        return -1;
    }

    jpeg_create_decompress(&gj.ci);
    gj.active = 1;

    gj.js.st = st;
    gj.js.p.init_source = js_init;
    gj.js.p.fill_input_buffer = js_fill;
    gj.js.p.skip_input_data = js_skip;
    gj.js.p.resync_to_restart = jpeg_resync_to_restart;
    gj.js.p.term_source = js_term;
    gj.js.p.next_input_byte = NULL;
    gj.js.p.bytes_in_buffer = 0;
    gj.ci.src = &gj.js.p;

    if (jpeg_read_header(&gj.ci, TRUE) != JPEG_HEADER_OK) {
        gj_cleanup();
        return -1;
    }

    uint32_t sw = gj.ci.image_width;
    uint32_t sh = gj.ci.image_height;
    res->fmt = KR_IMG_FMT_JPEG;
    res->sw = sw;
    res->sh = sh;

    if (!sw || !sh || sw > KR_IMG_MAX_DIM || sh > KR_IMG_MAX_DIM ||
        gj.ci.data_precision != 8 || gj.ci.num_components < 1 || gj.ci.num_components > 4) {
        res->action = KR_IMG_ACT_REJECT;
        gj_cleanup();
        return -1;
    }

    int is_prog = (gj.ci.progressive_mode != 0);
    unsigned int denom = 1u;
    if (!is_prog) {
        if ((uint64_t)sw * (uint64_t)sh * 4ull > KR_IMG_MAX_RGBA_BYTES) {
            res->action = KR_IMG_ACT_REJECT;
            gj_cleanup();
            return -1;
        }
        res->action = KR_IMG_ACT_STREAM;
    } else {
        uint64_t cb = jpeg_coeff_bytes(&gj.ci);
        res->coeff_bytes = cb;
        if (cb < KR_IMG_PROG_RAM_LIMIT) {
            res->action = KR_IMG_ACT_RAM_FULL;
        } else if (cb <= KR_IMG_PROG_DISK_LIMIT) {
            res->action = KR_IMG_ACT_DC_PREVIEW;
            denom = 8u;
            gj.ci.do_fancy_upsampling = FALSE;
            gj.ci.do_block_smoothing = FALSE;
        } else {
            res->action = KR_IMG_ACT_REJECT;
            gj_cleanup();
            return -1;
        }
    }

    if (res->action != KR_IMG_ACT_DC_PREVIEW) {
        uint32_t tw = 0, th = 0;
        kr_img_fit_box(sw, sh, opt->mw, opt->mh, &tw, &th);
        static const unsigned int denoms[4] = { 8u, 4u, 2u, 1u };
        for (size_t i = 0; i < 4u; i++) {
            unsigned int d = denoms[i];
            if ((sw + d - 1u) / d >= tw && (sh + d - 1u) / d >= th) {
                denom = d;
                break;
            }
        }
    }

    gj.ci.scale_num = 1u;
    gj.ci.scale_denom = denom;
    if (gj.ci.jpeg_color_space == JCS_CMYK || gj.ci.jpeg_color_space == JCS_YCCK) {
        gj.ci.out_color_space = JCS_CMYK;
        gj.is_cmyk = 1;
    } else {
        gj.ci.out_color_space = JCS_RGB;
        gj.is_cmyk = 0;
    }

    jpeg_calc_output_dimensions(&gj.ci);
    gj.dsw = gj.ci.output_width;
    gj.dsh = gj.ci.output_height;
    gj.nc = gj.ci.output_components;

    if (!gj.dsw || !gj.dsh || (gj.nc != 1 && gj.nc != 3 && gj.nc != 4) ||
        (uint64_t)gj.dsw * (uint64_t)gj.dsh * 4ull > KR_IMG_MAX_RGBA_BYTES) {
        gj_cleanup();
        return -1;
    }

    kr_img_fit_box(gj.dsw, gj.dsh, opt->mw, opt->mh, &gj.ow, &gj.oh);
    if (!gj.ow || !gj.oh) {
        gj_cleanup();
        return -1;
    }

    size_t row_bytes = (size_t)gj.dsw * (size_t)gj.nc;
    gj.row = (uint8_t *)malloc(row_bytes);
    if (!gj.row) {
        gj_cleanup();
        return -1;
    }

    (void)jpeg_start_decompress(&gj.ci);

    if (km_create_sealed_rgba("kr-img-jpeg", opt->surec_id, opt->asset_id,
                              gj.ow, gj.oh, jpeg_fill_stream, NULL,
                              out_fd, out_meta) != 0) {
        gj_cleanup();
        return -1;
    }

    res->ow = gj.ow;
    res->oh = gj.oh;
    gj_cleanup();
    return 0;
}

/* ---- PNG yardimcilari ---- */

static void pn_read(png_structp p, png_bytep d, png_size_t n) {
    if (st_read((ki_st_t *)png_get_io_ptr(p), (uint8_t *)d, (size_t)n) != (size_t)n) {
        png_error(p, "eof");
    }
}

static void pn_err(png_structp p, png_const_charp msg) {
    (void)msg;
    png_longjmp(p, 1);
}

static void pn_warn(png_structp p, png_const_charp msg) {
    (void)p;
    (void)msg;
}

static void gp_cleanup(void) {
    if (gp.pn || gp.in) {
        png_destroy_read_struct(gp.pn ? &gp.pn : NULL, gp.in ? &gp.in : NULL, NULL);
        gp.pn = NULL;
        gp.in = NULL;
    }
    free(gp.row_ptrs);
    gp.row_ptrs = NULL;
    free(gp.buf);
    gp.buf = NULL;
    free(gp.row);
    gp.row = NULL;
}

static int png_fill_stream(void *ctx, uint32_t y, uint8_t *dst, uint32_t ow) {
    (void)ctx;
    if (setjmp(png_jmpbuf(gp.pn))) {
        return -1;
    }
    volatile uint32_t target_sy = (uint32_t)(((uint64_t)y * (uint64_t)gp.sh) / (uint64_t)gp.oh);
    if (target_sy >= gp.sh) target_sy = gp.sh - 1u;
    while (!gp.have_row || gp.cur_sy < target_sy) {
        png_read_row(gp.pn, gp.row, NULL);
        if (!gp.have_row) {
            gp.cur_sy = 0;
            gp.have_row = 1;
        } else {
            gp.cur_sy++;
        }
    }
    ds_row_rgba_premul(gp.row, gp.sw, dst, ow);
    return 0;
}

static int png_fill_buf(void *ctx, uint32_t y, uint8_t *dst, uint32_t ow) {
    (void)ctx;
    uint32_t sy = (uint32_t)(((uint64_t)y * (uint64_t)gp.buf_h) / (uint64_t)gp.oh);
    if (sy >= gp.buf_h) sy = gp.buf_h - 1u;
    const uint8_t *src = gp.buf + (size_t)sy * (size_t)gp.buf_w * 4u;
    ds_row_rgba_premul(src, gp.buf_w, dst, ow);
    return 0;
}

static int decode_png(ki_st_t *st, const ki_opt_t *opt,
                      int *out_fd, ipc_asset_ready_t *out_meta, ki_res_t *res) {
    memset(&gp, 0, sizeof(gp));
    res->fmt = KR_IMG_FMT_PNG;

    gp.pn = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, pn_err, pn_warn);
    if (!gp.pn) {
        return -1;
    }
    gp.in = png_create_info_struct(gp.pn);
    if (!gp.in) {
        gp_cleanup();
        return -1;
    }

    if (setjmp(png_jmpbuf(gp.pn))) {
        gp_cleanup();
        return -1;
    }

    png_set_user_limits(gp.pn, KR_IMG_MAX_DIM, KR_IMG_MAX_DIM);
    png_set_read_fn(gp.pn, st, pn_read);
    png_set_sig_bytes(gp.pn, 0);
    png_read_info(gp.pn, gp.in);

    uint32_t sw = png_get_image_width(gp.pn, gp.in);
    uint32_t sh = png_get_image_height(gp.pn, gp.in);
    int bd = png_get_bit_depth(gp.pn, gp.in);
    int ct = png_get_color_type(gp.pn, gp.in);
    int il = png_get_interlace_type(gp.pn, gp.in);
    res->sw = sw;
    res->sh = sh;

    if (!sw || !sh || sw > KR_IMG_MAX_DIM || sh > KR_IMG_MAX_DIM ||
        (il != PNG_INTERLACE_NONE && il != PNG_INTERLACE_ADAM7)) {
        res->action = KR_IMG_ACT_REJECT;
        gp_cleanup();
        return -1;
    }

    uint64_t full = (uint64_t)sw * (uint64_t)sh * 4ull;
    uint64_t p13_w = ((uint64_t)sw + 3u) / 4u;
    uint64_t p13_h = ((uint64_t)sh + 3u) / 4u;
    uint64_t p13 = p13_w * p13_h * 4ull;

    if (il == PNG_INTERLACE_NONE) {
        if (full > KR_IMG_MAX_RGBA_BYTES) {
            res->action = KR_IMG_ACT_REJECT;
            gp_cleanup();
            return -1;
        }
        res->action = KR_IMG_ACT_STREAM;
    } else if (full <= KR_IMG_PROG_RAM_LIMIT) {
        res->action = KR_IMG_ACT_RAM_FULL;
    } else if (p13 <= KR_IMG_ADAM7_PREV_LIM) {
        res->action = KR_IMG_ACT_ADAM7_PREVIEW;
    } else {
        res->action = KR_IMG_ACT_REJECT;
        gp_cleanup();
        return -1;
    }

    if (ct == PNG_COLOR_TYPE_PALETTE) {
        png_set_palette_to_rgb(gp.pn);
    }
    if (ct == PNG_COLOR_TYPE_GRAY && bd < 8) {
        png_set_expand_gray_1_2_4_to_8(gp.pn);
    }
    if (png_get_valid(gp.pn, gp.in, PNG_INFO_tRNS)) {
        png_set_tRNS_to_alpha(gp.pn);
    }
    if (bd == 16) {
        png_set_strip_16(gp.pn);
    }
    if (ct == PNG_COLOR_TYPE_GRAY || ct == PNG_COLOR_TYPE_GRAY_ALPHA) {
        png_set_gray_to_rgb(gp.pn);
    }
    png_set_add_alpha(gp.pn, 0xFFu, PNG_FILLER_AFTER);

    if (il == PNG_INTERLACE_ADAM7) {
        if (png_set_interlace_handling(gp.pn) != 7) {
            res->action = KR_IMG_ACT_REJECT;
            gp_cleanup();
            return -1;
        }
    }

    png_read_update_info(gp.pn, gp.in);
    size_t rowbytes = png_get_rowbytes(gp.pn, gp.in);
    if (png_get_channels(gp.pn, gp.in) != 4 || png_get_bit_depth(gp.pn, gp.in) != 8 ||
        rowbytes < (size_t)sw * 4u) {
        gp_cleanup();
        return -1;
    }

    gp.sw = sw;
    gp.sh = sh;

    if (res->action == KR_IMG_ACT_STREAM) {
        kr_img_fit_box(sw, sh, opt->mw, opt->mh, &gp.ow, &gp.oh);
        gp.row = (uint8_t *)malloc(rowbytes);
        if (!gp.row || !gp.ow || !gp.oh) {
            gp_cleanup();
            return -1;
        }
        if (km_create_sealed_rgba("kr-img-png", opt->surec_id, opt->asset_id,
                                  gp.ow, gp.oh, png_fill_stream, NULL,
                                  out_fd, out_meta) != 0) {
            gp_cleanup();
            return -1;
        }
    } else if (res->action == KR_IMG_ACT_RAM_FULL) {
        gp.buf_w = sw;
        gp.buf_h = sh;
        gp.buf = (uint8_t *)malloc((size_t)full);
        gp.row_ptrs = (png_bytepp)malloc((size_t)sh * sizeof(png_bytep));
        if (!gp.buf || !gp.row_ptrs) {
            gp_cleanup();
            return -1;
        }
        for (uint32_t y = 0; y < sh; y++) {
            gp.row_ptrs[y] = gp.buf + (size_t)y * (size_t)sw * 4u;
        }
        png_read_image(gp.pn, gp.row_ptrs);
        kr_img_fit_box(gp.buf_w, gp.buf_h, opt->mw, opt->mh, &gp.ow, &gp.oh);
        if (!gp.ow || !gp.oh ||
            km_create_sealed_rgba("kr-img-png", opt->surec_id, opt->asset_id,
                                  gp.ow, gp.oh, png_fill_buf, NULL,
                                  out_fd, out_meta) != 0) {
            gp_cleanup();
            return -1;
        }
    } else {
        gp.buf_w = (uint32_t)p13_w;
        gp.buf_h = (uint32_t)p13_h;
        gp.row = (uint8_t *)malloc(rowbytes);
        gp.buf = (uint8_t *)calloc((size_t)p13, 1u);
        if (!gp.row || !gp.buf) {
            gp_cleanup();
            return -1;
        }
        for (int pass = 0; pass < 3; pass++) {
            for (uint32_t sy = 0; sy < sh; sy++) {
                png_read_row(gp.pn, gp.row, NULL);
                if (pass == 0 && (sy % 8u) == 0u) {
                    uint32_t py = sy / 4u;
                    for (uint32_t sx = 0; sx < sw; sx += 8u) {
                        uint32_t px = sx / 4u;
                        memcpy(gp.buf + ((size_t)py * gp.buf_w + px) * 4u,
                               gp.row + (size_t)sx * 4u, 4u);
                    }
                } else if (pass == 1 && (sy % 8u) == 0u) {
                    uint32_t py = sy / 4u;
                    for (uint32_t sx = 4u; sx < sw; sx += 8u) {
                        uint32_t px = sx / 4u;
                        memcpy(gp.buf + ((size_t)py * gp.buf_w + px) * 4u,
                               gp.row + (size_t)sx * 4u, 4u);
                    }
                } else if (pass == 2 && (sy % 8u) == 4u) {
                    uint32_t py = sy / 4u;
                    for (uint32_t sx = 0; sx < sw; sx += 4u) {
                        uint32_t px = sx / 4u;
                        memcpy(gp.buf + ((size_t)py * gp.buf_w + px) * 4u,
                               gp.row + (size_t)sx * 4u, 4u);
                    }
                }
            }
        }
        kr_img_fit_box(gp.buf_w, gp.buf_h, opt->mw, opt->mh, &gp.ow, &gp.oh);
        if (!gp.ow || !gp.oh ||
            km_create_sealed_rgba("kr-img-png", opt->surec_id, opt->asset_id,
                                  gp.ow, gp.oh, png_fill_buf, NULL,
                                  out_fd, out_meta) != 0) {
            gp_cleanup();
            return -1;
        }
    }

    res->ow = gp.ow;
    res->oh = gp.oh;
    gp_cleanup();
    return 0;
}

/* ---- IPC (SCM_RIGHTS) ---- */

static int send_asset_ipc(int sock_fd, uint32_t seq_id,
                          const ipc_asset_ready_t *meta, int asset_fd) {
    ipc_frame_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.msg_type = (uint32_t)IPC_MSG_ASSET_READY;
    hdr.payload_len = (uint32_t)sizeof(*meta);
    hdr.seq_id = seq_id;
    hdr.flags = IPC_FRAME_FLAG_HAS_FD;

    uint8_t pkt[sizeof(hdr) + sizeof(*meta)];
    memcpy(pkt, &hdr, sizeof(hdr));
    memcpy(pkt + sizeof(hdr), meta, sizeof(*meta));

    union {
        struct cmsghdr align;
        unsigned char  buf[64];
    } ctrl;
    if (CMSG_SPACE(sizeof(int)) > sizeof(ctrl.buf)) {
        return -1;
    }

    size_t off = 0;
    while (off < sizeof(pkt)) {
        struct iovec iov;
        iov.iov_base = pkt + off;
        iov.iov_len = sizeof(pkt) - off;

        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1u;

        if (off == 0) {
            memset(&ctrl, 0, sizeof(ctrl));
            msg.msg_control = ctrl.buf;
            msg.msg_controllen = CMSG_SPACE(sizeof(int));
            struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
            if (!cm) return -1;
            cm->cmsg_level = SOL_SOCKET;
            cm->cmsg_type = SCM_RIGHTS;
            cm->cmsg_len = CMSG_LEN(sizeof(int));
            memcpy(CMSG_DATA(cm), &asset_fd, sizeof(asset_fd));
        }

        ssize_t n = sendmsg(sock_fd, &msg, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

/* ---- CLI ---- */

static int parse_u32(const char *s, uint32_t *out) {
    if (!s || !*s) return -1;
    uint64_t v = 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return -1;
        v = v * 10u + (uint64_t)(*p - '0');
        if (v > UINT32_MAX) return -1;
    }
    *out = (uint32_t)v;
    return 0;
}

static int parse_args(int argc, char **argv, ki_opt_t *opt) {
    opt->in_path = "-";
    opt->surec_id = 1u;
    opt->asset_id = 1u;
    opt->mw = 1024u;
    opt->mh = 1024u;
    opt->seq_id = 1u;
    opt->sock_fd = -1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--in") == 0 && i + 1 < argc) {
            opt->in_path = argv[++i];
        } else if (strcmp(argv[i], "--surec-id") == 0 && i + 1 < argc) {
            if (parse_u32(argv[++i], &opt->surec_id) != 0) return -1;
        } else if (strcmp(argv[i], "--asset-id") == 0 && i + 1 < argc) {
            if (parse_u32(argv[++i], &opt->asset_id) != 0) return -1;
        } else if (strcmp(argv[i], "--max-w") == 0 && i + 1 < argc) {
            if (parse_u32(argv[++i], &opt->mw) != 0 || opt->mw == 0 || opt->mw > KR_IMG_MAX_DIM) return -1;
        } else if (strcmp(argv[i], "--max-h") == 0 && i + 1 < argc) {
            if (parse_u32(argv[++i], &opt->mh) != 0 || opt->mh == 0 || opt->mh > KR_IMG_MAX_DIM) return -1;
        } else if (strcmp(argv[i], "--seq-id") == 0 && i + 1 < argc) {
            if (parse_u32(argv[++i], &opt->seq_id) != 0) return -1;
        } else if (strcmp(argv[i], "--sock-fd") == 0 && i + 1 < argc) {
            uint32_t v = 0;
            if (parse_u32(argv[++i], &v) != 0 || v > 1000000u) return -1;
            opt->sock_fd = (int)v;
        } else {
            return -1;
        }
    }
    return 0;
}

int main(int argc, char **argv) {
    static const uint8_t png_sig[8] = { 0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au };
    ki_opt_t opt;
    if (parse_args(argc, argv, &opt) != 0) {
        fprintf(stderr, "Kullanim: %s [--in PATH|-] [--surec-id N] [--asset-id N] "
                        "[--max-w N] [--max-h N] [--seq-id N] [--sock-fd FD]\n",
                argc > 0 ? argv[0] : "kirginc-img");
        return 2;
    }

    FILE *fp = stdin;
    if (strcmp(opt.in_path, "-") != 0) {
        fp = fopen(opt.in_path, "rb");
        if (!fp) {
            fprintf(stderr, "ERR open: %s\n", strerror(errno));
            return 1;
        }
    }

    struct timespec t0, t1;
    (void)clock_gettime(CLOCK_MONOTONIC, &t0);

    ki_st_t st;
    memset(&st, 0, sizeof(st));
    st.fp = fp;
    st.len = fread(st.pre, 1u, sizeof(st.pre), fp);

    ki_res_t res;
    memset(&res, 0, sizeof(res));
    ipc_asset_ready_t meta;
    memset(&meta, 0, sizeof(meta));
    int asset_fd = -1;
    int rc = -1;

    if (st.len >= 3u && st.pre[0] == 0xFFu && st.pre[1] == 0xD8u && st.pre[2] == 0xFFu) {
        rc = decode_jpeg(&st, &opt, &asset_fd, &meta, &res);
    } else if (st.len == 8u && memcmp(st.pre, png_sig, 8u) == 0) {
        rc = decode_png(&st, &opt, &asset_fd, &meta, &res);
    } else {
        fprintf(stderr, "ERR unsupported format\n");
    }

    if (fp != stdin) {
        fclose(fp);
    }

    if (rc != 0 || km_validate_asset_fd(asset_fd, &meta) != 0) {
        if (asset_fd >= 0) close(asset_fd);
        fprintf(stderr, "ERR decode fmt=%s action=%s src=%ux%u coeff=%llu\n",
                fmt_name(res.fmt), act_name(res.action),
                res.sw, res.sh, (unsigned long long)res.coeff_bytes);
        return 1;
    }

    int seals = fcntl(asset_fd, F_GET_SEALS);
    if (opt.sock_fd >= 0) {
        if (send_asset_ipc(opt.sock_fd, opt.seq_id, &meta, asset_fd) != 0) {
            close(asset_fd);
            fprintf(stderr, "ERR ipc sendmsg: %s\n", strerror(errno));
            return 1;
        }
    }
    close(asset_fd);

    (void)clock_gettime(CLOCK_MONOTONIC, &t1);
    printf("OK fmt=%s action=%s src=%ux%u out=%ux%u bytes=%u seals=0x%x ms=%.2f\n",
           fmt_name(res.fmt), act_name(res.action),
           res.sw, res.sh, res.ow, res.oh, meta.byte_len,
           (unsigned)(seals >= 0 ? seals : 0), elapsed_ms(&t0, &t1));
    return 0;
}
