#define _POSIX_C_SOURCE 200809L
#include <limits.h>
#include <locale.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include <glib.h>
#include <libsoup/soup.h>
#include <libxml/HTMLparser.h>
#include <libxml/tree.h>
#include <ncurses.h>

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} TextBuf;

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static bool tb_reserve(TextBuf *tb, size_t extra) {
    if (tb->len + extra + 1 <= tb->cap) return true;
    size_t ncap = tb->cap ? tb->cap * 2 : 4096;
    while (ncap < tb->len + extra + 1) ncap *= 2;
    char *p = realloc(tb->data, ncap);
    if (!p) return false;
    tb->data = p;
    tb->cap = ncap;
    return true;
}

static void tb_push_char(TextBuf *tb, char c) {
    if (!tb_reserve(tb, 1)) return;
    tb->data[tb->len++] = c;
    tb->data[tb->len] = '\0';
}

static void tb_push_nl(TextBuf *tb) {
    if (tb->len == 0) return;
    if (tb->len >= 2 && tb->data[tb->len - 1] == '\n' && tb->data[tb->len - 2] == '\n') {
        return;
    }
    tb_push_char(tb, '\n');
}

static bool is_ascii_ws(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

static bool name_is_any(const xmlChar *name, const char *const *list) {
    for (size_t i = 0; list[i]; i++) {
        if (xmlStrcasecmp(name, BAD_CAST list[i]) == 0) return true;
    }
    return false;
}

static void extract_node(const xmlNode *node, TextBuf *tb, int in_pre) {
    static const char *const SKIP_TAGS[] = {
        "script", "style", "noscript", "nav", "aside", "footer", "header", "svg", "head", NULL
    };
    static const char *const BLOCK_TAGS[] = {
        "p", "div", "section", "article", "main", "h1", "h2", "h3", "h4", "h5", "h6",
        "li", "tr", "blockquote", "pre", "figure", "figcaption", "dt", "dd", "br", "hr", NULL
    };

    for (const xmlNode *cur = node; cur; cur = cur->next) {
        if (cur->type == XML_TEXT_NODE || cur->type == XML_CDATA_SECTION_NODE) {
            const char *s = (const char *)cur->content;
            if (!s) continue;
            bool prev_ws = (tb->len == 0 || tb->data[tb->len - 1] == '\n' || tb->data[tb->len - 1] == ' ');
            for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
                if (in_pre > 0) {
                    if (*p != '\r') tb_push_char(tb, (char)*p);
                } else if (is_ascii_ws(*p)) {
                    if (!prev_ws) {
                        tb_push_char(tb, ' ');
                        prev_ws = true;
                    }
                } else {
                    tb_push_char(tb, (char)*p);
                    prev_ws = false;
                }
            }
            continue;
        }
        if (cur->type != XML_ELEMENT_NODE || !cur->name) continue;
        if (name_is_any(cur->name, SKIP_TAGS)) continue;

        xmlChar *role = xmlGetProp(cur, BAD_CAST "role");
        if (role) {
            bool skip_role = (xmlStrcasecmp(role, BAD_CAST "navigation") == 0 ||
                              xmlStrcasecmp(role, BAD_CAST "complementary") == 0);
            xmlFree(role);
            if (skip_role) continue;
        }

        bool is_block = name_is_any(cur->name, BLOCK_TAGS);
        int next_pre = in_pre + ((xmlStrcasecmp(cur->name, BAD_CAST "pre") == 0 ||
                                  xmlStrcasecmp(cur->name, BAD_CAST "code") == 0) ? 1 : 0);
        if (is_block) tb_push_nl(tb);
        extract_node(cur->children, tb, next_pre);
        if (is_block) tb_push_nl(tb);
        else if (xmlStrcasecmp(cur->name, BAD_CAST "td") == 0 ||
                 xmlStrcasecmp(cur->name, BAD_CAST "th") == 0) {
            if (tb->len > 0 && tb->data[tb->len - 1] != ' ' && tb->data[tb->len - 1] != '\n') {
                tb_push_char(tb, ' ');
            }
        }
    }
}

static size_t split_lines(const TextBuf *tb, size_t **offs, size_t **lens) {
    size_t cap = 64, n = 0;
    *offs = malloc(cap * sizeof(size_t));
    *lens = malloc(cap * sizeof(size_t));
    if (!*offs || !*lens || !tb->data || tb->len == 0) return 0;

    size_t start = 0;
    for (size_t i = 0; i <= tb->len; i++) {
        if (i == tb->len || tb->data[i] == '\n') {
            if (n == cap) {
                cap *= 2;
                size_t *no = realloc(*offs, cap * sizeof(size_t));
                size_t *nl = realloc(*lens, cap * sizeof(size_t));
                if (!no || !nl) {
                    if (no) *offs = no;
                    if (nl) *lens = nl;
                    return n;
                }
                *offs = no;
                *lens = nl;
            }
            (*offs)[n] = start;
            (*lens)[n] = i - start;
            n++;
            start = i + 1;
        }
    }
    return n;
}

static void draw_screen(const TextBuf *tb, const size_t *offs, const size_t *lens,
                        size_t nlines, size_t scroll_y) {
    erase();
    int max_y = LINES > 0 ? LINES : 24;
    for (int row = 0; row < max_y; row++) {
        size_t idx = scroll_y + (size_t)row;
        if (idx >= nlines) break;
        if (lens[idx] == 0) continue;
        int n = lens[idx] > (size_t)INT_MAX ? INT_MAX : (int)lens[idx];
        mvaddnstr(row, 0, tb->data + offs[idx], n);
    }
    refresh();
}

static void sleep_ms(long ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000L;
    ts.tv_nsec = (ms % 1000L) * 1000000L;
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
}

