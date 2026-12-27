#include "tui.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

static struct termios g_orig_termios;
static int            g_termios_active = 0;
static int            g_winch_pipe[2] = { -1, -1 };
static volatile sig_atomic_t g_quit_req = 0;

static void term_restore(void) {
    if (g_termios_active) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_orig_termios);
        const char *seq = "\x1b[?25h\x1b[?1049l\x1b[0m";
        ssize_t unused = write(STDOUT_FILENO, seq, strlen(seq));
        (void)unused;
        g_termios_active = 0;
    }
}

static void on_sigwinch(int sig) {
    (void)sig;
    if (g_winch_pipe[1] >= 0) {
        char b = 1;
        ssize_t unused = write(g_winch_pipe[1], &b, 1);
        (void)unused;
    }
}

static void on_sigterm(int sig) {
    (void)sig;
    g_quit_req = 1;
}

static int term_enter_raw(void) {
    if (tcgetattr(STDIN_FILENO, &g_orig_termios) != 0) {
        return -1;
    }
    struct termios raw = g_orig_termios;
    raw.c_iflag &= (tcflag_t)~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    raw.c_oflag &= (tcflag_t)~(OPOST);
    raw.c_cflag |= (CS8);
    raw.c_lflag &= (tcflag_t)~(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) {
        return -1;
    }
    g_termios_active = 1;
    atexit(term_restore);

    const char *seq = "\x1b[?1049h\x1b[?25l";
    ssize_t unused = write(STDOUT_FILENO, seq, strlen(seq));
    (void)unused;
    return 0;
}

static void get_term_size(int *rows, int *cols) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 2 && ws.ws_col > 10) {
        *rows = ws.ws_row;
        *cols = ws.ws_col;
    } else {
        *rows = 24;
        *cols = 80;
    }
}

/* Scratch arena yalnızca viewport genişliği değiştiğinde O(1) sıfırlanır */
typedef struct {
    kr_arena lines;
    kr_arena spans;
    uint32_t line_count;
    uint32_t span_count;
    int      cur_col;
    int      cur_line_open;
    uint32_t cur_line_idx;
} kr_layout;

static void layout_begin(kr_layout *L, kr_arena *scratch) {
    kr_arena_reset(scratch);
    kr_arena_init_slice(&L->lines, scratch->base, KR_SCRATCH_LINES_CAP);
    kr_arena_init_slice(&L->spans, scratch->base + KR_SCRATCH_LINES_CAP,
                        scratch->cap - KR_SCRATCH_LINES_CAP);
    L->line_count = 0;
    L->span_count = 0;
    L->cur_col = 0;
    L->cur_line_open = 0;
    L->cur_line_idx = 0;
}

static kr_vis_line *layout_new_line(kr_layout *L, uint8_t kind, uint8_t flags, uint16_t level) {
    uint32_t off = kr_arena_alloc(&L->lines, sizeof(kr_vis_line), _Alignof(kr_vis_line));
    if (off == KR_ARENA_INVALID) return NULL;
    kr_vis_line *ln = (kr_vis_line *)(L->lines.base + off);
    ln->span_start = L->span_count;
    ln->span_count = 0;
    ln->kind = kind;
    ln->flags = flags;
    ln->level = level;
    L->cur_line_idx = L->line_count++;
    L->cur_line_open = 1;
    L->cur_col = 0;
    return ln;
}

static void layout_push_span(
    kr_layout *L, uint32_t text_off, uint32_t text_len, uint32_t link_id, uint8_t flags
) {
    if (text_len == 0 || !L->cur_line_open) return;
    uint32_t off = kr_arena_alloc(&L->spans, sizeof(kr_vis_span), _Alignof(kr_vis_span));
    if (off == KR_ARENA_INVALID) return;
    kr_vis_span *sp = (kr_vis_span *)(L->spans.base + off);
    sp->text_off = text_off;
    sp->text_len = text_len;
    sp->link_id = link_id;
    sp->flags = flags;
    L->span_count++;

    kr_vis_line *lines = (kr_vis_line *)L->lines.base;
    lines[L->cur_line_idx].span_count++;
}

