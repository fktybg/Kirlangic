#ifndef KR_HTML_PARSER_H
#define KR_HTML_PARSER_H

#include <stddef.h>
#include <stdint.h>
#include "arena.h"
#include "charset.h"

#define KR_NO_LINK 0xFFFFFFFFu

/* Tek mmap içinde 4 sanal alt bölge (1 VMA; dokunulmayan sayfalar PSS'e girmez) */
#define KR_DOC_TEXT_CAP   (2u * 1024u * 1024u)
#define KR_DOC_URLS_CAP   (512u * 1024u)
#define KR_DOC_BLOCKS_CAP (1024u * 1024u)
#define KR_DOC_LINKS_CAP  (512u * 1024u)

#define KR_BLK_NEW_PARA (1u << 0)
#define KR_BLK_PREWRAP  (1u << 1)
#define KR_BLK_RTL      (1u << 2)
#define KR_BLK_BOLD     (1u << 3)
#define KR_BLK_ITALIC   (1u << 4)
#define KR_BLK_MONO     (1u << 5)

typedef enum {
    KR_KIND_TEXT = 0,
    KR_KIND_H1,
    KR_KIND_H2,
    KR_KIND_H3,
    KR_KIND_H4,
    KR_KIND_H5,
    KR_KIND_H6,
    KR_KIND_P,
    KR_KIND_LI,
    KR_KIND_PRE,
    KR_KIND_QUOTE,
    KR_KIND_HR,
    KR_KIND_BR,
    KR_KIND_IMG,
    KR_KIND_TABLE_ROW,
    KR_KIND_DT,
    KR_KIND_DD,
    KR_KIND_FIGCAPTION
} kr_block_kind;

/* İşaretçisiz, 16 bayt hizalı dilim kaydı (Zero-DOM, v0.5 LZ4 uyumlu) */
typedef struct {
    uint32_t text_off;
    uint32_t text_len;
    uint32_t link_id;
    uint8_t  kind;
    uint8_t  flags;
    uint16_t level;
} kr_block;

typedef struct {
    uint32_t url_off;
    uint32_t url_len;
} kr_link;

typedef struct {
    uint8_t   *backing;
    size_t     backing_cap;

    kr_arena   text;
    kr_arena   urls;
    kr_arena   blocks;
    kr_arena   links;

    uint32_t   block_count;
    uint32_t   link_count;
    kr_charset charset;

    char       title[256];
    size_t     title_len;
    char       lang[16];
} kr_doc;

typedef struct {
    kr_doc *doc;
    int     reader_mode;

    /* Ayrıştırma durum makinesi */
    int     state;
    int     raw_mode;       /* 0=yok, 1=script, 2=style, 3=noscript, 4=textarea */
    int     raw_match_pos;
    int     comment_dashes;
    int     is_closing;
    int     self_closing;
    int     quote_ch;

    /* Geçici belirteç tamponları (heap tahsisi yok) */
    char    tag_buf[64];
    size_t  tag_len;
    char    attr_name[32];
    size_t  attr_name_len;
    char    attr_val[512];
    size_t  attr_val_len;
    char    ent_buf[16];
    size_t  ent_len;

    /* Geçerli etiket öznitelikleri */
    char    href_buf[512];
    size_t  href_len;
    char    alt_buf[256];
    size_t  alt_len;
    char    meta_charset[32];
    size_t  meta_charset_len;
    int     attr_is_nav_role;
    int     attr_is_rtl;
    int     attr_is_ltr;

    /* Reader Mode gürültü eleme yığını */
    char    skip_tag[16];
    int     skip_depth;
    int     in_head;
    int     in_title;

    /* Stil ve blok durumu */
    int      bold_depth;
    int      italic_depth;
    int      mono_depth;
    int      pre_depth;
    int      quote_depth;
    int      rtl_depth;
    int      ol_stack[8];
    int      list_depth;
    uint32_t cur_link_id;
    int      link_depth;

    int      seg_open;
    uint32_t cur_text_off;
    uint8_t  cur_kind;
    uint8_t  cur_flags;
    uint16_t cur_level;
    uint32_t cur_link;

    int      pending_para;
    uint8_t  pending_kind;
    uint16_t pending_level;
    int      last_was_space;
    int      last_was_nl;
    int      bom_checked;
    uint8_t  bom_buf[3];
    int      bom_len;
    int      truncated;
} kr_parser;

int      kr_doc_init(kr_doc *doc);
void     kr_doc_reset(kr_doc *doc);
void     kr_doc_destroy(kr_doc *doc);
size_t   kr_doc_used_bytes(const kr_doc *doc);

static inline const kr_block *kr_doc_blocks(const kr_doc *doc) {
    return (const kr_block *)doc->blocks.base;
}
static inline const kr_link *kr_doc_links(const kr_doc *doc) {
    return (const kr_link *)doc->links.base;
}

void kr_parser_init(kr_parser *p, kr_doc *doc, int reader_mode, kr_charset initial_cs);
void kr_parser_feed(kr_parser *p, const uint8_t *data, size_t len);
void kr_parser_finish(kr_parser *p);

#endif /* KR_HTML_PARSER_H */
