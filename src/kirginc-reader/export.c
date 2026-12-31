#include "export.h"
#include "../../include/display_list_v1.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int write_all_fd(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t w = write(fd, p, len);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += (size_t)w;
        len -= (size_t)w;
    }
    return 0;
}

static int write_pad4_fd(int fd, size_t len, size_t *out_padded) {
    size_t rem = len & 3u;
    size_t pad = rem ? (4u - rem) : 0u;
    static const uint8_t z[4] = {0, 0, 0, 0};
    if (pad && write_all_fd(fd, z, pad) != 0) return -1;
    *out_padded = len + pad;
    return 0;
}

static int blk_is_heading(uint8_t k) {
    return k >= KR_KIND_H1 && k <= KR_KIND_H6;
}

static int is_ul_bullet(const char *s, uint32_t n) {
    return n >= 4u && (uint8_t)s[0] == 0xE2u && (uint8_t)s[1] == 0x80u &&
           (uint8_t)s[2] == 0xA2u && s[3] == ' ';
}

static int is_ol_prefix(const char *s, uint32_t n) {
    uint32_t i = 0;
    while (i < n && s[i] >= '0' && s[i] <= '9') i++;
    return i > 0 && i + 1u < n && s[i] == '.' && s[i + 1u] == ' ';
}

int kr_export_txt_fp(const kr_doc *doc, FILE *fp) {
    if (!doc || !fp) return -1;
    const kr_block *blks = kr_doc_blocks(doc);
    const kr_link *links = kr_doc_links(doc);
    const char *text = (const char *)doc->text.base;
    const char *urls = (const char *)doc->urls.base;

    if (doc->title_len > 0) {
        if (fprintf(fp, "%s\n", doc->title) < 0) return -1;
        for (size_t i = 0; i < doc->title_len && i < 72u; i++) {
            if (fputc('=', fp) == EOF) return -1;
        }
        if (fputs("\n\n", fp) == EOF) return -1;
    }

    int need_nl = 0;
    for (uint32_t i = 0; i < doc->block_count; i++) {
        const kr_block *b = &blks[i];
        int np = (b->flags & KR_BLK_NEW_PARA) != 0;

        if (b->kind == KR_KIND_HR) {
            if (need_nl && fputc('\n', fp) == EOF) return -1;
            if (fputs("---\n", fp) == EOF) return -1;
            need_nl = 0;
            continue;
        }
        if (b->kind == KR_KIND_BR) {
            if (fputc('\n', fp) == EOF) return -1;
            need_nl = 0;
            continue;
        }

        if (np && need_nl) {
            int dbl = (b->kind != KR_KIND_LI && b->kind != KR_KIND_TABLE_ROW);
            if (fputs(dbl ? "\n\n" : "\n", fp) == EOF) return -1;
        }
        if (np && b->kind == KR_KIND_QUOTE && fputs("> ", fp) == EOF) return -1;
        if (np && b->kind == KR_KIND_DD && fputs("  ", fp) == EOF) return -1;

        if (b->text_len > 0 && fwrite(text + b->text_off, 1, b->text_len, fp) != b->text_len) {
            return -1;
        }
        if (b->link_id != KR_NO_LINK && b->link_id < doc->link_count) {
            if (fprintf(fp, "[%u]", b->link_id + 1u) < 0) return -1;
        }
        need_nl = 1;
    }

    if (need_nl && fputc('\n', fp) == EOF) return -1;
    if (doc->link_count > 0) {
        if (fputs("\nBaglantilar:\n", fp) == EOF) return -1;
        for (uint32_t i = 0; i < doc->link_count; i++) {
            const kr_link *lk = &links[i];
            if (fprintf(fp, "[%u] ", i + 1u) < 0) return -1;
            if (lk->url_len > 0 && fwrite(urls + lk->url_off, 1, lk->url_len, fp) != lk->url_len) {
                return -1;
            }
            if (fputc('\n', fp) == EOF) return -1;
        }
    }
    return fflush(fp) == 0 ? 0 : -1;
}