static void reflow_doc(const kr_doc *doc, kr_arena *scratch, kr_layout *L, int cols) {
    layout_begin(L, scratch);
    const kr_block *blocks = kr_doc_blocks(doc);
    int wrap_w = cols > 4 ? cols - 2 : cols;

    for (uint32_t i = 0; i < doc->block_count; i++) {
        const kr_block *b = &blocks[i];

        if (b->kind == KR_KIND_HR || b->kind == KR_KIND_BR) {
            layout_new_line(L, b->kind, b->flags, 0);
            continue;
        }
        if ((b->flags & KR_BLK_NEW_PARA) || !L->cur_line_open) {
            if (L->line_count > 0 &&
                (b->kind == KR_KIND_P || b->kind == KR_KIND_H1 || b->kind == KR_KIND_H2 ||
                b->kind == KR_KIND_H3 || b->kind == KR_KIND_PRE || b->kind == KR_KIND_QUOTE)) {
                layout_new_line(L, KR_KIND_BR, 0, 0);
                }
                layout_new_line(L, b->kind, b->flags, b->level);
        }

        const uint8_t *txt = doc->text.base + b->text_off;
        size_t len = b->text_len;
        size_t pos = 0;

        if (b->flags & KR_BLK_PREWRAP) {
            size_t seg_start = 0;
            while (pos < len) {
                if (txt[pos] == '\n') {
                    layout_push_span(L, b->text_off + (uint32_t)seg_start,
                                     (uint32_t)(pos - seg_start), b->link_id, b->flags);
                    layout_new_line(L, b->kind, b->flags, b->level);
                    pos++;
                    seg_start = pos;
                } else {
                    pos++;
                }
            }
            if (pos > seg_start) {
                layout_push_span(L, b->text_off + (uint32_t)seg_start,
                                 (uint32_t)(pos - seg_start), b->link_id, b->flags);
            }
            continue;
        }

        int indent = (b->kind == KR_KIND_QUOTE ? b->level * 2 : 0) +
        (b->kind == KR_KIND_LI ? (b->level > 1 ? (b->level - 1) * 2 : 0) : 0);
        int eff_w = wrap_w - indent;
        if (eff_w < 10) eff_w = 10;

        size_t seg_start = 0;
        size_t last_sp_pos = SIZE_MAX;
        int    last_sp_col = 0;

        while (pos < len) {
            uint32_t cp = 0;
            size_t step = kr_utf8_next(txt, len, pos, &cp);
            int w = kr_cp_width(cp);

            if (cp == ' ' || cp == '\t') {
                last_sp_pos = pos;
                last_sp_col = L->cur_col;
            }
            if (L->cur_col + w > eff_w && L->cur_col > 0) {
                if (last_sp_pos != SIZE_MAX && last_sp_pos > seg_start) {
                    layout_push_span(L, b->text_off + (uint32_t)seg_start,
                                     (uint32_t)(last_sp_pos - seg_start), b->link_id, b->flags);
                    layout_new_line(L, b->kind, (uint8_t)(b->flags & ~KR_BLK_NEW_PARA), b->level);
                    pos = last_sp_pos + 1;
                    seg_start = pos;
                    last_sp_pos = SIZE_MAX;
                    (void)last_sp_col;
                    continue;
                } else {
                    layout_push_span(L, b->text_off + (uint32_t)seg_start,
                                     (uint32_t)(pos - seg_start), b->link_id, b->flags);
                    layout_new_line(L, b->kind, (uint8_t)(b->flags & ~KR_BLK_NEW_PARA), b->level);
                    seg_start = pos;
                    last_sp_pos = SIZE_MAX;
                }
            }
            L->cur_col += w;
            pos += step;
        }
        if (pos > seg_start) {
            layout_push_span(L, b->text_off + (uint32_t)seg_start,
                             (uint32_t)(pos - seg_start), b->link_id, b->flags);
        }
    }
    scratch->used = L->lines.used + L->spans.used;
    if (scratch->used > scratch->peak) scratch->peak = scratch->used;
}

