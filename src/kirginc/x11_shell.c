#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../../include/display_list_v1.h"
#include "../../include/kirginc_ipc_v1.h"

#include <cairo/cairo.h>
#include <cairo/cairo-ft.h>
#include <errno.h>
#include <fcntl.h>
#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <hb.h>
#include <hb-ft.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <X11/extensions/XShm.h>

#ifndef F_GET_SEALS
#define F_GET_SEALS   1034
#define F_SEAL_SEAL   0x0001
#define F_SEAL_SHRINK 0x0002
#define F_SEAL_GROW   0x0004
#define F_SEAL_WRITE  0x0008
#endif
#ifndef MSG_CMSG_CLOEXEC
#define MSG_CMSG_CLOEXEC 0
#endif

#include "asset_store.h"

#define TOP_H   38
#define MAX_URL 2048

typedef struct {
    FT_Face ft;
    hb_font_t *hb;
    cairo_font_face_t *cf;
} fslot_t;

typedef struct {
    int mfd;
    const uint8_t *map;
    size_t sz;
    dl_header_t hdr;
    int valid;
} dl_view_t;

typedef struct {
    Display *dpy;
    int scr;
    Window win;
    GC gc;
    Atom wm_del;
    int w, h;
    int use_shm, shm_att;
    XShmSegmentInfo si;
    XImage *img;
    unsigned char *fb;
    cairo_surface_t *surf;
    cairo_t *cr;
    FT_Library ftlib;
    fslot_t fonts[4];
    hb_buffer_t *hbbuf;
    cairo_glyph_t *glyphs;
    size_t gcap;
    char *tmp;
    size_t tcap;
    dl_view_t dl;
    kr_asset_store_t assets;
    uint32_t surec_id;
    int32_t scroll_y;
    int url_focus, dirty, loading;
    char cur_url[MAX_URL];
    char edit_url[MAX_URL];
    size_t edit_len;
    char title[512];
} app_t;

static int g_xerr = 0;
static int on_xerr(Display *d, XErrorEvent *e) {
    (void)d;
    (void)e;
    g_xerr = 1;
    return 0;
}

static void copy_n(char *dst, size_t cap, const char *src, size_t len) {
    if (!cap) return;
    if (len >= cap) len = cap - 1;
    if (len) memcpy(dst, src, len);
    dst[len] = '\0';
}

static void copy_s(char *dst, size_t cap, const char *src) {
    copy_n(dst, cap, src, strlen(src));
}

static void app_n(char *dst, size_t cap, const char *src, size_t len) {
    if (!cap) return;
    size_t cur = strlen(dst);
    if (cur >= cap - 1) return;
    size_t rem = cap - 1 - cur;
    if (len > rem) len = rem;
    if (len) memcpy(dst + cur, src, len);
    dst[cur + len] = '\0';
}

static int in_bounds(uint64_t off, uint64_t len, uint64_t total) {
    return off <= total && len <= total - off;
}

static int ipc_send(int fd, uint32_t ty, uint32_t seq, const void *p, uint32_t len) {
    ipc_frame_hdr_t hdr = { ty, len, seq, 0u };
    const uint8_t *hp = (const uint8_t *)&hdr;
    const uint8_t *pp = (const uint8_t *)p;
    size_t hr = sizeof(hdr), pr = len;
    while (hr || pr) {
        struct iovec iov[2];
        int n = 0;
        if (hr) { iov[n].iov_base = (void *)hp; iov[n++].iov_len = hr; }
        if (pr) { iov[n].iov_base = (void *)pp; iov[n++].iov_len = pr; }
        struct msghdr m;
        memset(&m, 0, sizeof(m));
        m.msg_iov = iov;
        m.msg_iovlen = (size_t)n;
        ssize_t r = sendmsg(fd, &m, MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        size_t left = (size_t)r;
        if (hr) {
            size_t s = left < hr ? left : hr;
            hp += s; hr -= s; left -= s;
        }
        if (left && pr) {
            size_t s = left < pr ? left : pr;
            pp += s; pr -= s;
        }
    }
    return 0;
}

static int recv_all(int fd, uint8_t *buf, size_t len, int *got_fd) {
    size_t got = 0;
    union {
        char b[CMSG_SPACE(sizeof(int) * 2)];
        struct cmsghdr a;
    } cu;
    while (got < len) {
        struct iovec iov = { buf + got, len - got };
        memset(&cu, 0, sizeof(cu));
        struct msghdr m;
        memset(&m, 0, sizeof(m));
        m.msg_iov = &iov;
        m.msg_iovlen = 1;
        m.msg_control = cu.b;
        m.msg_controllen = sizeof(cu.b);
        ssize_t n = recvmsg(fd, &m, MSG_CMSG_CLOEXEC);
        if (n == 0) return got ? -1 : 0;
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
                c->cmsg_len >= CMSG_LEN(0)) {
                size_t nf = ((size_t)c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                const unsigned char *d = CMSG_DATA(c);
                for (size_t i = 0; i < nf; i++) {
                    int rfd = -1;
                    memcpy(&rfd, d + i * sizeof(int), sizeof(int));
                    if (got_fd && *got_fd < 0) *got_fd = rfd;
                    else if (rfd >= 0) close(rfd);
                }
            }
        }
        got += (size_t)n;
    }
    return 1;
}

static int ipc_recv(int fd, ipc_frame_hdr_t *hdr, uint8_t *buf, size_t cap, int *got_fd) {
    if (got_fd) *got_fd = -1;
    int r = recv_all(fd, (uint8_t *)hdr, sizeof(*hdr), got_fd);
    if (r <= 0) return r;
    if (hdr->payload_len > cap || hdr->payload_len > IPC_MAX_CTRL_PAYLOAD) {
        if (got_fd && *got_fd >= 0) { close(*got_fd); *got_fd = -1; }
        return -1;
    }
    if (hdr->payload_len && recv_all(fd, buf, hdr->payload_len, got_fd) <= 0) {
        if (got_fd && *got_fd >= 0) { close(*got_fd); *got_fd = -1; }
        return -1;
    }
    buf[hdr->payload_len] = '\0';
    return 1;
}