int kr_export_md_fp(const kr_doc *doc, FILE *fp) {
    if (!doc || !fp) return -1;
    const kr_block *blks = kr_doc_blocks(doc);
    const kr_link *links = kr_doc_links(doc);
    const char *text = (const char *)doc->text.base;
    const char *urls = (const char *)doc->urls.base;

    int has_h1 = (doc->block_count > 0 && blks[0].kind == KR_KIND_H1);
    if (doc->title_len > 0 && !has_h1) {
        if (fprintf(fp, "# %s\n\n", doc->title) < 0) return -1;
    }

    int in_pre = 0;
    int need_nl = 0;
    for (uint32_t i = 0; i < doc->block_count; i++) {
        const kr_block *b = &blks[i];
        int np = (b->flags & KR_BLK_NEW_PARA) != 0;
        int is_pre = (b->kind == KR_KIND_PRE || (b->flags & KR_BLK_PREWRAP) != 0);

        if (in_pre && !is_pre) {
            if (fputs("\n```\n\n", fp) == EOF) return -1;
            in_pre = 0;
            need_nl = 0;
        }
        if (b->kind == KR_KIND_HR) {
            if (need_nl && fputs("\n\n", fp) == EOF) return -1;
            if (fputs("---\n\n", fp) == EOF) return -1;
            need_nl = 0;
            continue;
        }
        if (b->kind == KR_KIND_BR) {
            if (fputs("  \n", fp) == EOF) return -1;
            need_nl = 0;
            continue;
        }
        if (is_pre && !in_pre) {
            if (need_nl && fputs("\n\n", fp) == EOF) return -1;
            if (fputs("```\n", fp) == EOF) return -1;
            in_pre = 1;
            need_nl = 0;
        } else if (np && need_nl) {
            int dbl = (b->kind != KR_KIND_LI && b->kind != KR_KIND_TABLE_ROW);
            if (fputs(dbl ? "\n\n" : "\n", fp) == EOF) return -1;
        }

        const char *seg = text + b->text_off;
        uint32_t slen = b->text_len;
        if (!in_pre && np) {
            if (blk_is_heading(b->kind)) {
                int lv = (int)(b->kind - KR_KIND_H1) + 1;
                for (int h = 0; h < lv; h++) {
                    if (fputc('#', fp) == EOF) return -1;
                }
                if (fputc(' ', fp) == EOF) return -1;
            } else if (b->kind == KR_KIND_QUOTE) {
                if (fputs("> ", fp) == EOF) return -1;
            } else if (b->kind == KR_KIND_LI) {
                if (is_ul_bullet(seg, slen)) {
                    seg += 4u;
                    slen -= 4u;
                    if (fputs("- ", fp) == EOF) return -1;
                } else if (!is_ol_prefix(seg, slen)) {
                    if (fputs("- ", fp) == EOF) return -1;
                }
            } else if (b->kind == KR_KIND_DD) {
                if (fputs(": ", fp) == EOF) return -1;
            }
        }

        int wrap_link = (!in_pre && b->link_id != KR_NO_LINK && b->link_id < doc->link_count && slen > 0);
        int wrap_bold = (!in_pre && !blk_is_heading(b->kind) && (b->flags & KR_BLK_BOLD));
        int wrap_ital = (!in_pre && ((b->flags & KR_BLK_ITALIC) || b->kind == KR_KIND_FIGCAPTION));
        int wrap_mono = (!in_pre && (b->flags & KR_BLK_MONO));

        if (wrap_link && fputc('[', fp) == EOF) return -1;
        if (wrap_bold && fputs("**", fp) == EOF) return -1;
        if (wrap_ital && fputc('*', fp) == EOF) return -1;
        if (wrap_mono && fputc('`', fp) == EOF) return -1;

        if (slen > 0 && fwrite(seg, 1, slen, fp) != slen) return -1;

        if (wrap_mono && fputc('`', fp) == EOF) return -1;
        if (wrap_ital && fputc('*', fp) == EOF) return -1;
        if (wrap_bold && fputs("**", fp) == EOF) return -1;
        if (wrap_link) {
            const kr_link *lk = &links[b->link_id];
            if (fputs("](", fp) == EOF) return -1;
            if (lk->url_len > 0 && fwrite(urls + lk->url_off, 1, lk->url_len, fp) != lk->url_len) {
                return -1;
            }
            if (fputc(')', fp) == EOF) return -1;
        }
        need_nl = 1;
    }

    if (in_pre) {
        if (fputs("\n```\n", fp) == EOF) return -1;
    } else if (need_nl) {
        if (fputc('\n', fp) == EOF) return -1;
    }
    return fflush(fp) == 0 ? 0 : -1;
}

static uint32_t arch_style_id(const kr_block *b, uint8_t has_link) {
    if (b->kind == KR_KIND_H1) return 1u;
    if (b->kind == KR_KIND_H2) return 2u;
    if (blk_is_heading(b->kind)) return 3u;
    if (b->kind == KR_KIND_PRE || (b->flags & KR_BLK_MONO)) return 4u;
    if (has_link) return 5u;
    if (b->flags & KR_BLK_BOLD) return 6u;
    if (b->flags & KR_BLK_ITALIC) return 7u;
    return 0u;
}

