#ifndef KR_TUI_H
#define KR_TUI_H

#include <stdint.h>
#include "arena.h"
#include "html_parser.h"
#include "http_client.h"

#define KR_SCRATCH_CAP      (1024u * 1024u)
#define KR_SCRATCH_LINES_CAP (256u * 1024u)
#define KR_MAX_HISTORY      16

typedef struct {
    uint32_t span_start;
    uint32_t span_count;
    uint8_t  kind;
    uint8_t  flags;
    uint16_t level;
} kr_vis_line;

typedef struct {
    uint32_t text_off;
    uint32_t text_len;
    uint32_t link_id;
    uint8_t  flags;
    uint8_t  pad[3];
} kr_vis_span;

typedef struct {
    char     url[KR_MAX_URL_LEN];
    uint32_t scroll_y;
} kr_hist_entry;

void kr_doc_dump_stdout(const kr_doc *doc, int cols);
int  kr_tui_run(const char *start_url, int reader_mode);

#endif /* KR_TUI_H */