typedef struct {
    char   buf[16384];
    size_t len;
} kr_outbuf;

static void ob_flush(kr_outbuf *ob) {
    if (ob->len > 0) {
        size_t sent = 0;
        while (sent < ob->len) {
            ssize_t n = write(STDOUT_FILENO, ob->buf + sent, ob->len - sent);
            if (n <= 0) break;
            sent += (size_t)n;
        }
        ob->len = 0;
    }
}

static void ob_append(kr_outbuf *ob, const char *s, size_t n) {
    if (n > sizeof(ob->buf) - ob->len) {
        ob_flush(ob);
    }
    if (n >= sizeof(ob->buf)) {
        size_t sent = 0;
        while (sent < n) {
            ssize_t w = write(STDOUT_FILENO, s + sent, n - sent);
            if (w <= 0) break;
            sent += (size_t)w;
        }
        return;
    }
    memcpy(ob->buf + ob->len, s, n);
    ob->len += n;
}

static void ob_str(kr_outbuf *ob, const char *s) {
    ob_append(ob, s, strlen(s));
}

static void render_frame(
    const kr_doc *doc, const kr_layout *L, const kr_arena *scratch,
    const char *url, int rows, int cols, uint32_t scroll_y,
    int hint_mode, const char *hint_buf, int cookie_count, const char *status_msg
) {
    kr_outbuf ob;
    ob.len = 0;
    const kr_vis_line *lines = (const kr_vis_line *)L->lines.base;
    const kr_vis_span *spans = (const kr_vis_span *)L->spans.base;
    int view_rows = rows > 2 ? rows - 1 : 1;

    ob_str(&ob, "\x1b[H");
    for (int r = 0; r < view_rows; r++) {
        uint32_t idx = scroll_y + (uint32_t)r;
        ob_str(&ob, "\x1b[2K");
        if (idx >= L->line_count) {
            ob_str(&ob, "\x1b[90m~\x1b[0m\r\n");
            continue;
        }
        const kr_vis_line *ln = &lines[idx];
        if (ln->kind == KR_KIND_HR) {
            ob_str(&ob, "\x1b[90m");
            for (int c = 0; c < cols - 2; c++) ob_str(&ob, "\xE2\x94\x80");
            ob_str(&ob, "\x1b[0m\r\n");
            continue;
        }
        if (ln->kind == KR_KIND_BR) {
            ob_str(&ob, "\r\n");
            continue;
        }
        if (ln->kind == KR_KIND_QUOTE) {
            for (uint16_t q = 0; q < ln->level; q++) ob_str(&ob, "\x1b[36m\xE2\x94\x82 \x1b[0m");
        } else if (ln->kind == KR_KIND_LI && ln->level > 1) {
            for (uint16_t k = 1; k < ln->level; k++) ob_str(&ob, "  ");
        }

        for (uint32_t s = 0; s < ln->span_count; s++) {
            const kr_vis_span *sp = &spans[ln->span_start + s];
            int styled = 0;
            if (ln->kind == KR_KIND_H1 || ln->kind == KR_KIND_H2) {
                ob_str(&ob, "\x1b[1;33m"); styled = 1;
            } else if (ln->kind >= KR_KIND_H3 && ln->kind <= KR_KIND_H6) {
                ob_str(&ob, "\x1b[1;36m"); styled = 1;
            } else if (sp->link_id != KR_NO_LINK) {
                ob_str(&ob, "\x1b[4;34m"); styled = 1;
            } else if (sp->flags & KR_BLK_MONO) {
                ob_str(&ob, "\x1b[32m"); styled = 1;
            } else if (sp->flags & KR_BLK_BOLD) {
                ob_str(&ob, "\x1b[1m"); styled = 1;
            } else if (sp->flags & KR_BLK_ITALIC) {
                ob_str(&ob, "\x1b[3m"); styled = 1;
            }

            ob_append(&ob, (const char *)(doc->text.base + sp->text_off), sp->text_len);
            if (styled) ob_str(&ob, "\x1b[0m");
            if (hint_mode && sp->link_id != KR_NO_LINK) {
                char tag[24];
                snprintf(tag, sizeof(tag), "\x1b[1;43;30m[%u]\x1b[0m", sp->link_id + 1);
                ob_str(&ob, tag);
            }
        }
        ob_str(&ob, "\r\n");
    }

    /* Durum çubuğu */
    char bar[512];
    int pct = (L->line_count <= (uint32_t)view_rows) ? 100 :
    (int)(((uint64_t)(scroll_y + (uint32_t)view_rows) * 100u) / L->line_count);
    if (pct > 100) pct = 100;

    if (hint_mode) {
        snprintf(bar, sizeof(bar),
                 "Baglanti no [Enter git / Esc iptal]: %s (%u baglanti)",
                 hint_buf, doc->link_count);
    } else if (status_msg && status_msg[0]) {
        snprintf(bar, sizeof(bar), "%s", status_msg);
    } else {
        const char *ttl = doc->title[0] ? doc->title : url;
        snprintf(bar, sizeof(bar),
                 "%.48s | %d%% | %s | L:%u C:%d | doc:%zuK scr:%zuK | j/k gg/G f b q",
                 ttl, pct, kr_charset_label(doc->charset), doc->link_count,
                 cookie_count, kr_doc_used_bytes(doc) / 1024u, scratch->used / 1024u);
    }
    ob_str(&ob, "\x1b[7;2K");
    ob_append(&ob, bar, strnlen(bar, (size_t)cols));
    ob_str(&ob, "\x1b[0m");
    ob_flush(&ob);
}