static void dl_release(dl_view_t *v) {
    if (v->map && v->map != MAP_FAILED) munmap((void *)v->map, v->sz);
    if (v->mfd >= 0) close(v->mfd);
    memset(v, 0, sizeof(*v));
    v->mfd = -1;
}

static int dl_load(int mfd, uint32_t expected_len, dl_view_t *out) {
    int want = F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;
    int seals = fcntl(mfd, F_GET_SEALS);
    struct stat st;
    if (seals < 0 || (seals & want) != want) return -1;
    if (fstat(mfd, &st) != 0 || st.st_size < (off_t)sizeof(dl_header_t) ||
        (uint64_t)st.st_size != (uint64_t)expected_len) return -1;
    size_t sz = (size_t)st.st_size;
    const uint8_t *map = mmap(NULL, sz, PROT_READ, MAP_SHARED, mfd, 0);
    if (map == MAP_FAILED) return -1;
    dl_header_t h;
    memcpy(&h, map, sizeof(h));
    if (h.magic != DL_V1_MAGIC || h.version_major != DL_V1_VERSION_MAJOR ||
        !in_bounds(h.text_off, h.text_len, sz) ||
        !in_bounds(h.urls_off, h.urls_len, sz) ||
        !in_bounds(h.styles_off, (uint64_t)h.styles_count * sizeof(dl_style_t), sz) ||
        !in_bounds(h.cmds_off, (uint64_t)h.cmds_count * sizeof(dl_cmd_t), sz) ||
        !in_bounds(h.hits_off, (uint64_t)h.hits_count * sizeof(dl_hit_region_t), sz) ||
        !in_bounds(h.links_off, (uint64_t)h.links_count * sizeof(dl_link_url_t), sz) ||
        (h.assets_count > 0u && !in_bounds(h.assets_off, (uint64_t)h.assets_count * sizeof(dl_asset_ref_t), sz))) {
        munmap((void *)map, sz);
        return -1;
    }
    const dl_cmd_t *cmds = (const dl_cmd_t *)(map + h.cmds_off);
    const dl_hit_region_t *hits = (const dl_hit_region_t *)(map + h.hits_off);
    const dl_link_url_t *links = (const dl_link_url_t *)(map + h.links_off);
    for (uint32_t i = 0; i < h.cmds_count; i++) {
        if (cmds[i].cmd_type == DL_CMD_DRAW_TEXT) {
            const dl_draw_text_t *dt = &cmds[i].data.text;
            if (dt->style_id >= h.styles_count ||
                !in_bounds(dt->utf8_offset, dt->utf8_len, h.text_len)) {
                munmap((void *)map, sz);
                return -1;
            }
        } else if (cmds[i].cmd_type == DL_CMD_LANG_HINT &&
                   !in_bounds(cmds[i].data.lang.lang_utf8_offset,
                              cmds[i].data.lang.lang_utf8_len, h.text_len)) {
            munmap((void *)map, sz);
            return -1;
        } else if (cmds[i].cmd_type == DL_CMD_DRAW_ASSET) {
            const dl_draw_asset_t *da = &cmds[i].data.asset;
            if (da->asset_id == DL_NO_ASSET || da->rect.w < 0 || da->rect.h < 0) {
                munmap((void *)map, sz);
                return -1;
            }
        }
    }
    for (uint32_t i = 0; i < h.hits_count; i++) {
        if (hits[i].link_id >= h.links_count) { munmap((void *)map, sz); return -1; }
    }
    for (uint32_t i = 0; i < h.links_count; i++) {
        if (!in_bounds(links[i].url_offset, links[i].url_len, h.urls_len)) {
            munmap((void *)map, sz);
            return -1;
        }
    }
    dl_release(out);
    out->mfd = mfd;
    out->map = map;
    out->sz = sz;
    out->hdr = h;
    out->valid = 1;
    return 0;
}

