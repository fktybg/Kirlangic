#ifndef KIRLANGIC_DISPLAY_LIST_V1_H
#define KIRLANGIC_DISPLAY_LIST_V1_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
    #endif

    #define DL_V1_MAGIC           0x314C444Bu /* "KDL1" (little-endian) */
    #define DL_V1_VERSION_MAJOR   1u
    #define DL_V1_VERSION_MINOR   0u

    /* Belge düzeyi bayraklar */
    #define DL_DOC_FLAG_STATIC_Y1 (1u << 0)   /* Geçici Y1 anlık görüntüsü */
    #define DL_DOC_FLAG_ARCHIVE   (1u << 1)   /* Kalıcı .kirginc arşivi */

    /* DRAW_TEXT.flags (glyph_run_id kesinlikle yoktur; monospace style_id içindedir) */
    #define DL_TEXT_FLAG_RTL      (1u << 0)
    #define DL_TEXT_FLAG_PREWRAP  (1u << 1)
    /* Bit 2..31: gelecek için rezerve */

    /* style_id tablosundaki stil bayrakları */
    #define DL_STYLE_FLAG_BOLD    (1u << 0)
    #define DL_STYLE_FLAG_ITALIC  (1u << 1)
    #define DL_STYLE_FLAG_MONO    (1u << 2)
    #define DL_STYLE_FLAG_UNDERLINE (1u << 3)

    #define DL_NO_LINK            0xFFFFFFFFu
    #define DL_NO_ASSET           0xFFFFFFFFu

    typedef enum {
        DL_CMD_DRAW_TEXT   = 1,
        DL_CMD_FILL_RECT   = 2,
        DL_CMD_STROKE_RECT = 3,
        DL_CMD_PUSH_CLIP   = 4,
        DL_CMD_POP_CLIP    = 5,
        DL_CMD_DRAW_ASSET  = 6,
        DL_CMD_LANG_HINT   = 7
    } dl_cmd_type_t;

    typedef struct {
        int32_t x;
        int32_t y;
        int32_t w;
        int32_t h;
    } dl_rect_t;

    typedef struct {
        uint32_t font_size_px;
        uint32_t fg_argb;
        uint32_t bg_argb;
        uint32_t style_flags; /* DL_STYLE_FLAG_* */
    } dl_style_t;

    typedef struct {
        uint32_t utf8_offset; /* Metin tamponundaki bayt konumu */
        uint32_t utf8_len;    /* Ham UTF-8 uzunluğu */
        uint32_t style_id;
        int32_t  x;
        int32_t  y;
        uint32_t width;
        uint32_t flags;       /* DL_TEXT_FLAG_* */
    } dl_draw_text_t;

    typedef struct {
        dl_rect_t rect;
        uint32_t  argb;
        uint32_t  line_width; /* FILL_RECT için 0 */
    } dl_rect_cmd_t;

    typedef struct {
        dl_rect_t rect;
        uint32_t  asset_id;
        uint32_t  flags;
    } dl_draw_asset_t;

    typedef struct {
        uint32_t lang_utf8_offset; /* Örn: "tr", "en", "ar" */
        uint32_t lang_utf8_len;
    } dl_lang_hint_t;

    typedef struct {
        uint32_t cmd_type; /* dl_cmd_type_t */
        uint32_t reserved;
        union {
            dl_draw_text_t  text;
            dl_rect_cmd_t   rect_cmd;
            dl_rect_t       clip_rect;
            dl_draw_asset_t asset;
            dl_lang_hint_t  lang;
        } data;
    } dl_cmd_t;

    /* Metin bloklarından tamamen ayrı tutulan bağlantı tabloları */
    typedef struct {
        dl_rect_t rect;
        uint32_t  link_id;
    } dl_hit_region_t;

    typedef struct {
        uint32_t link_id;
        uint32_t url_offset;
        uint32_t url_len;
        uint32_t flags;
    } dl_link_url_t;

    /* Arşivde ham RGBA bitmap gömülmez; özgün kaynak kimliği/özeti tutulur */
    typedef struct {
        uint32_t asset_id;
        uint32_t width;
        uint32_t height;
        uint32_t mime_offset; /* Örn: "image/jpeg" */
        uint32_t mime_len;
        uint8_t  sha256[32];
    } dl_asset_ref_t;

    typedef struct {
        uint32_t magic;
        uint16_t version_major;
        uint16_t version_minor;
        uint32_t doc_flags;
        uint32_t viewport_width;
        uint32_t content_height;

        uint32_t text_off;
        uint32_t text_len;
        uint32_t urls_off;
        uint32_t urls_len;

        uint32_t styles_off;
        uint32_t styles_count;
        uint32_t cmds_off;
        uint32_t cmds_count;
        uint32_t hits_off;
        uint32_t hits_count;
        uint32_t links_off;
        uint32_t links_count;
        uint32_t assets_off;
        uint32_t assets_count;
    } dl_header_t;

    _Static_assert(sizeof(dl_rect_t) == 16, "dl_rect_t ABI boyutu degisti");
    _Static_assert(sizeof(dl_draw_text_t) == 28, "dl_draw_text_t ABI boyutu degisti");
    _Static_assert(sizeof(dl_link_url_t) == 16, "dl_link_url_t ABI boyutu degisti");

    #ifdef __cplusplus
}
#endif

#endif /* KIRLANGIC_DISPLAY_LIST_V1_H */
