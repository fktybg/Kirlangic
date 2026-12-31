#include "html_parser.h"
#include <stdio.h>
#include <stdlib.h>

enum {
    ST_TEXT = 0,
    ST_TAG_START,
    ST_TAG_NAME,
    ST_ATTR_GAP,
    ST_ATTR_NAME,
    ST_ATTR_EQ,
    ST_ATTR_VAL_START,
    ST_ATTR_VAL,
    ST_ENTITY,
    ST_COMMENT,
    ST_BOGUS_TAG
};

enum {
    RAW_NONE = 0,
    RAW_SCRIPT,
    RAW_STYLE,
    RAW_NOSCRIPT,
    RAW_TEXTAREA
};

static int is_ws(uint8_t c) {
    return (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f');
}

static int is_alnum_ascii(uint8_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
    (c >= '0' && c <= '9');
}

static int tag_eq(const kr_parser *p, const char *name) {
    return kr_ascii_ieq(p->tag_buf, p->tag_len, name);
}

static int is_void_tag(const kr_parser *p) {
    return tag_eq(p, "br") || tag_eq(p, "hr") || tag_eq(p, "img") ||
    tag_eq(p, "meta") || tag_eq(p, "link") || tag_eq(p, "input") ||
    tag_eq(p, "source") || tag_eq(p, "wbr") || tag_eq(p, "area") ||
    tag_eq(p, "base") || tag_eq(p, "col") || tag_eq(p, "embed") ||
    tag_eq(p, "param") || tag_eq(p, "track");
}

static int is_safe_href(const char *url, size_t len) {
    if (len == 0) {
        return 0;
    }
    while (len > 0 && is_ws((uint8_t)url[0])) {
        url++;
        len--;
    }
    if (len >= 11 && kr_ascii_ieq(url, 11, "javascript:")) return 0;
    if (len >= 5  && kr_ascii_ieq(url, 5,  "data:"))       return 0;
    if (len >= 9  && kr_ascii_ieq(url, 9,  "vbscript:"))   return 0;
    return 1;
}

int kr_doc_init(kr_doc *doc) {
    memset(doc, 0, sizeof(*doc));
    size_t total = (size_t)KR_DOC_TEXT_CAP + KR_DOC_URLS_CAP +
    KR_DOC_BLOCKS_CAP + KR_DOC_LINKS_CAP;
    void *mem = mmap(NULL, total, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        return -1;
    }
#ifdef MADV_NOHUGEPAGE
    (void)madvise(mem, total, MADV_NOHUGEPAGE);
#endif
    uint8_t *ptr = (uint8_t *)mem;
    doc->backing = ptr;
    doc->backing_cap = total;

    kr_arena_init_slice(&doc->text,   ptr, KR_DOC_TEXT_CAP);   ptr += KR_DOC_TEXT_CAP;
    kr_arena_init_slice(&doc->urls,   ptr, KR_DOC_URLS_CAP);   ptr += KR_DOC_URLS_CAP;
    kr_arena_init_slice(&doc->blocks, ptr, KR_DOC_BLOCKS_CAP); ptr += KR_DOC_BLOCKS_CAP;
    kr_arena_init_slice(&doc->links,  ptr, KR_DOC_LINKS_CAP);
    doc->charset = KR_CS_UTF8;
    return 0;
}

void kr_doc_reset(kr_doc *doc) {
    kr_arena_reset(&doc->text);
    kr_arena_reset(&doc->urls);
    kr_arena_reset(&doc->blocks);
    kr_arena_reset(&doc->links);
    doc->block_count = 0;
    doc->link_count = 0;
    doc->img_count = 0;
    doc->form_count = 0;
    doc->form_input_count = 0;
    doc->page_origin[0] = '\0';
    doc->csp_img_src[0][0] = '\0';
    doc->csp_img_src[1][0] = '\0';
    doc->csp_count = 0;
    doc->title[0] = '\0';
    doc->title_len = 0;
    doc->lang[0] = '\0';
    doc->charset = KR_CS_UTF8;
}

void kr_doc_destroy(kr_doc *doc) {
    if (doc->backing && doc->backing_cap > 0) {
        munmap(doc->backing, doc->backing_cap);
    }
    memset(doc, 0, sizeof(*doc));
}

size_t kr_doc_used_bytes(const kr_doc *doc) {
    return doc->text.used + doc->urls.used + doc->blocks.used + doc->links.used;
}

static uint8_t current_style_flags(const kr_parser *p) {
    uint8_t f = 0;
    if (p->pre_depth > 0)    f |= KR_BLK_PREWRAP | KR_BLK_MONO;
    if (p->bold_depth > 0)   f |= KR_BLK_BOLD;
    if (p->italic_depth > 0) f |= KR_BLK_ITALIC;
    if (p->mono_depth > 0)   f |= KR_BLK_MONO;
    if (p->cur_dir)          f |= KR_BLK_RTL;
    return f;
}

static void seal_segment(kr_parser *p) {
    if (!p->seg_open) {
        return;
    }
    uint32_t end = (uint32_t)p->doc->text.used;
    uint32_t len = (end >= p->cur_text_off) ? (end - p->cur_text_off) : 0;
    p->seg_open = 0;

    if (len == 0 && p->cur_kind != KR_KIND_HR && p->cur_kind != KR_KIND_BR) {
        return;
    }
    uint32_t off = kr_arena_alloc(&p->doc->blocks, sizeof(kr_block), _Alignof(kr_block));
    if (off == KR_ARENA_INVALID) {
        p->truncated = 1;
        return;
    }
    kr_block *blk = (kr_block *)(p->doc->blocks.base + off);
    blk->text_off = p->cur_text_off;
    blk->text_len = len;
    blk->link_id  = p->cur_link;
    blk->kind     = p->cur_kind;
    blk->flags    = p->cur_flags;
    blk->level    = p->cur_level;
    p->doc->block_count++;
}

static void emit_standalone_block(kr_parser *p, uint8_t kind) {
    seal_segment(p);
    uint32_t off = kr_arena_alloc(&p->doc->blocks, sizeof(kr_block), _Alignof(kr_block));
    if (off == KR_ARENA_INVALID) {
        p->truncated = 1;
        return;
    }
    kr_block *blk = (kr_block *)(p->doc->blocks.base + off);
    blk->text_off = (uint32_t)p->doc->text.used;
    blk->text_len = 0;
    blk->link_id  = KR_NO_LINK;
    blk->kind     = kind;
    blk->flags    = KR_BLK_NEW_PARA;
    blk->level    = 0;
    p->doc->block_count++;
    p->last_was_space = 1;
    p->pending_para = 0;
}

static void ensure_segment_open(kr_parser *p) {
    uint8_t want_flags = current_style_flags(p);
    if (p->pending_para) {
        seal_segment(p);
        p->cur_text_off = (uint32_t)p->doc->text.used;
        p->cur_kind = p->pending_kind;
        p->cur_level = p->pending_level;
        p->cur_flags = (uint8_t)(want_flags | KR_BLK_NEW_PARA);
        p->cur_link = p->cur_link_id;
        p->seg_open = 1;
        p->pending_para = 0;
        return;
    }
    if (!p->seg_open) {
        p->cur_text_off = (uint32_t)p->doc->text.used;
        p->cur_kind = KR_KIND_TEXT;
        p->cur_level = (uint16_t)p->quote_depth;
        p->cur_flags = want_flags;
        p->cur_link = p->cur_link_id;
        p->seg_open = 1;
        return;
    }
    if ((p->cur_flags & (uint8_t)~KR_BLK_NEW_PARA) != want_flags ||
        p->cur_link != p->cur_link_id) {
        seal_segment(p);
    p->cur_text_off = (uint32_t)p->doc->text.used;
    p->cur_kind = KR_KIND_TEXT;
    p->cur_level = (uint16_t)p->quote_depth;
    p->cur_flags = want_flags;
    p->cur_link = p->cur_link_id;
    p->seg_open = 1;
        }
}

static void push_text_byte_nfc(kr_parser *p, uint8_t b) {
    if (p->seg_open && b >= 0x80u && b <= 0xA7u &&
        p->doc->text.used >= p->cur_text_off + 2u) {
        size_t u = p->doc->text.used;
        uint8_t prev = p->doc->text.base[u - 1u];
        uint8_t base = p->doc->text.base[u - 2u];
        if (prev == 0xCCu && base < 0x80u) {
            uint32_t comp = kr_nfc_compose_latin_tr(base, 0x0300u | (uint32_t)(b & 0x3Fu));
            uint8_t u8[4];
            if (comp != 0u && kr_utf8_encode(comp, u8) == 2) {
                p->doc->text.base[u - 2u] = u8[0];
                p->doc->text.base[u - 1u] = u8[1];
                return;
            }
        }
    }
    if (kr_arena_push_byte(&p->doc->text, b) < 0) p->truncated = 1;
}

static void emit_raw_byte_to_text(kr_parser *p, uint8_t b) {
    if (p->skip_depth > 0 || p->in_head) {
        if (p->in_title) {
            if (!is_ws(b) && p->doc->title_len >= 2u &&
                (uint8_t)p->doc->title[p->doc->title_len - 1u] == 0xCCu &&
                b >= 0x80u && b <= 0xA7u) {
                uint8_t base = (uint8_t)p->doc->title[p->doc->title_len - 2u];
                if (base < 0x80u) {
                    uint32_t comp = kr_nfc_compose_latin_tr(base, 0x0300u | (uint32_t)(b & 0x3Fu));
                    uint8_t u8[4];
                    if (comp != 0u && kr_utf8_encode(comp, u8) == 2) {
                        p->doc->title[p->doc->title_len - 2u] = (char)u8[0];
                        p->doc->title[p->doc->title_len - 1u] = (char)u8[1];
                        return;
                    }
                }
            }
            if (p->doc->title_len + 1u < sizeof(p->doc->title)) {
                if (is_ws(b)) {
                    if (p->doc->title_len > 0 &&
                        p->doc->title[p->doc->title_len - 1] != ' ') {
                        p->doc->title[p->doc->title_len++] = ' ';
                        p->doc->title[p->doc->title_len] = '\0';
                    }
                } else {
                    p->doc->title[p->doc->title_len++] = (char)b;
                    p->doc->title[p->doc->title_len] = '\0';
                }
            }
        }
        return;
    }

    if (p->pre_depth > 0) {
        if (b == '\r') {
            p->last_was_nl = 1;
            ensure_segment_open(p);
            if (kr_arena_push_byte(&p->doc->text, '\n') < 0) p->truncated = 1;
            return;
        }
        if (b == '\n' && p->last_was_nl) {
            p->last_was_nl = 0;
            return;
        }
        p->last_was_nl = 0;
        ensure_segment_open(p);
        push_text_byte_nfc(p, b);
        return;
    }

    if (is_ws(b)) {
        if (!p->last_was_space && !p->pending_para && p->doc->text.used > 0) {
            ensure_segment_open(p);
            if (kr_arena_push_byte(&p->doc->text, ' ') < 0) p->truncated = 1;
            p->last_was_space = 1;
        }
        return;
    }
    p->last_was_space = 0;
    ensure_segment_open(p);
    push_text_byte_nfc(p, b);
}

static void emit_utf8_cstr(kr_parser *p, const char *s) {
    while (*s) {
        emit_raw_byte_to_text(p, (uint8_t)*s++);
    }
}

static uint32_t add_link(kr_parser *p, const char *url, size_t len) {
    if (!is_safe_href(url, len)) {
        return KR_NO_LINK;
    }
    uint32_t uoff = kr_arena_push_bytes(&p->doc->urls, url, len);
    if (uoff == KR_ARENA_INVALID) {
        p->truncated = 1;
        return KR_NO_LINK;
    }
    uint32_t loff = kr_arena_alloc(&p->doc->links, sizeof(kr_link), _Alignof(kr_link));
    if (loff == KR_ARENA_INVALID) {
        p->truncated = 1;
        return KR_NO_LINK;
    }
    kr_link *lk = (kr_link *)(p->doc->links.base + loff);
    lk->url_off = uoff;
    lk->url_len = (uint32_t)len;
    return p->doc->link_count++;
}

static void emit_img_block(kr_parser *p) {
    uint16_t img_level = 0u;
    if (p->src_len > 0 && is_safe_href(p->src_buf, p->src_len) &&
        p->doc->img_count < KR_MAX_DOC_IMGS) {
        const char *u = p->src_buf;
        size_t ulen = p->src_len;
        while (ulen > 0 && is_ws((uint8_t)u[0])) { u++; ulen--; }
        while (ulen > 0 && is_ws((uint8_t)u[ulen - 1])) { ulen--; }
        if (ulen > 0) {
            uint32_t uoff = kr_arena_push_bytes(&p->doc->urls, u, ulen);
            if (uoff == KR_ARENA_INVALID) {
                p->truncated = 1;
            } else {
                uint32_t idx = p->doc->img_count++;
                p->doc->imgs[idx].url_off = uoff;
                p->doc->imgs[idx].url_len = (uint32_t)ulen;
                img_level = (uint16_t)(idx + 1u);
            }
        }
    }
    if (img_level == 0u && p->alt_len == 0u) {
        return;
    }

    seal_segment(p);
    uint32_t boff = kr_arena_alloc(&p->doc->blocks, sizeof(kr_block), _Alignof(kr_block));
    if (boff == KR_ARENA_INVALID) {
        p->truncated = 1;
        return;
    }
    kr_block *blk = (kr_block *)(p->doc->blocks.base + boff);
    uint32_t toff = (uint32_t)p->doc->text.used;
    blk->text_off = toff;
    blk->text_len = 0u;
    blk->link_id  = p->cur_link_id;
    blk->kind     = KR_KIND_IMG;
    blk->flags    = KR_BLK_NEW_PARA;
    blk->level    = img_level;

    if (p->alt_len > 0u) {
        static const char pre[] = "[G\xC3\xB6rsel: ";
        if (kr_arena_push_bytes(&p->doc->text, pre, sizeof(pre) - 1u) != KR_ARENA_INVALID) {
            for (size_t i = 0; i < p->alt_len; i++) {
                uint8_t c = (uint8_t)p->alt_buf[i];
                if (c == '\r' || c == '\n' || c == '\t') c = ' ';
                if (kr_arena_push_byte(&p->doc->text, c) < 0) {
                    p->truncated = 1;
                    break;
                }
            }
            if (!p->truncated && kr_arena_push_byte(&p->doc->text, ']') < 0) {
                p->truncated = 1;
            }
        } else {
            p->truncated = 1;
        }
        blk->text_len = (uint32_t)p->doc->text.used - toff;
    }

    p->doc->block_count++;
    p->last_was_space = 1;
    p->pending_para = 0;
}

static void schedule_para(kr_parser *p, uint8_t kind, uint16_t level) {
    seal_segment(p);
    p->pending_para = 1;
    p->pending_kind = kind;
    p->pending_level = level;
    p->last_was_space = 1;
}

static void flush_entity(kr_parser *p) {
    const char *e = p->ent_buf;
    size_t n = p->ent_len;
    uint32_t cp = 0;
    int decoded = 0;

    if (n > 1 && e[0] == '#') {
        unsigned long val = 0;
        if (n > 2 && (e[1] == 'x' || e[1] == 'X')) {
            for (size_t i = 2; i < n; i++) {
                char c = e[i];
                if (c >= '0' && c <= '9') val = val * 16u + (unsigned long)(c - '0');
                else if (c >= 'a' && c <= 'f') val = val * 16u + (unsigned long)(c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') val = val * 16u + (unsigned long)(c - 'A' + 10);
                else { val = 0; break; }
            }
        } else {
            for (size_t i = 1; i < n; i++) {
                char c = e[i];
                if (c >= '0' && c <= '9') val = val * 10u + (unsigned long)(c - '0');
                else { val = 0; break; }
            }
        }
        if (val > 0 && val <= 0x10FFFFu) {
            cp = (uint32_t)val;
            decoded = 1;
        }
    } else if (kr_ascii_ieq(e, n, "amp"))    { cp = '&'; decoded = 1; }
    else if (kr_ascii_ieq(e, n, "lt"))       { cp = '<'; decoded = 1; }
    else if (kr_ascii_ieq(e, n, "gt"))       { cp = '>'; decoded = 1; }
    else if (kr_ascii_ieq(e, n, "quot"))     { cp = '"'; decoded = 1; }
    else if (kr_ascii_ieq(e, n, "apos"))     { cp = '\''; decoded = 1; }
    else if (kr_ascii_ieq(e, n, "nbsp"))     { cp = 0x00A0u; decoded = 1; }
    else if (kr_ascii_ieq(e, n, "ndash"))    { cp = 0x2013u; decoded = 1; }
    else if (kr_ascii_ieq(e, n, "mdash"))    { cp = 0x2014u; decoded = 1; }
    else if (kr_ascii_ieq(e, n, "lsquo"))    { cp = 0x2018u; decoded = 1; }
    else if (kr_ascii_ieq(e, n, "rsquo"))    { cp = 0x2019u; decoded = 1; }
    else if (kr_ascii_ieq(e, n, "ldquo"))    { cp = 0x201Cu; decoded = 1; }
    else if (kr_ascii_ieq(e, n, "rdquo"))    { cp = 0x201Du; decoded = 1; }
    else if (kr_ascii_ieq(e, n, "hellip"))   { cp = 0x2026u; decoded = 1; }
    else if (kr_ascii_ieq(e, n, "copy"))     { cp = 0x00A9u; decoded = 1; }
    else if (kr_ascii_ieq(e, n, "euro"))     { cp = 0x20ACu; decoded = 1; }
    else if (kr_ascii_ieq(e, n, "laquo"))    { cp = 0x00ABu; decoded = 1; }
    else if (kr_ascii_ieq(e, n, "raquo"))    { cp = 0x00BBu; decoded = 1; }

    if (decoded) {
        uint8_t utf8[4];
        int k = kr_utf8_encode(cp, utf8);
        for (int i = 0; i < k; i++) {
            emit_raw_byte_to_text(p, utf8[i]);
        }
    } else {
        emit_raw_byte_to_text(p, '&');
        for (size_t i = 0; i < n; i++) {
            emit_raw_byte_to_text(p, (uint8_t)e[i]);
        }
        emit_raw_byte_to_text(p, ';');
    }
    p->ent_len = 0;
}

static void record_attr(kr_parser *p) {
    p->attr_name[p->attr_name_len] = '\0';
    p->attr_val[p->attr_val_len] = '\0';

    if (kr_ascii_ieq(p->attr_name, p->attr_name_len, "href")) {
        size_t n = p->attr_val_len < sizeof(p->href_buf) - 1
        ? p->attr_val_len : sizeof(p->href_buf) - 1;
        memcpy(p->href_buf, p->attr_val, n);
        p->href_buf[n] = '\0';
        p->href_len = n;
    } else if (kr_ascii_ieq(p->attr_name, p->attr_name_len, "src")) {
        size_t n = p->attr_val_len < sizeof(p->src_buf) - 1
        ? p->attr_val_len : sizeof(p->src_buf) - 1;
        memcpy(p->src_buf, p->attr_val, n);
        p->src_buf[n] = '\0';
        p->src_len = n;
    } else if (kr_ascii_ieq(p->attr_name, p->attr_name_len, "action")) {
        size_t n = p->attr_val_len < sizeof(p->attr_action) - 1
            ? p->attr_val_len : sizeof(p->attr_action) - 1;
        memcpy(p->attr_action, p->attr_val, n);
        p->attr_action[n] = '\0';
        p->attr_action_len = n;
    } else if (kr_ascii_ieq(p->attr_name, p->attr_name_len, "method")) {
        size_t n = p->attr_val_len < sizeof(p->attr_method) - 1
            ? p->attr_val_len : sizeof(p->attr_method) - 1;
        memcpy(p->attr_method, p->attr_val, n);
        p->attr_method[n] = '\0';
        p->attr_method_len = n;
    } else if (kr_ascii_ieq(p->attr_name, p->attr_name_len, "name")) {
        size_t n = p->attr_val_len < sizeof(p->attr_in_name) - 1
            ? p->attr_val_len : sizeof(p->attr_in_name) - 1;
        memcpy(p->attr_in_name, p->attr_val, n);
        p->attr_in_name[n] = '\0';
        p->attr_in_name_len = n;
    } else if (kr_ascii_ieq(p->attr_name, p->attr_name_len, "value")) {
        size_t n = p->attr_val_len < sizeof(p->attr_in_val) - 1
            ? p->attr_val_len : sizeof(p->attr_in_val) - 1;
        memcpy(p->attr_in_val, p->attr_val, n);
        p->attr_in_val[n] = '\0';
        p->attr_in_val_len = n;
    } else if (kr_ascii_ieq(p->attr_name, p->attr_name_len, "type")) {
        size_t n = p->attr_val_len < sizeof(p->attr_in_type) - 1
            ? p->attr_val_len : sizeof(p->attr_in_type) - 1;
        memcpy(p->attr_in_type, p->attr_val, n);
        p->attr_in_type[n] = '\0';
        p->attr_in_type_len = n;
    } else if (kr_ascii_ieq(p->attr_name, p->attr_name_len, "placeholder")) {
        size_t n = p->attr_val_len < sizeof(p->attr_placeholder) - 1
            ? p->attr_val_len : sizeof(p->attr_placeholder) - 1;
        memcpy(p->attr_placeholder, p->attr_val, n);
        p->attr_placeholder[n] = '\0';
        p->attr_placeholder_len = n;
    } else if (kr_ascii_ieq(p->attr_name, p->attr_name_len, "alt")) {
        size_t n = p->attr_val_len < sizeof(p->alt_buf) - 1
        ? p->attr_val_len : sizeof(p->alt_buf) - 1;
        memcpy(p->alt_buf, p->attr_val, n);
        p->alt_buf[n] = '\0';
        p->alt_len = n;
    } else if (kr_ascii_ieq(p->attr_name, p->attr_name_len, "charset")) {
        size_t n = p->attr_val_len < sizeof(p->meta_charset) - 1
        ? p->attr_val_len : sizeof(p->meta_charset) - 1;
        memcpy(p->meta_charset, p->attr_val, n);
        p->meta_charset[n] = '\0';
        p->meta_charset_len = n;
    } else if (kr_ascii_ieq(p->attr_name, p->attr_name_len, "content")) {
        /* http-equiv Content-Type içindeki charset=... yakalaması */
        const char *v = p->attr_val;
        for (size_t i = 0; i + 8 <= p->attr_val_len; i++) {
            if (kr_ascii_ieq(v + i, 8, "charset=")) {
                const char *cs = v + i + 8;
                size_t cl = 0;
                while (i + 8 + cl < p->attr_val_len &&
                    cs[cl] != ';' && cs[cl] != ' ' && cs[cl] != '\t') {
                    cl++;
                    }
                    if (cl >= sizeof(p->meta_charset)) cl = sizeof(p->meta_charset) - 1;
                    memcpy(p->meta_charset, cs, cl);
                p->meta_charset[cl] = '\0';
                p->meta_charset_len = cl;
                break;
            }
        }
    } else if (kr_ascii_ieq(p->attr_name, p->attr_name_len, "role")) {
        if (kr_ascii_ieq(p->attr_val, p->attr_val_len, "navigation") ||
            kr_ascii_ieq(p->attr_val, p->attr_val_len, "complementary")) {
            p->attr_is_nav_role = 1;
            }
    } else if (kr_ascii_ieq(p->attr_name, p->attr_name_len, "dir")) {
        if (kr_ascii_ieq(p->attr_val, p->attr_val_len, "rtl")) p->attr_is_rtl = 1;
        else if (kr_ascii_ieq(p->attr_val, p->attr_val_len, "ltr")) p->attr_is_ltr = 1;
    } else if (kr_ascii_ieq(p->attr_name, p->attr_name_len, "lang") && p->doc->lang[0] == '\0') {
        size_t n = p->attr_val_len < sizeof(p->doc->lang) - 1
        ? p->attr_val_len : sizeof(p->doc->lang) - 1;
        memcpy(p->doc->lang, p->attr_val, n);
        p->doc->lang[n] = '\0';
    }

    p->attr_name_len = 0;
    p->attr_val_len = 0;
}

static int store_url_bytes(kr_parser *p, const char *s, size_t n,
                           uint32_t *out_off, uint32_t *out_len) {
    if (n == 0) {
        *out_off = 0;
        *out_len = 0;
        return 0;
    }
    kr_arena *a = &p->doc->urls;
    if (a->used > a->cap || n > a->cap - a->used) {
        *out_off = 0;
        *out_len = 0;
        return -1;
    }
    uint32_t off = (uint32_t)a->used;
    memcpy(a->base + off, s, n);
    a->used += n;
    *out_off = off;
    *out_len = (uint32_t)n;
    return 0;
}

static void handle_tag(kr_parser *p) {
    p->tag_buf[p->tag_len] = '\0';
    if (p->tag_len == 0) {
        return;
    }

    /* <meta charset=...> her zaman değerlendirilir */
    if (!p->is_closing && tag_eq(p, "meta") && p->meta_charset_len > 0 &&
        p->doc->charset == KR_CS_AUTO) {
        kr_charset cs = kr_parse_charset_name(p->meta_charset, p->meta_charset_len);
    if (cs != KR_CS_AUTO) {
        p->doc->charset = cs;
    }
    return;
        }

        /* Raw-text element başlangıcı */
        if (!p->is_closing && !p->self_closing) {
            if (tag_eq(p, "script"))   { p->raw_mode = RAW_SCRIPT; p->raw_match_pos = 0; return; }
            if (tag_eq(p, "style"))    { p->raw_mode = RAW_STYLE;  p->raw_match_pos = 0; return; }
            if (tag_eq(p, "noscript")) { p->raw_mode = RAW_NOSCRIPT; p->raw_match_pos = 0; return; }
            if (tag_eq(p, "textarea")) { p->raw_mode = RAW_TEXTAREA; p->raw_match_pos = 0; return; }
        }

        /* <head> / <title> */
        if (tag_eq(p, "head")) {
            p->in_head = p->is_closing ? 0 : 1;
            return;
        }
        if (tag_eq(p, "title")) {
            p->in_title = p->is_closing ? 0 : 1;
            return;
        }

        /* Reader Mode gürültü eleme (nav/aside/footer/header/role) */
        if (p->reader_mode) {
            if (p->skip_depth > 0) {
                if (kr_ascii_ieq(p->tag_buf, p->tag_len, p->skip_tag)) {
                    if (p->is_closing) {
                        p->skip_depth--;
                        if (p->skip_depth == 0) p->skip_tag[0] = '\0';
                    } else if (!p->self_closing && !is_void_tag(p)) {
                        p->skip_depth++;
                    }
                }
                return;
            }
            if (!p->is_closing && !p->self_closing && !is_void_tag(p)) {
                if (tag_eq(p, "nav") || tag_eq(p, "aside") ||
                    tag_eq(p, "footer") || tag_eq(p, "header") || p->attr_is_nav_role) {
                    size_t n = p->tag_len < sizeof(p->skip_tag) - 1
                    ? p->tag_len : sizeof(p->skip_tag) - 1;
                memcpy(p->skip_tag, p->tag_buf, n);
                p->skip_tag[n] = '\0';
                p->skip_depth = 1;
                return;
                    }
            }
        }

        if (!p->is_closing) {
            if (!p->self_closing && !is_void_tag(p)) {
                if (p->attr_is_rtl || p->attr_is_ltr) {
                    if (p->dir_top < 8) {
                        size_t tn = p->tag_len < sizeof(p->dir_stack[0].tag) - 1
                            ? p->tag_len : sizeof(p->dir_stack[0].tag) - 1;
                        memcpy(p->dir_stack[p->dir_top].tag, p->tag_buf, tn);
                        p->dir_stack[p->dir_top].tag[tn] = '\0';
                        p->dir_stack[p->dir_top].nest = 1u;
                        p->dir_stack[p->dir_top].prev_dir = p->cur_dir;
                        p->dir_top++;
                        p->cur_dir = p->attr_is_rtl ? 1u : 0u;
                    }
                } else if (p->dir_top > 0 &&
                           kr_ascii_ieq(p->tag_buf, p->tag_len, p->dir_stack[p->dir_top - 1].tag)) {
                    p->dir_stack[p->dir_top - 1].nest++;
                }
            }
            if (tag_eq(p, "h1"))      schedule_para(p, KR_KIND_H1, 1);
            else if (tag_eq(p, "h2")) schedule_para(p, KR_KIND_H2, 2);
            else if (tag_eq(p, "h3")) schedule_para(p, KR_KIND_H3, 3);
            else if (tag_eq(p, "h4")) schedule_para(p, KR_KIND_H4, 4);
            else if (tag_eq(p, "h5")) schedule_para(p, KR_KIND_H5, 5);
            else if (tag_eq(p, "h6")) schedule_para(p, KR_KIND_H6, 6);
            else if (tag_eq(p, "p") || tag_eq(p, "div") || tag_eq(p, "section") ||
                tag_eq(p, "article") || tag_eq(p, "main") || tag_eq(p, "figure") ||
                tag_eq(p, "details") || tag_eq(p, "dl")) {
                schedule_para(p, KR_KIND_P, (uint16_t)p->quote_depth);
                } else if (tag_eq(p, "figcaption") || tag_eq(p, "summary")) {
                    schedule_para(p, KR_KIND_FIGCAPTION, (uint16_t)p->quote_depth);
                } else if (tag_eq(p, "dt")) {
                    p->bold_depth++;
                    schedule_para(p, KR_KIND_DT, (uint16_t)p->quote_depth);
                } else if (tag_eq(p, "dd")) {
                    schedule_para(p, KR_KIND_DD, (uint16_t)p->quote_depth);
                } else if (tag_eq(p, "blockquote")) {
                    p->quote_depth++;
                    schedule_para(p, KR_KIND_QUOTE, (uint16_t)p->quote_depth);
                } else if (tag_eq(p, "pre")) {
                    p->pre_depth++;
                    schedule_para(p, KR_KIND_PRE, (uint16_t)p->quote_depth);
                } else if (tag_eq(p, "code") || tag_eq(p, "kbd") || tag_eq(p, "samp")) {
                    p->mono_depth++;
                } else if (tag_eq(p, "strong") || tag_eq(p, "b") || tag_eq(p, "th")) {
                    p->bold_depth++;
                } else if (tag_eq(p, "em") || tag_eq(p, "i")) {
                    p->italic_depth++;
                } else if (tag_eq(p, "ul")) {
                    if (p->list_depth < 8) p->ol_stack[p->list_depth++] = 0;
                } else if (tag_eq(p, "ol")) {
                    if (p->list_depth < 8) p->ol_stack[p->list_depth++] = 1;
                } else if (tag_eq(p, "li")) {
                    schedule_para(p, KR_KIND_LI, (uint16_t)(p->list_depth > 0 ? p->list_depth : 1));
                    if (p->list_depth > 0 && p->ol_stack[p->list_depth - 1] > 0) {
                        char num[16];
                        snprintf(num, sizeof(num), "%d. ", p->ol_stack[p->list_depth - 1]++);
                        emit_utf8_cstr(p, num);
                    } else {
                        emit_utf8_cstr(p, "\xE2\x80\xA2 "); /* • */
                    }
                } else if (tag_eq(p, "tr")) {
                    schedule_para(p, KR_KIND_TABLE_ROW, 0);
                } else if (tag_eq(p, "td") || tag_eq(p, "th")) {
                    emit_utf8_cstr(p, " | ");
                } else if (tag_eq(p, "br")) {
                    emit_standalone_block(p, KR_KIND_BR);
                } else if (tag_eq(p, "hr")) {
                    emit_standalone_block(p, KR_KIND_HR);
                } else if (tag_eq(p, "img")) {
                    emit_img_block(p);
                } else if (tag_eq(p, "form")) {
                    schedule_para(p, KR_KIND_P, (uint16_t)p->quote_depth);
                    uint8_t method = 0;
                    if (p->attr_method_len > 0 &&
                        kr_ascii_ieq(p->attr_method, p->attr_method_len, "post")) {
                        method = 1;
                    }
                    if (p->doc->form_count < KR_MAX_DOC_FORMS) {
                        uint32_t fi = p->doc->form_count++;
                        kr_form *fm = &p->doc->forms[fi];
                        memset(fm, 0, sizeof(*fm));
                        store_url_bytes(p, p->attr_action, p->attr_action_len,
                                        &fm->action_off, &fm->action_len);
                        fm->input_start = p->doc->form_input_count;
                        fm->input_count = 0;
                        fm->method = method;
                        p->form_active = 1;
                        p->cur_form_idx = fi;
                        char ftag[64];
                        snprintf(ftag, sizeof(ftag),
                                 method ? "[Form %u POST - Y3 onerilir] "
                                        : "[Form %u GET] ",
                                 (unsigned)(fi + 1u));
                        emit_utf8_cstr(p, ftag);
                    }
                } else if (tag_eq(p, "input")) {
                    uint8_t itype = KR_INPUT_TEXT;
                    if (p->attr_in_type_len > 0) {
                        if (kr_ascii_ieq(p->attr_in_type, p->attr_in_type_len, "search"))
                            itype = KR_INPUT_SEARCH;
                        else if (kr_ascii_ieq(p->attr_in_type, p->attr_in_type_len, "hidden"))
                            itype = KR_INPUT_HIDDEN;
                        else if (kr_ascii_ieq(p->attr_in_type, p->attr_in_type_len, "submit"))
                            itype = KR_INPUT_SUBMIT;
                        else if (kr_ascii_ieq(p->attr_in_type, p->attr_in_type_len, "text"))
                            itype = KR_INPUT_TEXT;
                        else
                            itype = KR_INPUT_OTHER;
                    }
                    if (p->form_active && p->cur_form_idx < p->doc->form_count &&
                        p->doc->form_input_count < KR_MAX_DOC_FORM_INPUTS) {
                        kr_form *fm = &p->doc->forms[p->cur_form_idx];
                        if (fm->input_start + fm->input_count == p->doc->form_input_count) {
                            kr_form_input *in = &p->doc->form_inputs[p->doc->form_input_count++];
                            memset(in, 0, sizeof(*in));
                            store_url_bytes(p, p->attr_in_name, p->attr_in_name_len,
                                            &in->name_off, &in->name_len);
                            store_url_bytes(p, p->attr_in_val, p->attr_in_val_len,
                                            &in->val_off, &in->val_len);
                            in->type = itype;
                            fm->input_count++;
                        }
                    }
                    if (itype == KR_INPUT_TEXT || itype == KR_INPUT_SEARCH) {
                        const char *lbl = p->attr_placeholder_len ? p->attr_placeholder :
                                          (p->attr_in_name_len ? p->attr_in_name : "girdi");
                        emit_utf8_cstr(p, " [");
                        emit_utf8_cstr(p, lbl);
                        emit_utf8_cstr(p, ": ____] ");
                    } else if (itype == KR_INPUT_SUBMIT) {
                        emit_utf8_cstr(p, " [");
                        emit_utf8_cstr(p, p->attr_in_val_len ? p->attr_in_val : "Gonder");
                        emit_utf8_cstr(p, "] ");
                    } else if (itype == KR_INPUT_OTHER &&
                               kr_ascii_ieq(p->attr_in_type, p->attr_in_type_len, "password")) {
                        emit_utf8_cstr(p, " [parola: Y3 onerilir] ");
                    }
                } else if (tag_eq(p, "button")) {
                    emit_utf8_cstr(p, " [");
                } else if (tag_eq(p, "a") && p->href_len > 0) {
                    seal_segment(p);
                    p->cur_link_id = add_link(p, p->href_buf, p->href_len);
                    p->link_depth++;
                }
        } else {
            if (tag_eq(p, "a")) {
                seal_segment(p);
                if (p->link_depth > 0) p->link_depth--;
                if (p->link_depth == 0) p->cur_link_id = KR_NO_LINK;
            } else if (tag_eq(p, "strong") || tag_eq(p, "b") || tag_eq(p, "th") || tag_eq(p, "dt")) {
                seal_segment(p);
                if (p->bold_depth > 0) p->bold_depth--;
            } else if (tag_eq(p, "em") || tag_eq(p, "i")) {
                seal_segment(p);
                if (p->italic_depth > 0) p->italic_depth--;
            } else if (tag_eq(p, "code") || tag_eq(p, "kbd") || tag_eq(p, "samp")) {
                seal_segment(p);
                if (p->mono_depth > 0) p->mono_depth--;
            } else if (tag_eq(p, "pre")) {
                seal_segment(p);
                if (p->pre_depth > 0) p->pre_depth--;
                schedule_para(p, KR_KIND_P, (uint16_t)p->quote_depth);
            } else if (tag_eq(p, "blockquote")) {
                seal_segment(p);
                if (p->quote_depth > 0) p->quote_depth--;
                schedule_para(p, KR_KIND_P, (uint16_t)p->quote_depth);
            } else if (tag_eq(p, "form")) {
                p->form_active = 0;
                schedule_para(p, KR_KIND_P, (uint16_t)p->quote_depth);
            } else if (tag_eq(p, "button")) {
                emit_utf8_cstr(p, "] ");
            } else if (tag_eq(p, "ul") || tag_eq(p, "ol")) {
                if (p->list_depth > 0) p->list_depth--;
                schedule_para(p, KR_KIND_P, (uint16_t)p->quote_depth);
            } else if (tag_eq(p, "h1") || tag_eq(p, "h2") || tag_eq(p, "h3") ||
                tag_eq(p, "h4") || tag_eq(p, "h5") || tag_eq(p, "h6") ||
                tag_eq(p, "p") || tag_eq(p, "tr") || tag_eq(p, "figcaption") ||
                tag_eq(p, "details") || tag_eq(p, "dl") || tag_eq(p, "dd")) {
                schedule_para(p, KR_KIND_P, (uint16_t)p->quote_depth);
                }
                if (p->dir_top > 0 &&
                    kr_ascii_ieq(p->tag_buf, p->tag_len, p->dir_stack[p->dir_top - 1].tag)) {
                    if (--p->dir_stack[p->dir_top - 1].nest == 0u) {
                        seal_segment(p);
                        p->dir_top--;
                        p->cur_dir = p->dir_stack[p->dir_top].prev_dir;
                    }
                }
        }
}

static void reset_tag_buffers(kr_parser *p) {
    p->tag_len = 0;
    p->attr_name_len = 0;
    p->attr_val_len = 0;
    p->href_len = 0;
    p->src_len = 0;
    p->alt_len = 0;
    p->meta_charset_len = 0;
    p->attr_is_nav_role = 0;
    p->attr_is_rtl = 0;
    p->attr_is_ltr = 0;
    p->attr_action_len = 0;
    p->attr_method_len = 0;
    p->attr_in_name_len = 0;
    p->attr_in_val_len = 0;
    p->attr_in_type_len = 0;
    p->attr_placeholder_len = 0;
    p->is_closing = 0;
    p->self_closing = 0;
    p->quote_ch = 0;
}

static void feed_utf8_byte(kr_parser *p, uint8_t b) {
    if (p->truncated) {
        return;
    }

    /* Raw-text element (<script>, <style>, <noscript>, <textarea>) */
    if (p->raw_mode != RAW_NONE) {
        const char *target = "</script";
        if (p->raw_mode == RAW_STYLE)    target = "</style";
        else if (p->raw_mode == RAW_NOSCRIPT) target = "</noscript";
        else if (p->raw_mode == RAW_TEXTAREA) target = "</textarea";

        size_t tlen = strlen(target);
        if ((size_t)p->raw_match_pos < tlen) {
            if (kr_ascii_tolower(b) == target[p->raw_match_pos]) {
                p->raw_match_pos++;
            } else {
                p->raw_match_pos = (b == '<') ? 1 : 0;
            }
        } else {
            if (b == '>') {
                p->raw_mode = RAW_NONE;
                p->raw_match_pos = 0;
            } else if (!is_ws(b) && b != '/') {
                p->raw_match_pos = 0;
            }
        }
        return;
    }

    reprocess:
    switch (p->state) {
        case ST_TEXT:
            if (b == '<') {
                p->state = ST_TAG_START;
            } else if (b == '&') {
                p->ent_len = 0;
                p->state = ST_ENTITY;
            } else {
                emit_raw_byte_to_text(p, b);
            }
            break;

        case ST_ENTITY:
            if (b == ';') {
                flush_entity(p);
                p->state = ST_TEXT;
            } else if (is_alnum_ascii(b) || b == '#') {
                if (p->ent_len + 1 < sizeof(p->ent_buf)) {
                    p->ent_buf[p->ent_len++] = (char)b;
                } else {
                    emit_raw_byte_to_text(p, '&');
                    for (size_t i = 0; i < p->ent_len; i++) {
                        emit_raw_byte_to_text(p, (uint8_t)p->ent_buf[i]);
                    }
                    p->ent_len = 0;
                    p->state = ST_TEXT;
                    goto reprocess;
                }
            } else {
                emit_raw_byte_to_text(p, '&');
                for (size_t i = 0; i < p->ent_len; i++) {
                    emit_raw_byte_to_text(p, (uint8_t)p->ent_buf[i]);
                }
                p->ent_len = 0;
                p->state = ST_TEXT;
                goto reprocess;
            }
            break;

        case ST_TAG_START:
            reset_tag_buffers(p);
            if (b == '/') {
                p->is_closing = 1;
                p->state = ST_TAG_NAME;
            } else if (b == '!') {
                p->comment_dashes = 0;
                p->state = ST_COMMENT;
            } else if (b == '?') {
                p->state = ST_BOGUS_TAG;
            } else if (is_alnum_ascii(b)) {
                p->tag_buf[p->tag_len++] = (char)b;
                p->state = ST_TAG_NAME;
            } else {
                emit_raw_byte_to_text(p, '<');
                p->state = ST_TEXT;
                goto reprocess;
            }
            break;

        case ST_COMMENT:
            /* Basit yorum ve DOCTYPE atlama */
            if (b == '-') {
                p->comment_dashes++;
            } else if (b == '>') {
                if (p->comment_dashes >= 2 || p->comment_dashes == 0) {
                    p->state = ST_TEXT;
                }
                p->comment_dashes = 0;
            } else {
                if (p->comment_dashes < 2) p->comment_dashes = 0;
            }
            break;

        case ST_BOGUS_TAG:
            if (b == '>') p->state = ST_TEXT;
            break;

        case ST_TAG_NAME:
            if (b == '>') {
                handle_tag(p);
                p->state = ST_TEXT;
            } else if (b == '/') {
                p->self_closing = 1;
                p->state = ST_ATTR_GAP;
            } else if (is_ws(b)) {
                p->state = ST_ATTR_GAP;
            } else if (p->tag_len + 1 < sizeof(p->tag_buf)) {
                p->tag_buf[p->tag_len++] = (char)b;
            }
            break;

        case ST_ATTR_GAP:
            if (b == '>') {
                handle_tag(p);
                p->state = ST_TEXT;
            } else if (b == '/') {
                p->self_closing = 1;
            } else if (!is_ws(b)) {
                p->attr_name_len = 0;
                p->attr_val_len = 0;
                if (p->attr_name_len + 1 < sizeof(p->attr_name)) {
                    p->attr_name[p->attr_name_len++] = (char)b;
                }
                p->state = ST_ATTR_NAME;
            }
            break;

        case ST_ATTR_NAME:
            if (b == '=') {
                p->state = ST_ATTR_VAL_START;
            } else if (is_ws(b)) {
                p->state = ST_ATTR_EQ;
            } else if (b == '>') {
                record_attr(p);
                handle_tag(p);
                p->state = ST_TEXT;
            } else if (p->attr_name_len + 1 < sizeof(p->attr_name)) {
                p->attr_name[p->attr_name_len++] = (char)b;
            }
            break;

        case ST_ATTR_EQ:
            if (b == '=') {
                p->state = ST_ATTR_VAL_START;
            } else if (!is_ws(b)) {
                record_attr(p);
                p->state = ST_ATTR_GAP;
                goto reprocess;
            }
            break;

        case ST_ATTR_VAL_START:
            if (is_ws(b)) {
                break;
            }
            if (b == '"' || b == '\'') {
                p->quote_ch = b;
                p->state = ST_ATTR_VAL;
            } else if (b == '>') {
                record_attr(p);
                handle_tag(p);
                p->state = ST_TEXT;
            } else {
                p->quote_ch = 0;
                p->state = ST_ATTR_VAL;
                goto reprocess;
            }
            break;

        case ST_ATTR_VAL:
            if (p->quote_ch != 0) {
                if (b == p->quote_ch) {
                    record_attr(p);
                    p->state = ST_ATTR_GAP;
                } else if (p->attr_val_len + 1 < sizeof(p->attr_val)) {
                    p->attr_val[p->attr_val_len++] = (char)b;
                }
            } else {
                if (is_ws(b)) {
                    record_attr(p);
                    p->state = ST_ATTR_GAP;
                } else if (b == '>') {
                    record_attr(p);
                    handle_tag(p);
                    p->state = ST_TEXT;
                } else if (p->attr_val_len + 1 < sizeof(p->attr_val)) {
                    p->attr_val[p->attr_val_len++] = (char)b;
                }
            }
            break;
    }
}

static void feed_encoded_byte(kr_parser *p, uint8_t b) {
    if ((p->doc->charset == KR_CS_WIN1254 || p->doc->charset == KR_CS_ISO8859_9) &&
        b >= 0x80u) {
        int strict = (p->doc->charset == KR_CS_ISO8859_9);
        uint32_t cp = kr_tr_byte_to_cp(b, strict);
        uint8_t u8[4];
        int k = kr_utf8_encode(cp, u8);
        for (int j = 0; j < k; j++) {
            feed_utf8_byte(p, u8[j]);
        }
    } else {
        feed_utf8_byte(p, b);
    }
}

void kr_parser_init(kr_parser *p, kr_doc *doc, int reader_mode, kr_charset initial_cs) {
    memset(p, 0, sizeof(*p));
    p->doc = doc;
    p->reader_mode = reader_mode;
    p->cur_link_id = KR_NO_LINK;
    p->cur_link = KR_NO_LINK;
    p->last_was_space = 1;
    p->doc->charset = initial_cs;
}

void kr_parser_feed(kr_parser *p, const uint8_t *data, size_t len) {
    size_t i = 0;

    if (!p->bom_checked) {
        while (i < len && p->bom_len < 3) {
            p->bom_buf[p->bom_len++] = data[i++];
        }
        if (p->bom_len == 3) {
            p->bom_checked = 1;
            if (p->bom_buf[0] == 0xEF && p->bom_buf[1] == 0xBB && p->bom_buf[2] == 0xBF) {
                p->doc->charset = KR_CS_UTF8;
            } else {
                for (int k = 0; k < 3; k++) {
                    feed_encoded_byte(p, p->bom_buf[k]);
                }
            }
        } else {
            return;
        }
    }

    for (; i < len; i++) {
        feed_encoded_byte(p, data[i]);
    }
}

void kr_parser_finish(kr_parser *p) {
    if (!p->bom_checked && p->bom_len > 0) {
        p->bom_checked = 1;
        for (int k = 0; k < p->bom_len; k++) {
            feed_encoded_byte(p, p->bom_buf[k]);
        }
    }
    if (p->doc->charset == KR_CS_AUTO) {
        p->doc->charset = KR_CS_UTF8;
    }
    seal_segment(p);
}
