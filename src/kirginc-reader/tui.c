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
    int prompt_mode, const char *prompt_label, const char *prompt_buf,
    int cookie_count, const char *status_msg
) {
    int hint_mode = (prompt_mode == 1);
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

    if (prompt_mode != 0) {
        const char *pl = prompt_label ? prompt_label : "";
        const char *pb = prompt_buf ? prompt_buf : "";
        size_t pl_len = strlen(pl);
        size_t pb_len = strlen(pb);
        size_t max_w = (cols > 1 && (size_t)cols < sizeof(bar) - 1) ? (size_t)cols : sizeof(bar) - 1;
        size_t pos = 0;
        if (pl_len > max_w) pl_len = max_w;
        memcpy(bar, pl, pl_len);
        pos = pl_len;
        if (pos < max_w && pb_len > 0) {
            size_t avail = max_w - pos;
            const char *tail = pb;
            if (pb_len > avail) {
                tail = pb + (pb_len - avail);
                while (*tail && (((unsigned char)*tail & 0xC0u) == 0x80u)) tail++;
            }
            size_t tlen = strlen(tail);
            if (tlen > max_w - pos) tlen = max_w - pos;
            memcpy(bar + pos, tail, tlen);
            pos += tlen;
        }
        bar[pos] = '\0';
    } else if (status_msg && status_msg[0]) {
        snprintf(bar, sizeof(bar), "%s", status_msg);
    } else {
        const char *ttl = doc->title[0] ? doc->title : url;
        snprintf(bar, sizeof(bar),
                 "%.36s | %d%% | %s | L:%u F:%u C:%d | doc:%zuK scr:%zuK | j/k f F / ^L ^R b c q",
                 ttl, pct, kr_charset_label(doc->charset), doc->link_count,
                 doc->form_count, cookie_count,
                 kr_doc_used_bytes(doc) / 1024u, scratch->used / 1024u);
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

static unsigned char tui_ascii_lc(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c + 32) : c;
}

static int tui_ci_contains(const char *hay, size_t hlen, const char *ndl, size_t nlen) {
    if (nlen == 0) return 1;
    if (nlen > hlen) return 0;
    for (size_t i = 0; i + nlen <= hlen; i++) {
        size_t j = 0;
        while (j < nlen && tui_ascii_lc((unsigned char)hay[i + j]) ==
                           tui_ascii_lc((unsigned char)ndl[j])) {
            j++;
        }
        if (j == nlen) return 1;
    }
    return 0;
}

static uint32_t tui_find_line(
    const kr_doc *doc, const kr_layout *L, const char *q,
    uint32_t start_line, int dir
) {
    if (!q || !q[0] || L->line_count == 0) return UINT32_MAX;
    size_t qlen = strlen(q);
    uint32_t n = L->line_count;
    start_line %= n;
    const kr_vis_line *lines = (const kr_vis_line *)L->lines.base;
    const kr_vis_span *spans = (const kr_vis_span *)L->spans.base;
    for (uint32_t step = 0; step < n; step++) {
        uint32_t idx = (dir >= 0)
            ? (uint32_t)((start_line + step) % n)
            : (uint32_t)((start_line + n - (step % n)) % n);
        const kr_vis_line *ln = &lines[idx];
        char lbuf[1024];
        size_t lpos = 0;
        for (uint32_t si = 0; si < ln->span_count && lpos < sizeof(lbuf); si++) {
            const kr_vis_span *sp = &spans[ln->span_start + si];
            size_t cp = sp->text_len;
            if (cp > sizeof(lbuf) - lpos) cp = sizeof(lbuf) - lpos;
            memcpy(lbuf + lpos, doc->text.base + sp->text_off, cp);
            lpos += cp;
        }
        if (tui_ci_contains(lbuf, lpos, q, qlen)) return idx;
    }
    return UINT32_MAX;
}

static void tui_format_cookies(const kr_cookie_jar *jar, char *out, size_t cap) {
    if (jar->count <= 0) {
        snprintf(out, cap, "Cerez yok (salt-okunur)");
        return;
    }
    int n = snprintf(out, cap, "Cerez(%d): ", jar->count);
    size_t pos = (n > 0 && (size_t)n < cap) ? (size_t)n : cap - 1;
    for (int i = 0; i < jar->count && pos + 8 < cap; i++) {
        const kr_cookie *ck = &jar->items[i];
        int w = snprintf(out + pos, cap - pos, "%s%s=%s@%s",
                         i ? "; " : "", ck->name, ck->value, ck->domain);
        if (w <= 0) break;
        if ((size_t)w >= cap - pos) { pos = cap - 1; break; }
        pos += (size_t)w;
    }
    out[pos] = '\0';
}

static void tui_prompt_backspace(char *buf, size_t *len) {
    while (*len > 0) {
        unsigned char ch = (unsigned char)buf[--(*len)];
        buf[*len] = '\0';
        if ((ch & 0xC0u) != 0x80u) break;
    }
}

static int read_key(int fd) {
    uint8_t c;
    ssize_t n = read(fd, &c, 1);
    if (n <= 0) return -1;
    if (c != 0x1B) return c;

    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    if (poll(&pfd, 1, 25) <= 0) return 0x1B;
    uint8_t seq[8];
    ssize_t k = read(fd, seq, sizeof(seq));
    if (k >= 2 && seq[0] == '[') {
        if (seq[1] == 'A') return 1001; /* Up */
        if (seq[1] == 'B') return 1002; /* Down */
        if (seq[1] == '5') return 1003; /* PgUp */
        if (seq[1] == '6') return 1004; /* PgDn */
        if (k >= 5 && seq[1] == '1' && seq[2] == ';' && seq[3] == '3') {
            if (seq[4] == 'D') return 1005; /* Alt+Left */
            if (seq[4] == 'C') return 1006; /* Alt+Right */
        }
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
    /* prompt_mode: 0=yok, 1=link hint, 2=adres(Ctrl+L), 3=ara(/), 4=form no, 5=form girdi */
    int prompt_mode = 0;
    char prompt_label[128] = "";
    char prompt_buf[KR_MAX_URL_LEN] = "";
    size_t prompt_len = 0;
    char last_search[128] = "";

    kr_hist_entry fwd[16];
    int fwd_top = 0;

    uint32_t form_sel = 0;
    uint32_t form_edit_map[8];
    char form_vals[8][256];
    size_t form_edit_count = 0;
    size_t form_step = 0;

    while (!g_quit_req) {
        render_frame(&doc, &L, &scratch, cur_url, rows, cols, scroll_y,
                     prompt_mode, prompt_label, prompt_buf, jar.count, status_msg);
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

        int view_rows = rows > 2 ? rows - 1 : 1;
        uint32_t max_scroll = (L.line_count > (uint32_t)view_rows)
            ? (L.line_count - (uint32_t)view_rows) : 0;

        if (prompt_mode != 0) {
            if (key == 0x1B) {
                prompt_mode = 0;
                prompt_len = 0;
                prompt_buf[0] = '\0';
            } else if (key == 21) { /* Ctrl+U */
                prompt_len = 0;
                prompt_buf[0] = '\0';
            } else if (key == 127 || key == 8) {
                tui_prompt_backspace(prompt_buf, &prompt_len);
            } else if (key == '\r' || key == '\n') {
                int pm = prompt_mode;
                prompt_mode = 0;
                if (pm == 1) {
                    unsigned long lidx = strtoul(prompt_buf, NULL, 10);
                    prompt_len = 0;
                    prompt_buf[0] = '\0';
                    if (lidx >= 1 && lidx <= doc.link_count) {
                        const kr_link *lk = &kr_doc_links(&doc)[lidx - 1];
                        char rel[KR_MAX_URL_LEN];
                        size_t rlen = lk->url_len < sizeof(rel) - 1 ? lk->url_len : sizeof(rel) - 1;
                        memcpy(rel, doc.urls.base + lk->url_off, rlen);
                        rel[rlen] = '\0';
                        kr_url base;
                        memset(&base, 0, sizeof(base));
                        char target[KR_MAX_URL_LEN];
                        if (kr_url_parse(cur_url, &base) == 0 &&
                            kr_url_resolve(&base, rel, target, sizeof(target)) == 0) {
                            /* ok */
                        } else {
                            snprintf(target, sizeof(target), "%s", rel);
                        }
                        if (hist_top < KR_MAX_HISTORY) {
                            snprintf(hist[hist_top].url, sizeof(hist[hist_top].url), "%s", cur_url);
                            hist[hist_top].scroll_y = scroll_y;
                            hist_top++;
                        }
                        fwd_top = 0;
                        char new_url[KR_MAX_URL_LEN];
                        snprintf(new_url, sizeof(new_url), "%s", target);
                        if (kr_fetch_to_doc(target, &doc, &jar, reader_mode, new_url,
                                            sizeof(new_url), status_msg, sizeof(status_msg)) == KR_FETCH_OK) {
                            snprintf(cur_url, sizeof(cur_url), "%s", new_url);
                            scroll_y = 0;
                            reflow_doc(&doc, &scratch, &L, cols);
                        }
                    }
                } else if (pm == 2) {
                    char target[KR_MAX_URL_LEN];
                    snprintf(target, sizeof(target), "%s", prompt_buf);
                    prompt_len = 0;
                    prompt_buf[0] = '\0';
                    if (target[0]) {
                        if (hist_top < KR_MAX_HISTORY) {
                            snprintf(hist[hist_top].url, sizeof(hist[hist_top].url), "%s", cur_url);
                            hist[hist_top].scroll_y = scroll_y;
                            hist_top++;
                        }
                        fwd_top = 0;
                        char new_url[KR_MAX_URL_LEN];
                        snprintf(new_url, sizeof(new_url), "%s", target);
                        if (kr_fetch_to_doc(target, &doc, &jar, reader_mode, new_url,
                                            sizeof(new_url), status_msg, sizeof(status_msg)) == KR_FETCH_OK) {
                            snprintf(cur_url, sizeof(cur_url), "%s", new_url);
                            scroll_y = 0;
                            reflow_doc(&doc, &scratch, &L, cols);
                        }
                    }
                } else if (pm == 3) {
                    if (prompt_buf[0]) {
                        snprintf(last_search, sizeof(last_search), "%s", prompt_buf);
                    }
                    prompt_len = 0;
                    prompt_buf[0] = '\0';
                    uint32_t hit = tui_find_line(&doc, &L, last_search, scroll_y, 1);
                    if (hit != UINT32_MAX) {
                        scroll_y = (hit > max_scroll) ? max_scroll : hit;
                        snprintf(status_msg, sizeof(status_msg),
                                 "Bulundu (satir %u/%u): %.80s", hit + 1u, L.line_count, last_search);
                    } else {
                        snprintf(status_msg, sizeof(status_msg),
                                 "Bulunamadi: %.100s", last_search);
                    }
                } else if (pm == 4) {
                    unsigned long fidx = strtoul(prompt_buf, NULL, 10);
                    prompt_len = 0;
                    prompt_buf[0] = '\0';
                    if (fidx >= 1 && fidx <= doc.form_count) {
                        form_sel = (uint32_t)(fidx - 1u);
                        const kr_form *fm = &doc.forms[form_sel];
                        if (fm->method != 0) {
                            snprintf(status_msg, sizeof(status_msg),
                                     "POST formu Y0'da gonderilmez; Y3 (kirginc-webkit) onerilir");
                        } else {
                            form_edit_count = 0;
                            for (uint32_t i = 0; i < fm->input_count && form_edit_count < 8; i++) {
                                uint32_t gi = fm->input_start + i;
                                if (gi >= doc.form_input_count) break;
                                const kr_form_input *in = &doc.form_inputs[gi];
                                if (in->type == KR_INPUT_TEXT || in->type == KR_INPUT_SEARCH) {
                                    form_edit_map[form_edit_count] = gi;
                                    size_t vl = in->val_len < 255 ? in->val_len : 255;
                                    memcpy(form_vals[form_edit_count], doc.urls.base + in->val_off, vl);
                                    form_vals[form_edit_count][vl] = '\0';
                                    form_edit_count++;
                                }
                            }
                            if (form_edit_count == 0) {
                                char target[KR_MAX_URL_LEN];
                                int rc = kr_form_build_get_url(&doc, form_sel, cur_url, NULL, 0,
                                                               target, sizeof(target));
                                if (rc == 0) {
                                    if (hist_top < KR_MAX_HISTORY) {
                                        snprintf(hist[hist_top].url, sizeof(hist[hist_top].url), "%s", cur_url);
                                        hist[hist_top].scroll_y = scroll_y;
                                        hist_top++;
                                    }
                                    fwd_top = 0;
                                    char new_url[KR_MAX_URL_LEN];
                                    snprintf(new_url, sizeof(new_url), "%s", target);
                                    if (kr_fetch_to_doc(target, &doc, &jar, reader_mode, new_url,
                                                        sizeof(new_url), status_msg, sizeof(status_msg)) == KR_FETCH_OK) {
                                        snprintf(cur_url, sizeof(cur_url), "%s", new_url);
                                        scroll_y = 0;
                                        reflow_doc(&doc, &scratch, &L, cols);
                                    }
                                } else {
                                    snprintf(status_msg, sizeof(status_msg), "Form URL olusturulamadi (%d)", rc);
                                }
                            } else {
                                form_step = 0;
                                const kr_form_input *in0 = &doc.form_inputs[form_edit_map[0]];
                                char nm[64];
                                size_t nl = in0->name_len < sizeof(nm) - 1 ? in0->name_len : sizeof(nm) - 1;
                                memcpy(nm, doc.urls.base + in0->name_off, nl);
                                nm[nl] = '\0';
                                snprintf(prompt_label, sizeof(prompt_label),
                                         "Form %u [%s] (^U temizle, Enter gonder): ",
                                         (unsigned)(form_sel + 1u), nm[0] ? nm : "girdi");
                                snprintf(prompt_buf, sizeof(prompt_buf), "%s", form_vals[0]);
                                prompt_len = strlen(prompt_buf);
                                prompt_mode = 5;
                            }
                        }
                    }
                } else if (pm == 5) {
                    snprintf(form_vals[form_step], sizeof(form_vals[form_step]), "%.255s", prompt_buf);
                    prompt_len = 0;
                    prompt_buf[0] = '\0';
                    form_step++;
                    if (form_step < form_edit_count) {
                        const kr_form_input *in = &doc.form_inputs[form_edit_map[form_step]];
                        char nm[64];
                        size_t nl = in->name_len < sizeof(nm) - 1 ? in->name_len : sizeof(nm) - 1;
                        memcpy(nm, doc.urls.base + in->name_off, nl);
                        nm[nl] = '\0';
                        snprintf(prompt_label, sizeof(prompt_label),
                                 "Form %u [%s] (%zu/%zu): ",
                                 (unsigned)(form_sel + 1u), nm[0] ? nm : "girdi",
                                 form_step + 1u, form_edit_count);
                        snprintf(prompt_buf, sizeof(prompt_buf), "%s", form_vals[form_step]);
                        prompt_len = strlen(prompt_buf);
                        prompt_mode = 5;
                    } else {
                        const char *ptrs[8];
                        for (size_t i = 0; i < form_edit_count; i++) ptrs[i] = form_vals[i];
                        char target[KR_MAX_URL_LEN];
                        int rc = kr_form_build_get_url(&doc, form_sel, cur_url, ptrs,
                                                       form_edit_count, target, sizeof(target));
                        if (rc == 0) {
                            if (hist_top < KR_MAX_HISTORY) {
                                snprintf(hist[hist_top].url, sizeof(hist[hist_top].url), "%s", cur_url);
                                hist[hist_top].scroll_y = scroll_y;
                                hist_top++;
                            }
                            fwd_top = 0;
                            char new_url[KR_MAX_URL_LEN];
                            snprintf(new_url, sizeof(new_url), "%s", target);
                            if (kr_fetch_to_doc(target, &doc, &jar, reader_mode, new_url,
                                                sizeof(new_url), status_msg, sizeof(status_msg)) == KR_FETCH_OK) {
                                snprintf(cur_url, sizeof(cur_url), "%s", new_url);
                                scroll_y = 0;
                                reflow_doc(&doc, &scratch, &L, cols);
                            }
                        } else if (rc == -2) {
                            snprintf(status_msg, sizeof(status_msg),
                                     "POST formu Y0'da gonderilmez; Y3 (kirginc-webkit) onerilir");
                        } else {
                            snprintf(status_msg, sizeof(status_msg), "Form URL olusturulamadi (%d)", rc);
                        }
                    }
                }
            } else if ((prompt_mode == 1 || prompt_mode == 4)) {
                if (key >= '0' && key <= '9' && prompt_len < 12) {
                    prompt_buf[prompt_len++] = (char)key;
                    prompt_buf[prompt_len] = '\0';
                }
            } else if (key >= 32 && key <= 255 && key != 127 &&
                       prompt_len + 1 < sizeof(prompt_buf)) {
                prompt_buf[prompt_len++] = (char)key;
                prompt_buf[prompt_len] = '\0';
            }
            continue;
        }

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
            prompt_mode = 1;
            prompt_len = 0;
            prompt_buf[0] = '\0';
            snprintf(prompt_label, sizeof(prompt_label),
                     "Baglanti (1-%u) [Enter/Esc]: ", doc.link_count);
            pending_g = 0;
        } else if (key == 'F') {
            pending_g = 0;
            if (doc.form_count == 0) {
                snprintf(status_msg, sizeof(status_msg), "Bu sayfada form yok");
            } else if (doc.form_count == 1) {
                form_sel = 0;
                const kr_form *fm = &doc.forms[0];
                if (fm->method != 0) {
                    snprintf(status_msg, sizeof(status_msg),
                             "POST formu Y0'da gonderilmez; Y3 (kirginc-webkit) onerilir");
                } else {
                    form_edit_count = 0;
                    for (uint32_t i = 0; i < fm->input_count && form_edit_count < 8; i++) {
                        uint32_t gi = fm->input_start + i;
                        if (gi >= doc.form_input_count) break;
                        const kr_form_input *in = &doc.form_inputs[gi];
                        if (in->type == KR_INPUT_TEXT || in->type == KR_INPUT_SEARCH) {
                            form_edit_map[form_edit_count] = gi;
                            size_t vl = in->val_len < 255 ? in->val_len : 255;
                            memcpy(form_vals[form_edit_count], doc.urls.base + in->val_off, vl);
                            form_vals[form_edit_count][vl] = '\0';
                            form_edit_count++;
                        }
                    }
                    if (form_edit_count == 0) {
                        char target[KR_MAX_URL_LEN];
                        if (kr_form_build_get_url(&doc, 0, cur_url, NULL, 0,
                                                  target, sizeof(target)) == 0) {
                            if (hist_top < KR_MAX_HISTORY) {
                                snprintf(hist[hist_top].url, sizeof(hist[hist_top].url), "%s", cur_url);
                                hist[hist_top].scroll_y = scroll_y;
                                hist_top++;
                            }
                            fwd_top = 0;
                            char new_url[KR_MAX_URL_LEN];
                            snprintf(new_url, sizeof(new_url), "%s", target);
                            if (kr_fetch_to_doc(target, &doc, &jar, reader_mode, new_url,
                                                sizeof(new_url), status_msg, sizeof(status_msg)) == KR_FETCH_OK) {
                                snprintf(cur_url, sizeof(cur_url), "%s", new_url);
                                scroll_y = 0;
                                reflow_doc(&doc, &scratch, &L, cols);
                            }
                        } else {
                            snprintf(status_msg, sizeof(status_msg), "Form URL olusturulamadi");
                        }
                    } else {
                        form_step = 0;
                        const kr_form_input *in0 = &doc.form_inputs[form_edit_map[0]];
                        char nm[64];
                        size_t nl = in0->name_len < sizeof(nm) - 1 ? in0->name_len : sizeof(nm) - 1;
                        memcpy(nm, doc.urls.base + in0->name_off, nl);
                        nm[nl] = '\0';
                        snprintf(prompt_label, sizeof(prompt_label),
                                 "Form 1 [%s] (^U temizle, Enter gonder): ", nm[0] ? nm : "girdi");
                        snprintf(prompt_buf, sizeof(prompt_buf), "%s", form_vals[0]);
                        prompt_len = strlen(prompt_buf);
                        prompt_mode = 5;
                    }
                }
            } else {
                prompt_mode = 4;
                prompt_len = 0;
                prompt_buf[0] = '\0';
                snprintf(prompt_label, sizeof(prompt_label),
                         "Form no (1-%u) [Enter/Esc]: ", doc.form_count);
            }
        } else if (key == 12) { /* Ctrl+L */
            prompt_mode = 2;
            snprintf(prompt_label, sizeof(prompt_label), "Adres (^U temizle, Enter git): ");
            snprintf(prompt_buf, sizeof(prompt_buf), "%s", cur_url);
            prompt_len = strlen(prompt_buf);
            pending_g = 0;
        } else if (key == '/') {
            prompt_mode = 3;
            snprintf(prompt_label, sizeof(prompt_label), "Ara: ");
            prompt_len = 0;
            prompt_buf[0] = '\0';
            pending_g = 0;
        } else if ((key == 'n' || key == 'N') && last_search[0]) {
            int dir = (key == 'n') ? 1 : -1;
            uint32_t st_line = (L.line_count > 0)
                ? (uint32_t)((dir > 0 ? scroll_y + 1u : scroll_y + L.line_count - 1u) % L.line_count)
                : 0;
            uint32_t hit = tui_find_line(&doc, &L, last_search, st_line, dir);
            if (hit != UINT32_MAX) {
                scroll_y = (hit > max_scroll) ? max_scroll : hit;
                snprintf(status_msg, sizeof(status_msg),
                         "Bulundu (satir %u/%u): %.80s", hit + 1u, L.line_count, last_search);
            } else {
                snprintf(status_msg, sizeof(status_msg), "Bulunamadi: %.100s", last_search);
            }
            pending_g = 0;
        } else if (key == 'c') {
            tui_format_cookies(&jar, status_msg, sizeof(status_msg));
            pending_g = 0;
        } else if (key == 'r' || key == 18) { /* r veya Ctrl+R */
            kr_fetch_to_doc(cur_url, &doc, &jar, reader_mode, cur_url,
                            sizeof(cur_url), status_msg, sizeof(status_msg));
            reflow_doc(&doc, &scratch, &L, cols);
            uint32_t new_max = (L.line_count > (uint32_t)view_rows)
                ? (L.line_count - (uint32_t)view_rows) : 0;
            if (scroll_y > new_max) scroll_y = new_max;
            pending_g = 0;
        } else if ((key == 'b' || key == 1005) && hist_top > 0) { /* b veya Alt+Sol */
            char saved_url[KR_MAX_URL_LEN];
            snprintf(saved_url, sizeof(saved_url), "%s", cur_url);
            uint32_t saved_y = scroll_y;
            hist_top--;
            char prev_url[KR_MAX_URL_LEN];
            snprintf(prev_url, sizeof(prev_url), "%s", hist[hist_top].url);
            uint32_t prev_y = hist[hist_top].scroll_y;
            if (kr_fetch_to_doc(prev_url, &doc, &jar, reader_mode, cur_url,
                                sizeof(cur_url), status_msg, sizeof(status_msg)) == KR_FETCH_OK) {
                if (fwd_top < 16) {
                    snprintf(fwd[fwd_top].url, sizeof(fwd[fwd_top].url), "%s", saved_url);
                    fwd[fwd_top].scroll_y = saved_y;
                    fwd_top++;
                }
                reflow_doc(&doc, &scratch, &L, cols);
                uint32_t new_max = (L.line_count > (uint32_t)view_rows)
                    ? (L.line_count - (uint32_t)view_rows) : 0;
                scroll_y = (prev_y > new_max) ? new_max : prev_y;
            }
            pending_g = 0;
        } else if (key == 1006 && fwd_top > 0) { /* Alt+Sag */
            char saved_url[KR_MAX_URL_LEN];
            snprintf(saved_url, sizeof(saved_url), "%s", cur_url);
            uint32_t saved_y = scroll_y;
            fwd_top--;
            char next_url[KR_MAX_URL_LEN];
            snprintf(next_url, sizeof(next_url), "%s", fwd[fwd_top].url);
            uint32_t next_y = fwd[fwd_top].scroll_y;
            if (kr_fetch_to_doc(next_url, &doc, &jar, reader_mode, cur_url,
                                sizeof(cur_url), status_msg, sizeof(status_msg)) == KR_FETCH_OK) {
                if (hist_top < KR_MAX_HISTORY) {
                    snprintf(hist[hist_top].url, sizeof(hist[hist_top].url), "%s", saved_url);
                    hist[hist_top].scroll_y = saved_y;
                    hist_top++;
                }
                reflow_doc(&doc, &scratch, &L, cols);
                uint32_t new_max = (L.line_count > (uint32_t)view_rows)
                    ? (L.line_count - (uint32_t)view_rows) : 0;
                scroll_y = (next_y > new_max) ? new_max : next_y;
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