static int font_open(FT_Library lib, const char *desc, fslot_t *s) {
    FcPattern *pat = FcNameParse((const FcChar8 *)desc);
    if (!pat) return -1;
    FcConfigSubstitute(NULL, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult res = FcResultNoMatch;
    FcPattern *m = FcFontMatch(NULL, pat, &res);
    FcPatternDestroy(pat);
    if (!m) return -1;
    FcChar8 *file = NULL;
    int idx = 0;
    int ok = FcPatternGetString(m, FC_FILE, 0, &file) == FcResultMatch &&
             FcPatternGetInteger(m, FC_INDEX, 0, &idx) == FcResultMatch &&
             FT_New_Face(lib, (const char *)file, idx, &s->ft) == 0;
    if (ok) {
        s->hb = hb_ft_font_create_referenced(s->ft);
        s->cf = cairo_ft_font_face_create_for_ft_face(s->ft, 0);
    }
    FcPatternDestroy(m);
    return (ok && s->hb && s->cf) ? 0 : -1;
}

static void fb_free(app_t *a) {
    if (a->cr) { cairo_destroy(a->cr); a->cr = NULL; }
    if (a->surf) { cairo_surface_destroy(a->surf); a->surf = NULL; }
    if (a->shm_att) {
        XShmDetach(a->dpy, &a->si);
        XSync(a->dpy, False);
        a->shm_att = 0;
    }
    if (a->si.shmaddr && a->si.shmaddr != (char *)-1) {
        shmdt(a->si.shmaddr);
        a->si.shmaddr = NULL;
    }
    if (a->img) {
        if (a->use_shm) a->img->data = NULL;
        XDestroyImage(a->img);
        a->img = NULL;
    }
    a->fb = NULL;
    a->use_shm = 0;
}

static int fb_init(app_t *a, int w, int h) {
    fb_free(a);
    a->w = w < 120 ? 120 : w;
    a->h = h < 120 ? 120 : h;
    Visual *vis = DefaultVisual(a->dpy, a->scr);
    int depth = DefaultDepth(a->dpy, a->scr);
    size_t sz = (size_t)a->w * (size_t)a->h * 4u;
    if (XShmQueryExtension(a->dpy)) {
        XImage *im = XShmCreateImage(a->dpy, vis, (unsigned)depth, ZPixmap, NULL,
                                     &a->si, (unsigned)a->w, (unsigned)a->h);
        int sid = im ? shmget(IPC_PRIVATE, sz, IPC_CREAT | 0600) : -1;
        char *addr = sid >= 0 ? (char *)shmat(sid, NULL, 0) : (char *)-1;
        if (sid >= 0) shmctl(sid, IPC_RMID, NULL);
        if (im && addr != (char *)-1) {
            a->si.shmid = sid;
            a->si.shmaddr = addr;
            a->si.readOnly = False;
            im->data = addr;
            g_xerr = 0;
            int (*old)(Display *, XErrorEvent *) = XSetErrorHandler(on_xerr);
            Status ok = XShmAttach(a->dpy, &a->si);
            XSync(a->dpy, False);
            XSetErrorHandler(old);
            if (ok && !g_xerr) {
                a->img = im;
                a->fb = (unsigned char *)addr;
                a->use_shm = a->shm_att = 1;
            } else {
                shmdt(addr);
                a->si.shmaddr = NULL;
            }
        }
        if (im && !a->img) {
            im->data = NULL;
            XDestroyImage(im);
        }
    }
    if (!a->img) {
        a->fb = calloc(1, sz);
        if (!a->fb) return -1;
        a->img = XCreateImage(a->dpy, vis, (unsigned)depth, ZPixmap, 0,
                              (char *)a->fb, (unsigned)a->w, (unsigned)a->h, 32, a->w * 4);
        if (!a->img) {
            free(a->fb);
            a->fb = NULL;
            return -1;
        }
    }
    a->surf = cairo_image_surface_create_for_data(a->fb, CAIRO_FORMAT_RGB24,
                                                  a->w, a->h, a->w * 4);
    a->cr = cairo_create(a->surf);
    return (a->surf && a->cr) ? 0 : -1;
}

static void set_argb(cairo_t *cr, uint32_t c) {
    cairo_set_source_rgba(cr, ((c >> 16) & 255u) / 255.0, ((c >> 8) & 255u) / 255.0,
                          (c & 255u) / 255.0, ((c >> 24) & 255u) / 255.0);
}

static void draw_text(app_t *a, fslot_t *f, uint32_t px, uint32_t sflags,
                      uint32_t tflags, hb_language_t lang, uint32_t fg,
                      const uint8_t *s, uint32_t len, double x, double top_y) {
    if (!f->ft || !len) return;
    size_t need = (size_t)len * 4u + 1u, tlen = 0;
    if (need > a->tcap) {
        char *n = realloc(a->tmp, need);
        if (!n) return;
        a->tmp = n;
        a->tcap = need;
    }
    for (uint32_t i = 0; i < len; i++) {
        if (s[i] == '\r') continue;
        if (s[i] == 0xEFu && i + 2u < len && s[i + 1] == 0xBBu && s[i + 2] == 0xBFu) {
            i += 2u;
            continue;
        }
        if (s[i] == '\t') {
            memset(a->tmp + tlen, ' ', 4);
            tlen += 4;
            continue;
        }
        a->tmp[tlen++] = (char)s[i];
    }
    if (!tlen) return;
    if (px < 8u) px = 8u;
    FT_Set_Pixel_Sizes(f->ft, 0, px);
    hb_ft_font_changed(f->hb);
    hb_buffer_clear_contents(a->hbbuf);
    hb_buffer_add_utf8(a->hbbuf, a->tmp, (int)tlen, 0, (int)tlen);
    hb_buffer_set_direction(a->hbbuf,
                            (tflags & DL_TEXT_FLAG_RTL) ? HB_DIRECTION_RTL : HB_DIRECTION_LTR);
    if (lang) hb_buffer_set_language(a->hbbuf, lang);
    hb_buffer_guess_segment_properties(a->hbbuf);
    hb_shape(f->hb, a->hbbuf, NULL, 0);

    unsigned int ng = 0;
    hb_glyph_info_t *inf = hb_buffer_get_glyph_infos(a->hbbuf, &ng);
    hb_glyph_position_t *pos = hb_buffer_get_glyph_positions(a->hbbuf, &ng);
    if (!ng) return;
    if (ng > a->gcap) {
        cairo_glyph_t *g = realloc(a->glyphs, ng * sizeof(*g));
        if (!g) return;
        a->glyphs = g;
        a->gcap = ng;
    }
    double asc = f->ft->size->metrics.ascender > 0
        ? (double)f->ft->size->metrics.ascender / 64.0 : (double)px * 0.85;
    double pen_x = x, base_y = top_y + asc, pen_y = base_y;
    for (unsigned int i = 0; i < ng; i++) {
        a->glyphs[i].index = inf[i].codepoint;
        a->glyphs[i].x = pen_x + (double)pos[i].x_offset / 64.0;
        a->glyphs[i].y = pen_y - (double)pos[i].y_offset / 64.0;
        pen_x += (double)pos[i].x_advance / 64.0;
        pen_y -= (double)pos[i].y_advance / 64.0;
    }
    cairo_set_font_face(a->cr, f->cf);
    cairo_set_font_size(a->cr, (double)px);
    set_argb(a->cr, fg);
    cairo_show_glyphs(a->cr, a->glyphs, (int)ng);
    if ((sflags & DL_STYLE_FLAG_UNDERLINE) && pen_x > x) {
        cairo_set_line_width(a->cr, 1.0);
        cairo_move_to(a->cr, x, base_y + 2.0);
        cairo_line_to(a->cr, pen_x, base_y + 2.0);
        cairo_stroke(a->cr);
    }
}

static void render(app_t *a) {
    cairo_t *cr = a->cr;
    int vh = a->h - TOP_H;
    int32_t max_s = (a->dl.valid && (int32_t)a->dl.hdr.content_height > vh)
        ? (int32_t)a->dl.hdr.content_height - vh : 0;
    if (a->scroll_y < 0) a->scroll_y = 0;
    if (a->scroll_y > max_s) a->scroll_y = max_s;

    set_argb(cr, 0xFFFFFFFFu);
    cairo_paint(cr);

    if (a->dl.valid) {
        const dl_header_t *h = &a->dl.hdr;
        const uint8_t *text = a->dl.map + h->text_off;
        const dl_style_t *styles = (const dl_style_t *)(a->dl.map + h->styles_off);
        const dl_cmd_t *cmds = (const dl_cmd_t *)(a->dl.map + h->cmds_off);
        hb_language_t lang = hb_language_from_string("tr", 2);
        int clip_depth = 0;

        cairo_save(cr);
        cairo_rectangle(cr, 0, TOP_H, a->w, vh);
        cairo_clip(cr);

        for (uint32_t i = 0; i < h->cmds_count; i++) {
            const dl_cmd_t *c = &cmds[i];
            if (c->cmd_type == DL_CMD_LANG_HINT) {
                if (c->data.lang.lang_utf8_len > 0) {
                    lang = hb_language_from_string(
                        (const char *)(text + c->data.lang.lang_utf8_offset),
                        (int)c->data.lang.lang_utf8_len);
                }
            } else if (c->cmd_type == DL_CMD_PUSH_CLIP) {
                cairo_save(cr);
                cairo_rectangle(cr, c->data.clip_rect.x,
                                c->data.clip_rect.y - a->scroll_y + TOP_H,
                                c->data.clip_rect.w, c->data.clip_rect.h);
                cairo_clip(cr);
                clip_depth++;
            } else if (c->cmd_type == DL_CMD_POP_CLIP) {
                if (clip_depth > 0) { cairo_restore(cr); clip_depth--; }
            } else if (c->cmd_type == DL_CMD_FILL_RECT || c->cmd_type == DL_CMD_STROKE_RECT) {
                const dl_rect_cmd_t *r = &c->data.rect_cmd;
                double ry = (double)(r->rect.y - a->scroll_y + TOP_H);
                if (ry + r->rect.h < TOP_H - 16 || ry > a->h + 16) continue;
                set_argb(cr, r->argb);
                cairo_rectangle(cr, r->rect.x, ry, r->rect.w, r->rect.h);
                if (c->cmd_type == DL_CMD_FILL_RECT) {
                    cairo_fill(cr);
                } else {
                    cairo_set_line_width(cr, r->line_width ? r->line_width : 1);
                    cairo_stroke(cr);
                }
            } else if (c->cmd_type == DL_CMD_DRAW_TEXT) {
                const dl_draw_text_t *dt = &c->data.text;
                double ty = (double)(dt->y - a->scroll_y + TOP_H);
                if (ty > a->h + 64 || ty + 64 < TOP_H) continue;
                const dl_style_t *st = &styles[dt->style_id];
                int slot = (st->style_flags & DL_STYLE_FLAG_MONO) ? 3
                         : (st->style_flags & DL_STYLE_FLAG_BOLD) ? 1
                         : (st->style_flags & DL_STYLE_FLAG_ITALIC) ? 2 : 0;
                draw_text(a, &a->fonts[slot], st->font_size_px, st->style_flags,
                          dt->flags, lang, st->fg_argb, text + dt->utf8_offset,
                          dt->utf8_len, (double)dt->x, ty);
            } else if (c->cmd_type == DL_CMD_DRAW_ASSET) {
                const dl_draw_asset_t *da = &c->data.asset;
                double dy = (double)(da->rect.y - a->scroll_y + TOP_H);
                if (da->rect.w <= 0 || da->rect.h <= 0 ||
                    dy + da->rect.h < TOP_H - 16 || dy > a->h + 16) continue;
                if (kr_asset_draw(&a->assets, cr, a->surec_id, da->asset_id,
                                  (double)da->rect.x, dy,
                                  (double)da->rect.w, (double)da->rect.h) != 0) {
                    set_argb(cr, 0xFFF1F5F9u);
                    cairo_rectangle(cr, da->rect.x, dy, da->rect.w, da->rect.h);
                    cairo_fill_preserve(cr);
                    set_argb(cr, 0xFFCBD5E1u);
                    cairo_set_line_width(cr, 1.0);
                    cairo_stroke(cr);
                }
            }
        }
        while (clip_depth-- > 0) cairo_restore(cr);

        if (max_s > 0 && vh > 0) {
            double th = ((double)vh / (double)h->content_height) * vh;
            if (th < 24.0) th = 24.0;
            double ty = TOP_H + (a->scroll_y / (double)max_s) * (vh - th);
            set_argb(cr, 0x8094A3B8u);
            cairo_rectangle(cr, a->w - 7, ty, 5, th);
            cairo_fill(cr);
        }
        cairo_restore(cr);
    }

    set_argb(cr, 0xFFF1F5F9u);
    cairo_rectangle(cr, 0, 0, a->w, TOP_H);
    cairo_fill(cr);
    set_argb(cr, 0xFFCBD5E1u);
    cairo_rectangle(cr, 0, TOP_H - 1, a->w, 1);
    cairo_fill(cr);
    set_argb(cr, 0xFFFFFFFFu);
    cairo_rectangle(cr, 8, 7, 26, 24);
    cairo_rectangle(cr, 40, 7, 26, 24);
    cairo_fill(cr);
    cairo_rectangle(cr, 74, 7, a->w - 84 > 40 ? a->w - 84 : 40, 24);
    cairo_fill_preserve(cr);
    set_argb(cr, a->url_focus ? 0xFF0B57D0u : 0xFFCBD5E1u);
    cairo_set_line_width(cr, a->url_focus ? 1.5 : 1.0);
    cairo_stroke(cr);

    hb_language_t ui_lang = hb_language_from_string("tr", 2);
    draw_text(a, &a->fonts[0], 15, 0, 0, ui_lang, 0xFF1E293Bu,
              (const uint8_t *)"\xe2\x86\x90", 3, 13, 10);
    draw_text(a, &a->fonts[0], 15, 0, 0, ui_lang, 0xFF1E293Bu,
              (const uint8_t *)"\xe2\x86\xbb", 3, 46, 10);
    const char *shown = a->url_focus ? a->edit_url : (a->cur_url[0] ? a->cur_url : "URL...");
    cairo_save(cr);
    cairo_rectangle(cr, 78, 7, a->w - 94 > 20 ? a->w - 94 : 20, 24);
    cairo_clip(cr);
    draw_text(a, &a->fonts[0], 13, 0, 0, ui_lang, 0xFF0F172Au,
              (const uint8_t *)shown, (uint32_t)strlen(shown), 80, 11);
    cairo_restore(cr);

    cairo_surface_flush(a->surf);
    if (a->use_shm) {
        XShmPutImage(a->dpy, a->win, a->gc, a->img, 0, 0, 0, 0,
                     (unsigned)a->w, (unsigned)a->h, False);
        XSync(a->dpy, False);
    } else {
        XPutImage(a->dpy, a->win, a->gc, a->img, 0, 0, 0, 0,
                  (unsigned)a->w, (unsigned)a->h);
        XFlush(a->dpy);
    }
    a->dirty = 0;
}

static void set_title(app_t *a, const char *note) {
    char buf[640];
    buf[0] = '\0';
    if (a->loading) app_n(buf, sizeof(buf), "[...] ", 6);
    const char *t = a->title[0] ? a->title : "Kirlangic";
    app_n(buf, sizeof(buf), t, strlen(t));
    if (note && note[0]) app_n(buf, sizeof(buf), note, strlen(note));
    app_n(buf, sizeof(buf), " - Kirlangic", 12);
    XStoreName(a->dpy, a->win, buf);
}

static void resolve_url(const char *base, const char *rel, char *out, size_t cap) {
    if (strstr(rel, "://")) { copy_s(out, cap, rel); return; }
    const char *sep = strstr(base, "://");
    if (!sep) { copy_s(out, cap, rel); return; }
    if (rel[0] == '/' && rel[1] == '/') {
        copy_n(out, cap, base, (size_t)(sep - base));
        app_n(out, cap, ":", 1);
        app_n(out, cap, rel, strlen(rel));
        return;
    }
    const char *p = strchr(sep + 3, '/');
    size_t origin = p ? (size_t)(p - base) : strlen(base);
    if (rel[0] == '/') {
        copy_n(out, cap, base, origin);
        app_n(out, cap, rel, strlen(rel));
        return;
    }
    const char *sl = strrchr(sep + 3, '/');
    size_t dir = sl ? (size_t)(sl - base + 1) : origin;
    copy_n(out, cap, base, dir);
    if (!sl) app_n(out, cap, "/", 1);
    app_n(out, cap, rel, strlen(rel));
}

static void send_metrics_table(app_t *a, int fd, uint32_t *seq) {
    uint8_t pay[sizeof(ipc_metrics_table_hdr_t) +
                IPC_METRICS_SLOTS * IPC_METRICS_CP_COUNT * sizeof(uint16_t)];
    ipc_metrics_table_hdr_t th;
    th.em_scale = (uint16_t)IPC_METRICS_EM_SCALE;
    th.cp_count = (uint16_t)IPC_METRICS_CP_COUNT;
    th.slots = (uint16_t)IPC_METRICS_SLOTS;
    th.reserved = 0u;
    memcpy(pay, &th, sizeof(th));

    size_t off = sizeof(th);
    for (uint32_t s = 0; s < IPC_METRICS_SLOTS; s++) {
        fslot_t *f = &a->fonts[s];
        if (f->ft) FT_Set_Pixel_Sizes(f->ft, 0, 64u);
        for (uint32_t idx = 0; idx < IPC_METRICS_CP_COUNT; idx++) {
            uint32_t cp = ipc_metrics_idx_to_cp(idx);
            uint16_t adv = (uint16_t)IPC_METRICS_MISSING;
            if (cp == 0x00ADu) {
                adv = 0u;
            } else if (f->ft) {
                FT_UInt gid = FT_Get_Char_Index(f->ft, (FT_ULong)cp);
                if (gid == 0u && cp == 0x00A0u)
                    gid = FT_Get_Char_Index(f->ft, 0x0020u);
                if (gid != 0u && FT_Load_Glyph(f->ft, gid, FT_LOAD_DEFAULT) == 0) {
                    FT_Pos ax = f->ft->glyph->advance.x;
                    if (ax <= 0) {
                        adv = 0u;
                    } else {
                        uint64_t v = ((uint64_t)ax + 2u) / 4u;
                        adv = v >= IPC_METRICS_MISSING
                            ? (uint16_t)(IPC_METRICS_MISSING - 1u) : (uint16_t)v;
                    }
                }
            }
            memcpy(pay + off, &adv, sizeof(adv));
            off += sizeof(adv);
        }
    }
    ipc_send(fd, IPC_MSG_METRICS_TABLE_INIT, (*seq)++, pay, (uint32_t)sizeof(pay));
}

static void handle_measure_text(app_t *a, int fd, uint32_t seq_id,
                                const uint8_t *buf, uint32_t pay_len) {
    if (pay_len < sizeof(ipc_measure_req_hdr_t) || !a->hbbuf) return;
    ipc_measure_req_hdr_t rh;
    memcpy(&rh, buf, sizeof(rh));
    if (rh.item_count > IPC_MEASURE_MAX_ITEMS) return;
    size_t text_base_off = sizeof(rh) + (size_t)rh.item_count * sizeof(ipc_measure_item_t);
    if (text_base_off > pay_len || rh.total_text_bytes > pay_len - text_base_off) return;

    uint8_t resp[sizeof(ipc_measure_resp_hdr_t) + IPC_MEASURE_MAX_ITEMS * sizeof(uint32_t)];
    ipc_measure_resp_hdr_t oh;
    oh.item_count = rh.item_count;
    memcpy(resp, &oh, sizeof(oh));

    hb_language_t lang = hb_language_from_string("tr", 2);
    const uint8_t *tbase = buf + text_base_off;
    size_t roff = sizeof(oh);

    for (uint32_t i = 0; i < rh.item_count; i++) {
        ipc_measure_item_t it;
        memcpy(&it, buf + sizeof(rh) + (size_t)i * sizeof(it), sizeof(it));
        uint32_t wq6 = 0u;
        if (it.text_len > 0u &&
            (size_t)it.text_off <= rh.total_text_bytes &&
            (size_t)it.text_len <= rh.total_text_bytes - (size_t)it.text_off) {
            uint32_t slot = it.style_slot < IPC_METRICS_SLOTS ? it.style_slot : 0u;
            fslot_t *f = &a->fonts[slot];
            if (f->ft && f->hb) {
                size_t need = (size_t)it.text_len * 4u + 1u;
                size_t tlen = 0u;
                if (need > a->tcap) {
                    char *n = realloc(a->tmp, need);
                    if (n) { a->tmp = n; a->tcap = need; }
                }
                if (a->tcap >= need) {
                    const uint8_t *s = tbase + it.text_off;
                    for (uint32_t k = 0; k < it.text_len; k++) {
                        if (s[k] == '\r') continue;
                        if (s[k] == 0xEFu && k + 2u < it.text_len &&
                            s[k + 1] == 0xBBu && s[k + 2] == 0xBFu) {
                            k += 2u;
                            continue;
                        }
                        if (s[k] == '\t') {
                            memset(a->tmp + tlen, ' ', 4);
                            tlen += 4u;
                            continue;
                        }
                        a->tmp[tlen++] = (char)s[k];
                    }
                    if (tlen > 0u) {
                        uint32_t px = it.font_size_px < 8u ? 8u : it.font_size_px;
                        if (px > 128u) px = 128u;
                        FT_Set_Pixel_Sizes(f->ft, 0, px);
                        hb_ft_font_changed(f->hb);
                        hb_buffer_clear_contents(a->hbbuf);
                        hb_buffer_add_utf8(a->hbbuf, a->tmp, (int)tlen, 0, (int)tlen);
                        hb_buffer_set_direction(
                            a->hbbuf,
                            (it.flags & IPC_MEASURE_FLAG_RTL) ? HB_DIRECTION_RTL : HB_DIRECTION_LTR
                        );
                        hb_buffer_set_language(a->hbbuf, lang);
                        hb_buffer_guess_segment_properties(a->hbbuf);
                        hb_shape(f->hb, a->hbbuf, NULL, 0);

                        unsigned int ng = 0u;
                        hb_glyph_position_t *pos = hb_buffer_get_glyph_positions(a->hbbuf, &ng);
                        int64_t sum = 0;
                        for (unsigned int g = 0u; g < ng; g++) sum += (int64_t)pos[g].x_advance;
                        if (sum > 0) {
                            wq6 = (sum > (int64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)sum;
                        }
                    }
                }
            }
        }
        memcpy(resp + roff, &wq6, sizeof(wq6));
        roff += sizeof(wq6);
    }
    ipc_send(fd, IPC_MSG_MEASURE_TEXT, seq_id, resp, (uint32_t)roff);
}

static void navigate(app_t *a, int fd, uint32_t *seq, const char *url) {
    if (!url || !url[0]) return;
    a->loading = 1;
    a->dirty = 1;
    set_title(a, "");
    ipc_send(fd, IPC_MSG_LOAD_URL, (*seq)++, url, (uint32_t)strlen(url));
}

int main(int argc, char **argv) {
    const char *reader = argc > 1 ? argv[1] : "src/kirginc-reader/kirginc-reader";
    const char *start_url = argc > 2 ? argv[2] : "https://tr.wikipedia.org/wiki/Ankara";
    signal(SIGPIPE, SIG_IGN);

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        perror("socketpair");
        return 1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        close(sv[0]);
        close(sv[1]);
        return 1;
    }
    if (pid == 0) {
        close(sv[0]);
        int fl = fcntl(sv[1], F_GETFD);
        if (fl >= 0) fcntl(sv[1], F_SETFD, fl & ~FD_CLOEXEC);
        char fds[16];
        snprintf(fds, sizeof(fds), "%d", sv[1]);
        char *av[] = { (char *)reader, (char *)"--ipc-fd", fds, NULL };
        execv(reader, av);
        _exit(127);
    }
    close(sv[1]);
    int fd = sv[0], mfd = -1, run = 1, rc = 1;
    uint32_t seq = 1u;
    static uint8_t buf[IPC_MAX_CTRL_PAYLOAD + 1u];
    ipc_frame_hdr_t hdr;
    app_t a;
    memset(&a, 0, sizeof(a));
    a.dl.mfd = -1;
    a.surec_id = 1u;
    a.w = 960;
    a.h = 700;

    ipc_hello_t hi = { (uint16_t)IPC_V1_PROTO_MAJOR, (uint16_t)IPC_V1_PROTO_MINOR,
                       IPC_CAP_DISPLAY_LIST_V1 | IPC_CAP_MEMFD_ASSETS |
                       IPC_CAP_MEASURE_TEXT_BATCH | IPC_CAP_METRICS_TABLE |
                       IPC_CAP_SET_VISIBLE | IPC_CAP_CAPTURE_Y1,
                       1u, 0u };
    if (ipc_send(fd, IPC_MSG_HELLO, seq++, &hi, sizeof(hi)) != 0 ||
        ipc_recv(fd, &hdr, buf, IPC_MAX_CTRL_PAYLOAD, &mfd) <= 0 ||
        hdr.msg_type != IPC_MSG_HELLO || hdr.payload_len < sizeof(ipc_hello_t)) {
        fprintf(stderr, "HATA: HELLO basarisiz\n");
        goto out_ipc;
    }
    if (mfd >= 0) { close(mfd); mfd = -1; }
    ipc_hello_t rh;
    memcpy(&rh, buf, sizeof(rh));
    uint32_t peer_caps = rh.cap_mask;

    a.dpy = XOpenDisplay(NULL);
    if (!a.dpy) { fprintf(stderr, "HATA: DISPLAY acilamadi\n"); goto out_ipc; }
    a.scr = DefaultScreen(a.dpy);
    a.win = XCreateSimpleWindow(a.dpy, RootWindow(a.dpy, a.scr), 0, 0,
                                (unsigned)a.w, (unsigned)a.h, 0, 0, 0xFFFFFF);
    XSelectInput(a.dpy, a.win,
                 ExposureMask | StructureNotifyMask | KeyPressMask | ButtonPressMask);
    a.wm_del = XInternAtom(a.dpy, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(a.dpy, a.win, &a.wm_del, 1);
    a.gc = XCreateGC(a.dpy, a.win, 0, NULL);

    FcInit();
    if (FT_Init_FreeType(&a.ftlib) != 0) {
        fprintf(stderr, "HATA: FreeType init\n");
        goto out_x;
    }
    const char *fdesc[4] = {
        "sans-serif", "sans-serif:bold", "sans-serif:italic", "monospace"
    };
    for (int i = 0; i < 4; i++) {
        if (font_open(a.ftlib, fdesc[i], &a.fonts[i]) != 0 && i > 0)
            a.fonts[i] = a.fonts[0];
    }
    if (!a.fonts[0].ft || fb_init(&a, a.w, a.h) != 0) {
        fprintf(stderr, "HATA: font veya framebuffer hazirlanamadi\n");
        goto out_ft;
    }
    a.hbbuf = hb_buffer_create();
    if (peer_caps & IPC_CAP_METRICS_TABLE) send_metrics_table(&a, fd, &seq);
    XMapWindow(a.dpy, a.win);
    set_title(&a, "");

    ipc_viewport_t vp = { (uint32_t)a.w, (uint32_t)(a.h - TOP_H) };
    ipc_send(fd, IPC_MSG_SET_VIEWPORT, seq++, &vp, sizeof(vp));
    navigate(&a, fd, &seq, start_url);
    rc = 0;

    int xfd = ConnectionNumber(a.dpy);
    while (run) {
        while (XPending(a.dpy) > 0) {
            XEvent ev;
            XNextEvent(a.dpy, &ev);
            if (ev.type == ClientMessage && (Atom)ev.xclient.data.l[0] == a.wm_del) {
                run = 0;
                break;
            } else if (ev.type == Expose) {
                a.dirty = 1;
            } else if (ev.type == ConfigureNotify) {
                int nw = ev.xconfigure.width, nh = ev.xconfigure.height;
                while (XCheckTypedEvent(a.dpy, ConfigureNotify, &ev)) {
                    nw = ev.xconfigure.width;
                    nh = ev.xconfigure.height;
                }
                if ((nw != a.w || nh != a.h) && fb_init(&a, nw, nh) == 0) {
                    ipc_viewport_t nvp = {
                        (uint32_t)nw, (uint32_t)(nh > TOP_H ? nh - TOP_H : 120)
                    };
                    ipc_send(fd, IPC_MSG_SET_VIEWPORT, seq++, &nvp, sizeof(nvp));
                    a.dirty = 1;
                }
            } else if (ev.type == ButtonPress) {
                int mx = ev.xbutton.x, my = ev.xbutton.y;
                if (ev.xbutton.button == Button4) {
                    a.scroll_y -= 60;
                    a.dirty = 1;
                } else if (ev.xbutton.button == Button5) {
                    a.scroll_y += 60;
                    a.dirty = 1;
                } else if (ev.xbutton.button == Button1) {
                    if (my < TOP_H) {
                        if (mx >= 8 && mx <= 34) {
                            a.url_focus = 0;
                            a.loading = 1;
                            ipc_send(fd, IPC_MSG_GO_BACK, seq++, NULL, 0);
                        } else if (mx >= 40 && mx <= 66) {
                            a.url_focus = 0;
                            a.loading = 1;
                            ipc_send(fd, IPC_MSG_RELOAD, seq++, NULL, 0);
                        } else if (mx >= 74) {
                            a.url_focus = 1;
                            copy_s(a.edit_url, sizeof(a.edit_url), a.cur_url);
                            a.edit_len = strlen(a.edit_url);
                        }
                        a.dirty = 1;
                    } else if (a.dl.valid) {
                        a.url_focus = 0;
                        int32_t cx = mx, cy = my - TOP_H + a.scroll_y;
                        const dl_hit_region_t *hits =
                            (const dl_hit_region_t *)(a.dl.map + a.dl.hdr.hits_off);
                        const dl_link_url_t *links =
                            (const dl_link_url_t *)(a.dl.map + a.dl.hdr.links_off);
                        const uint8_t *urls = a.dl.map + a.dl.hdr.urls_off;
                        for (uint32_t i = 0; i < a.dl.hdr.hits_count; i++) {
                            const dl_rect_t *r = &hits[i].rect;
                            if (cx >= r->x && cx < r->x + r->w &&
                                cy >= r->y && cy < r->y + r->h) {
                                const dl_link_url_t *lk = &links[hits[i].link_id];
                                char raw[MAX_URL], dst[MAX_URL];
                                copy_n(raw, sizeof(raw),
                                       (const char *)(urls + lk->url_offset), lk->url_len);
                                if (raw[0] == '#') {
                                    if (!strcmp(raw, "#") || !strcmp(raw, "#top"))
                                        a.scroll_y = 0;
                                    set_title(&a, " [sayfa ici capa]");
                                } else {
                                    resolve_url(a.cur_url, raw, dst, sizeof(dst));
                                    navigate(&a, fd, &seq, dst);
                                }
                                a.dirty = 1;
                                break;
                            }
                        }
                    }
                }
            } else if (ev.type == KeyPress) {
                char kb[32];
                KeySym ks = 0;
                int kn = XLookupString(&ev.xkey, kb, 31, &ks, NULL);
                kb[kn] = '\0';
                if ((ev.xkey.state & ControlMask) && (ks == XK_l || ks == XK_L)) {
                    a.url_focus = 1;
                    copy_s(a.edit_url, sizeof(a.edit_url), a.cur_url);
                    a.edit_len = strlen(a.edit_url);
                    a.dirty = 1;
                } else if (a.url_focus) {
                    if (ks == XK_Escape) {
                        a.url_focus = 0;
                        a.dirty = 1;
                    } else if (ks == XK_Return) {
                        a.url_focus = 0;
                        a.edit_url[a.edit_len] = '\0';
                        navigate(&a, fd, &seq, a.edit_url);
                    } else if (ks == XK_BackSpace && a.edit_len) {
                        a.edit_url[--a.edit_len] = '\0';
                        a.dirty = 1;
                    } else if (kn > 0 && (unsigned char)kb[0] >= 32 &&
                               a.edit_len + (size_t)kn < MAX_URL - 1) {
                        memcpy(a.edit_url + a.edit_len, kb, (size_t)kn);
                        a.edit_len += (size_t)kn;
                        a.edit_url[a.edit_len] = '\0';
                        a.dirty = 1;
                    }
                } else {
                    if (ks == XK_Down || ks == XK_j) a.scroll_y += 48;
                    else if (ks == XK_Up || ks == XK_k) a.scroll_y -= 48;
                    else if (ks == XK_Page_Down || ks == XK_space)
                        a.scroll_y += a.h - TOP_H - 40;
                    else if (ks == XK_Page_Up) a.scroll_y -= a.h - TOP_H - 40;
                    else if (ks == XK_Home) a.scroll_y = 0;
                    else if (ks == XK_End) a.scroll_y = 0x3FFFFFFF;
                    else if (ks == XK_q) run = 0;
                    a.dirty = 1;
                }
            }
        }
        if (!run) break;
        if (a.dirty) render(&a);

        struct pollfd pf[2] = { { xfd, POLLIN, 0 }, { fd, POLLIN, 0 } };
        if (poll(pf, 2, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pf[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            if (ipc_recv(fd, &hdr, buf, IPC_MAX_CTRL_PAYLOAD, &mfd) <= 0) break;
            if (hdr.msg_type == IPC_MSG_URL_CHANGED) {
                kr_asset_clear_proc(&a.assets, a.surec_id);
                copy_s(a.cur_url, sizeof(a.cur_url), (const char *)buf);
                a.scroll_y = 0;
                a.dirty = 1;
            } else if (hdr.msg_type == IPC_MSG_TITLE_CHANGED) {
                copy_s(a.title, sizeof(a.title), (const char *)buf);
                set_title(&a, "");
            } else if (hdr.msg_type == IPC_MSG_DISPLAY_LIST_READY &&
                       mfd >= 0 && hdr.payload_len >= sizeof(ipc_display_list_ready_t)) {
                ipc_display_list_ready_t msg;
                memcpy(&msg, buf, sizeof(msg));
                if (dl_load(mfd, msg.dl_byte_len, &a.dl) == 0) {
                    mfd = -1;
                    a.dirty = 1;
                }
            } else if (hdr.msg_type == IPC_MSG_ASSET_READY &&
                       mfd >= 0 && hdr.payload_len >= sizeof(ipc_asset_ready_t)) {
                ipc_asset_ready_t am;
                memcpy(&am, buf, sizeof(am));
                if (am.key.surec_id == a.surec_id &&
                    kr_asset_put_memfd(&a.assets, mfd, &am) == 0) {
                    a.dirty = 1;
                }
            } else if (hdr.msg_type == IPC_MSG_MEASURE_TEXT) {
                handle_measure_text(&a, fd, hdr.seq_id, buf, hdr.payload_len);
            } else if (hdr.msg_type == IPC_MSG_LOAD_FINISHED) {
                a.loading = 0;
                set_title(&a, "");
            } else if (hdr.msg_type == IPC_MSG_LOAD_ERROR ||
                       hdr.msg_type == IPC_MSG_CERT_ERROR) {
                char note[128];
                a.loading = 0;
                copy_s(note, sizeof(note), " [HATA: ");
                app_n(note, sizeof(note), (const char *)buf,
                      strnlen((const char *)buf, 80));
                app_n(note, sizeof(note), "]", 1);
                set_title(&a, note);
            }
            if (mfd >= 0) { close(mfd); mfd = -1; }
        }
    }

    kr_asset_store_free(&a.assets);
    dl_release(&a.dl);
    fb_free(&a);
    if (a.hbbuf) hb_buffer_destroy(a.hbbuf);
out_ft:
    for (int i = 0; i < 4; i++) {
        int dup = 0;
        for (int j = 0; j < i; j++) {
            if (a.fonts[j].ft == a.fonts[i].ft) dup = 1;
        }
        if (!dup) {
            if (a.fonts[i].cf) cairo_font_face_destroy(a.fonts[i].cf);
            if (a.fonts[i].hb) hb_font_destroy(a.fonts[i].hb);
            if (a.fonts[i].ft) FT_Done_Face(a.fonts[i].ft);
        }
    }
    if (a.ftlib) FT_Done_FreeType(a.ftlib);
    free(a.glyphs);
    free(a.tmp);
out_x:
    if (a.gc) XFreeGC(a.dpy, a.gc);
    if (a.win) XDestroyWindow(a.dpy, a.win);
    if (a.dpy) XCloseDisplay(a.dpy);
out_ipc:
    if (mfd >= 0) close(mfd);
    close(fd);
    waitpid(pid, NULL, 0);
    return rc;
}