void kr_doc_dump_stdout(const kr_doc *doc, int cols) {
    kr_arena scratch;
    if (kr_arena_init_mmap(&scratch, KR_SCRATCH_CAP) != 0) return;
    kr_layout L;
    reflow_doc(doc, &scratch, &L, cols);

    const kr_vis_line *lines = (const kr_vis_line *)L.lines.base;
    const kr_vis_span *spans = (const kr_vis_span *)L.spans.base;

    for (uint32_t i = 0; i < L.line_count; i++) {
        const kr_vis_line *ln = &lines[i];
        if (ln->kind == KR_KIND_HR) {
            for (int c = 0; c < cols - 2; c++) fputs("\xE2\x94\x80", stdout);
            putchar('\n');
            continue;
        }
        if (ln->kind == KR_KIND_BR) {
            putchar('\n');
            continue;
        }
        for (uint32_t s = 0; s < ln->span_count; s++) {
            const kr_vis_span *sp = &spans[ln->span_start + s];
            fwrite(doc->text.base + sp->text_off, 1, sp->text_len, stdout);
        }
        putchar('\n');
    }
    kr_arena_destroy(&scratch);
}

static int read_key(int fd) {
    uint8_t c;
    ssize_t n = read(fd, &c, 1);
    if (n <= 0) return -1;
    if (c != 0x1B) return c;

    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    if (poll(&pfd, 1, 25) <= 0) return 0x1B;
    uint8_t seq[4];
    ssize_t k = read(fd, seq, 3);
    if (k >= 2 && seq[0] == '[') {
        if (seq[1] == 'A') return 1001; /* Up */
            if (seq[1] == 'B') return 1002; /* Down */
                if (seq[1] == '5') return 1003; /* PgUp */
                    if (seq[1] == '6') return 1004; /* PgDn */
    }
    return 0x1B;
}