int kr_export_archive_fd(const kr_doc *doc, int fd, uint32_t viewport_w) {
    if (!doc || fd < 0) return -1;
    if (viewport_w < 160u) viewport_w = 800u;

    static const dl_style_t styles[8] = {
        {16u, 0xFF1A1A1Au, 0xFFFFFFFFu, 0u},
        {26u, 0xFF111111u, 0xFFFFFFFFu, DL_STYLE_FLAG_BOLD},
        {22u, 0xFF111111u, 0xFFFFFFFFu, DL_STYLE_FLAG_BOLD},
        {18u, 0xFF222222u, 0xFFFFFFFFu, DL_STYLE_FLAG_BOLD},
        {14u, 0xFF222222u, 0xFFF4F4F4u, DL_STYLE_FLAG_MONO},
        {16u, 0xFF0055AAu, 0xFFFFFFFFu, DL_STYLE_FLAG_UNDERLINE},
        {16u, 0xFF1A1A1Au, 0xFFFFFFFFu, DL_STYLE_FLAG_BOLD},
        {16u, 0xFF1A1A1Au, 0xFFFFFFFFu, DL_STYLE_FLAG_ITALIC}
    };

    const kr_block *blks = kr_doc_blocks(doc);
    const kr_link *links = kr_doc_links(doc);
    size_t lang_len = strlen(doc->lang);
    size_t extra_cmd = (lang_len > 0) ? 1u : 0u;
    size_t cmd_cap = (size_t)doc->block_count + extra_cmd;

    dl_cmd_t *cmds = cmd_cap ? (dl_cmd_t *)calloc(cmd_cap, sizeof(*cmds)) : NULL;
    dl_hit_region_t *hits = doc->block_count ? (dl_hit_region_t *)calloc(doc->block_count, sizeof(*hits)) : NULL;
    dl_link_url_t *dlinks = doc->link_count ? (dl_link_url_t *)calloc(doc->link_count, sizeof(*dlinks)) : NULL;
    if ((cmd_cap && !cmds) || (doc->block_count && !hits) || (doc->link_count && !dlinks)) {
        free(cmds); free(hits); free(dlinks);
        return -1;
    }

    uint32_t cmds_n = 0, hits_n = 0;
    if (lang_len > 0) {
        cmds[cmds_n].cmd_type = DL_CMD_LANG_HINT;
        cmds[cmds_n].data.lang.lang_utf8_offset = (uint32_t)doc->text.used;
        cmds[cmds_n].data.lang.lang_utf8_len = (uint32_t)lang_len;
        cmds_n++;
    }

    int32_t y = 16;
    uint32_t margin = 16u;
    uint32_t body_w = viewport_w > margin * 2u ? (viewport_w - margin * 2u) : viewport_w;

    for (uint32_t i = 0; i < doc->block_count; i++) {
        const kr_block *b = &blks[i];
        int np = (b->flags & KR_BLK_NEW_PARA) != 0;
        if (b->kind == KR_KIND_HR) {
            y += 8;
            cmds[cmds_n].cmd_type = DL_CMD_FILL_RECT;
            cmds[cmds_n].data.rect_cmd.rect = (dl_rect_t){(int32_t)margin, y, (int32_t)body_w, 1};
            cmds[cmds_n].data.rect_cmd.argb = 0xFF888888u;
            cmds[cmds_n].data.rect_cmd.line_width = 0u;
            cmds_n++;
            y += 12;
            continue;
        }
        if (b->kind == KR_KIND_BR) {
            y += 20;
            continue;
        }
        if (np && i > 0) y += 24;
        if (b->text_len == 0) continue;

        uint8_t has_link = (b->link_id != KR_NO_LINK && b->link_id < doc->link_count) ? 1u : 0u;
        uint32_t sid = arch_style_id(b, has_link);
        int32_t lh = (int32_t)(styles[sid].font_size_px + 6u);
        int32_t x = (int32_t)margin + (int32_t)((b->kind == KR_KIND_QUOTE || b->kind == KR_KIND_DD) ? 20u : 0u);
        uint32_t w = body_w > (uint32_t)(x - (int32_t)margin) ? (body_w - (uint32_t)(x - (int32_t)margin)) : body_w;

        cmds[cmds_n].cmd_type = DL_CMD_DRAW_TEXT;
        cmds[cmds_n].data.text.utf8_offset = b->text_off;
        cmds[cmds_n].data.text.utf8_len = b->text_len;
        cmds[cmds_n].data.text.style_id = sid;
        cmds[cmds_n].data.text.x = x;
        cmds[cmds_n].data.text.y = y;
        cmds[cmds_n].data.text.width = w;
        cmds[cmds_n].data.text.flags =
            ((b->flags & KR_BLK_RTL) ? DL_TEXT_FLAG_RTL : 0u) |
            ((b->flags & KR_BLK_PREWRAP) ? DL_TEXT_FLAG_PREWRAP : 0u);
        cmds_n++;

        if (has_link) {
            hits[hits_n].rect = (dl_rect_t){x, y, (int32_t)w, lh};
            hits[hits_n].link_id = b->link_id;
            hits_n++;
        }
        if (np) y += lh;
    }
    y += 16;

    for (uint32_t i = 0; i < doc->link_count; i++) {
        dlinks[i].link_id = i;
        dlinks[i].url_offset = links[i].url_off;
        dlinks[i].url_len = links[i].url_len;
        dlinks[i].flags = 0u;
    }

    size_t text_total = doc->text.used + lang_len;
    size_t off = sizeof(dl_header_t);
    dl_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = DL_V1_MAGIC;
    hdr.version_major = (uint16_t)DL_V1_VERSION_MAJOR;
    hdr.version_minor = (uint16_t)DL_V1_VERSION_MINOR;
    hdr.doc_flags = DL_DOC_FLAG_ARCHIVE;
    hdr.viewport_width = viewport_w;
    hdr.content_height = (uint32_t)(y > 0 ? y : 0);

    hdr.text_off = (uint32_t)off;
    hdr.text_len = (uint32_t)text_total;
    off += (text_total + 3u) & ~3u;

    hdr.urls_off = (uint32_t)off;
    hdr.urls_len = (uint32_t)doc->urls.used;
    off += (doc->urls.used + 3u) & ~3u;

    hdr.styles_off = (uint32_t)off;
    hdr.styles_count = 8u;
    off += sizeof(styles);

    hdr.cmds_off = (uint32_t)off;
    hdr.cmds_count = cmds_n;
    off += (size_t)cmds_n * sizeof(dl_cmd_t);

    hdr.hits_off = (uint32_t)off;
    hdr.hits_count = hits_n;
    off += (size_t)hits_n * sizeof(dl_hit_region_t);

    hdr.links_off = (uint32_t)off;
    hdr.links_count = doc->link_count;
    off += (size_t)doc->link_count * sizeof(dl_link_url_t);

    hdr.assets_off = (uint32_t)off;
    hdr.assets_count = 0u;

    int rc = -1;
    size_t padded = 0;
    if (write_all_fd(fd, &hdr, sizeof(hdr)) != 0) goto out;
    if (doc->text.used > 0 && write_all_fd(fd, doc->text.base, doc->text.used) != 0) goto out;
    if (lang_len > 0 && write_all_fd(fd, doc->lang, lang_len) != 0) goto out;
    if (write_pad4_fd(fd, text_total, &padded) != 0) goto out;
    if (doc->urls.used > 0 && write_all_fd(fd, doc->urls.base, doc->urls.used) != 0) goto out;
    if (write_pad4_fd(fd, doc->urls.used, &padded) != 0) goto out;
    if (write_all_fd(fd, styles, sizeof(styles)) != 0) goto out;
    if (cmds_n > 0 && write_all_fd(fd, cmds, (size_t)cmds_n * sizeof(dl_cmd_t)) != 0) goto out;
    if (hits_n > 0 && write_all_fd(fd, hits, (size_t)hits_n * sizeof(dl_hit_region_t)) != 0) goto out;
    if (doc->link_count > 0 && write_all_fd(fd, dlinks, (size_t)doc->link_count * sizeof(dl_link_url_t)) != 0) goto out;
    rc = 0;

out:
    free(cmds);
    free(hits);
    free(dlinks);
    return rc;
}

int kr_export_txt_file(const kr_doc *doc, const char *path) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return -1;
    int rc = kr_export_txt_fp(doc, fp);
    if (fclose(fp) != 0) rc = -1;
    return rc;
}

int kr_export_md_file(const kr_doc *doc, const char *path) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return -1;
    int rc = kr_export_md_fp(doc, fp);
    if (fclose(fp) != 0) rc = -1;
    return rc;
}

int kr_export_archive_file(const kr_doc *doc, const char *path, uint32_t viewport_w) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    int rc = kr_export_archive_fd(doc, fd, viewport_w);
    if (close(fd) != 0) rc = -1;
    return rc;
}