int main(int argc, char **argv) {
    bool dump = false;
    bool headless = false;
    long hold_ms = 0;
    const char *target = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--dump") == 0) dump = true;
        else if (strcmp(argv[i], "--headless") == 0) headless = true;
        else if (strcmp(argv[i], "--tui") == 0) headless = false;
        else if (strcmp(argv[i], "--bench-hold-ms") == 0 && i + 1 < argc) {
            hold_ms = strtol(argv[++i], NULL, 10);
            if (hold_ms < 0) hold_ms = 0;
        } else if (argv[i][0] != '-') {
            target = argv[i];
        } else {
            fprintf(stderr, "Kullanim: %s [--dump|--headless|--tui] [--bench-hold-ms MS] <url|dosya>\n", argv[0]);
            return 1;
        }
    }
    if (!target) {
        fprintf(stderr, "Kullanim: %s [--dump|--headless|--tui] [--bench-hold-ms MS] <url|dosya>\n", argv[0]);
        return 1;
    }

    setlocale(LC_ALL, "");

    SoupSession *session = NULL;
    GBytes *body = NULL;
    gchar *local_buf = NULL;
    const char *html_ptr = NULL;
    size_t html_len = 0;
    char *charset = NULL;
    int rc = 0;

    if (strncmp(target, "http://", 7) == 0 || strncmp(target, "https://", 8) == 0) {
        session = soup_session_new();
        soup_session_set_user_agent(session, "KirlangicBaselineSoup/0.2 (+https://github.com/fktybg/Kirlangic)");
        SoupMessage *msg = soup_message_new("GET", target);
        if (!msg) {
            fprintf(stderr, "Gecersiz URL: %s\n", target);
            g_object_unref(session);
            return 1;
        }
        GError *err = NULL;
        body = soup_session_send_and_read(session, msg, NULL, &err);
        if (!body) {
            fprintf(stderr, "HTTP hatasi: %s\n", err ? err->message : "bilinmeyen");
            if (err) g_error_free(err);
            g_object_unref(msg);
            g_object_unref(session);
            return 1;
        }
        SoupStatus st = soup_message_get_status(msg);
        if (st < 200 || st >= 400) {
            fprintf(stderr, "HTTP durum kodu: %u\n", (unsigned)st);
            g_bytes_unref(body);
            g_object_unref(msg);
            g_object_unref(session);
            return 1;
        }
        SoupMessageHeaders *rh = soup_message_get_response_headers(msg);
        if (rh) {
            GHashTable *params = NULL;
            (void)soup_message_headers_get_content_type(rh, &params);
            if (params) {
                const char *cs = g_hash_table_lookup(params, "charset");
                if (cs && cs[0] != '\0') charset = g_strdup(cs);
                g_hash_table_unref(params);
            }
        }
        gsize blen = 0;
        html_ptr = (const char *)g_bytes_get_data(body, &blen);
        html_len = (size_t)blen;
        g_object_unref(msg);
    } else {
        const char *path = (strncmp(target, "file://", 7) == 0) ? target + 7 : target;
        gsize flen = 0;
        GError *err = NULL;
        if (!g_file_get_contents(path, &local_buf, &flen, &err)) {
            fprintf(stderr, "Dosya okunamadi: %s\n", err ? err->message : path);
            if (err) g_error_free(err);
            return 1;
        }
        html_ptr = local_buf;
        html_len = (size_t)flen;
    }

    if (html_len > (size_t)INT_MAX) {
        fprintf(stderr, "HTML cok buyuk\n");
        rc = 1;
        goto cleanup;
    }

    xmlDocPtr doc = htmlReadMemory(
        html_ptr, (int)html_len, target, charset,
        HTML_PARSE_RECOVER | HTML_PARSE_NOERROR | HTML_PARSE_NOWARNING | HTML_PARSE_NONET
    );
    if (!doc) {
        fprintf(stderr, "libxml2 ayrirma hatasi\n");
        rc = 1;
        goto cleanup;
    }

    TextBuf tb = {0};
    extract_node(xmlDocGetRootElement(doc), &tb, 0);

    if (dump) {
        if (tb.data && tb.len > 0) fwrite(tb.data, 1, tb.len, stdout);
        if (tb.len == 0 || tb.data[tb.len - 1] != '\n') fputc('\n', stdout);
    } else if (headless) {
        if (hold_ms > 0) sleep_ms(hold_ms);
    } else {
        size_t *offs = NULL, *lens = NULL;
        size_t nlines = split_lines(&tb, &offs, &lens);
        size_t scroll_y = 0;

        initscr();
        scrollok(stdscr, FALSE);
        cbreak();
        noecho();
        keypad(stdscr, TRUE);
        timeout(100);

        draw_screen(&tb, offs, lens, nlines, scroll_y);
        uint64_t t0 = now_ms();
        for (;;) {
            if (hold_ms > 0 && (now_ms() - t0) >= (uint64_t)hold_ms) break;
            int ch = getch();
            if (ch == 'q' || ch == 'Q') break;
            if ((ch == 'j' || ch == KEY_DOWN) && scroll_y + 1 < nlines) {
                scroll_y++;
                draw_screen(&tb, offs, lens, nlines, scroll_y);
            } else if ((ch == 'k' || ch == KEY_UP) && scroll_y > 0) {
                scroll_y--;
                draw_screen(&tb, offs, lens, nlines, scroll_y);
            }
        }
        endwin();
        free(offs);
        free(lens);
    }

    free(tb.data);
    xmlFreeDoc(doc);
    xmlCleanupParser();

cleanup:
    g_free(charset);
    g_free(local_buf);
    if (body) g_bytes_unref(body);
    if (session) g_object_unref(session);
    return rc;
}