int kr_tui_run(const char *start_url, int reader_mode) {
    kr_doc doc;
    kr_arena scratch;
    if (kr_doc_init(&doc) != 0) return 1;
    if (kr_arena_init_mmap(&scratch, KR_SCRATCH_CAP) != 0) {
        kr_doc_destroy(&doc);
        return 1;
    }

    if (pipe(g_winch_pipe) == 0) {
        fcntl(g_winch_pipe[0], F_SETFL, O_NONBLOCK);
        fcntl(g_winch_pipe[1], F_SETFL, O_NONBLOCK);
        fcntl(g_winch_pipe[0], F_SETFD, FD_CLOEXEC);
        fcntl(g_winch_pipe[1], F_SETFD, FD_CLOEXEC);
        signal(SIGWINCH, on_sigwinch);
    }
    signal(SIGTERM, on_sigterm);
    signal(SIGINT, on_sigterm);

    kr_cookie_jar jar;
    memset(&jar, 0, sizeof(jar));
    kr_hist_entry hist[KR_MAX_HISTORY];
    int hist_top = 0;

    char cur_url[KR_MAX_URL_LEN];
    char status_msg[256] = "";
    snprintf(cur_url, sizeof(cur_url), "%s", start_url);

    kr_fetch_status st = kr_fetch_to_doc(
        start_url, &doc, &jar, reader_mode, cur_url, sizeof(cur_url),
                                         status_msg, sizeof(status_msg)
    );
    if (st != KR_FETCH_OK && doc.block_count == 0) {
        fprintf(stderr, "kirginc-reader: %s\n", status_msg[0] ? status_msg : "yukleme hatasi");
        kr_arena_destroy(&scratch);
        kr_doc_destroy(&doc);
        return 1;
    }

    if (term_enter_raw() != 0) {
        kr_doc_dump_stdout(&doc, 80);
        kr_arena_destroy(&scratch);
        kr_doc_destroy(&doc);
        return 0;
    }

    int rows = 24, cols = 80;
    get_term_size(&rows, &cols);
    kr_layout L;
    reflow_doc(&doc, &scratch, &L, cols);

    uint32_t scroll_y = 0;
    int pending_g = 0;
    int hint_mode = 0;
    char hint_buf[16] = "";
    size_t hint_len = 0;

    while (!g_quit_req) {
        render_frame(&doc, &L, &scratch, cur_url, rows, cols, scroll_y,
                     hint_mode, hint_buf, jar.count, status_msg);
        status_msg[0] = '\0';

        struct pollfd pfds[2];
        pfds[0].fd = STDIN_FILENO;
        pfds[0].events = POLLIN;
        pfds[1].fd = g_winch_pipe[0];
        pfds[1].events = (g_winch_pipe[0] >= 0) ? POLLIN : 0;

        int pr = poll(pfds, (g_winch_pipe[0] >= 0) ? 2 : 1, -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (g_winch_pipe[0] >= 0 && (pfds[1].revents & POLLIN)) {
            char drain[16];
            ssize_t unused = read(g_winch_pipe[0], drain, sizeof(drain));
            (void)unused;
            int nr = 0, nc = 0;
            get_term_size(&nr, &nc);
            if (nc != cols) {
                cols = nc;
                rows = nr;
                reflow_doc(&doc, &scratch, &L, cols);
                if (scroll_y >= L.line_count) scroll_y = L.line_count ? L.line_count - 1 : 0;
            } else {
                rows = nr;
            }
            continue;
        }
        if (!(pfds[0].revents & POLLIN)) continue;

        int key = read_key(STDIN_FILENO);
        if (key < 0 || key == 3) break; /* Ctrl+C */

            if (hint_mode) {
                if (key == 0x1B) {
                    hint_mode = 0;
                    hint_len = 0;
                    hint_buf[0] = '\0';
                } else if (key == 127 || key == 8) {
                    if (hint_len > 0) hint_buf[--hint_len] = '\0';
                } else if (key >= '0' && key <= '9' && hint_len + 1 < sizeof(hint_buf)) {
                    hint_buf[hint_len++] = (char)key;
                    hint_buf[hint_len] = '\0';
                } else if (key == '\r' || key == '\n') {
                    unsigned long idx = strtoul(hint_buf, NULL, 10);
                    hint_mode = 0;
                    hint_len = 0;
                    hint_buf[0] = '\0';
                    if (idx >= 1 && idx <= doc.link_count) {
                        const kr_link *lk = &kr_doc_links(&doc)[idx - 1];
                        char rel[KR_MAX_URL_LEN];
                        size_t rlen = lk->url_len < sizeof(rel) - 1 ? lk->url_len : sizeof(rel) - 1;
                        memcpy(rel, doc.urls.base + lk->url_off, rlen);
                        rel[rlen] = '\0';

                        kr_url base;
                        memset(&base, 0, sizeof(base));
                        int has_base = (kr_url_parse(cur_url, &base) == 0);
                        char target[KR_MAX_URL_LEN];
                        if (has_base) {
                            if (kr_url_resolve(&base, rel, target, sizeof(target)) != 0) {
                                snprintf(target, sizeof(target), "%s", rel);
                            }
                        } else {
                            snprintf(target, sizeof(target), "%s", rel);
                        }
                        if (hist_top < KR_MAX_HISTORY) {
                            snprintf(hist[hist_top].url, sizeof(hist[hist_top].url), "%s", cur_url);
                            hist[hist_top].scroll_y = scroll_y;
                            hist_top++;
                        }
                        char new_url[KR_MAX_URL_LEN];
                        snprintf(new_url, sizeof(new_url), "%s", target);
                        if (kr_fetch_to_doc(target, &doc, &jar, reader_mode, new_url,
                            sizeof(new_url), status_msg, sizeof(status_msg)) == KR_FETCH_OK) {
                            snprintf(cur_url, sizeof(cur_url), "%s", new_url);
                        scroll_y = 0;
                        reflow_doc(&doc, &scratch, &L, cols);
                            }
                    }
                }
                continue;
            }

            int view_rows = rows > 2 ? rows - 1 : 1;
            uint32_t max_scroll = (L.line_count > (uint32_t)view_rows)
            ? (L.line_count - (uint32_t)view_rows) : 0;

            if (key == 'q') {
                break;
            } else if (key == 'j' || key == 1002) {
                if (scroll_y < max_scroll) scroll_y++;
                pending_g = 0;
            } else if (key == 'k' || key == 1001) {
                if (scroll_y > 0) scroll_y--;
                pending_g = 0;
            } else if (key == ' ' || key == 1004) {
                scroll_y += (uint32_t)view_rows;
                if (scroll_y > max_scroll) scroll_y = max_scroll;
                pending_g = 0;
            } else if (key == 1003) {
                scroll_y = (scroll_y > (uint32_t)view_rows) ? scroll_y - (uint32_t)view_rows : 0;
                pending_g = 0;
            } else if (key == 'G') {
                scroll_y = max_scroll;
                pending_g = 0;
            } else if (key == 'g') {
                if (pending_g) {
                    scroll_y = 0;
                    pending_g = 0;
                } else {
                    pending_g = 1;
                }
            } else if (key == 'f' && doc.link_count > 0) {
                hint_mode = 1;
                hint_len = 0;
                hint_buf[0] = '\0';
                pending_g = 0;
            } else if (key == 'r') {
                kr_fetch_to_doc(cur_url, &doc, &jar, reader_mode, cur_url,
                                sizeof(cur_url), status_msg, sizeof(status_msg));
                reflow_doc(&doc, &scratch, &L, cols);
                if (scroll_y > max_scroll) scroll_y = 0;
                pending_g = 0;
            } else if (key == 'b' && hist_top > 0) {
                hist_top--;
                char prev_url[KR_MAX_URL_LEN];
                snprintf(prev_url, sizeof(prev_url), "%s", hist[hist_top].url);
                uint32_t prev_y = hist[hist_top].scroll_y;
                if (kr_fetch_to_doc(prev_url, &doc, &jar, reader_mode, cur_url,
                    sizeof(cur_url), status_msg, sizeof(status_msg)) == KR_FETCH_OK) {
                    reflow_doc(&doc, &scratch, &L, cols);
                scroll_y = prev_y;
                    }
                    pending_g = 0;
            } else {
                pending_g = 0;
            }
    }

    term_restore();
    if (g_winch_pipe[0] >= 0) { close(g_winch_pipe[0]); close(g_winch_pipe[1]); }
    kr_arena_destroy(&scratch);
    kr_doc_destroy(&doc);
    return 0;
}
