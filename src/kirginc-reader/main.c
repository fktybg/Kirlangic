#include "html_parser.h"
#include "http_client.h"
#include "tui.h"
#include "../../include/kirginc_ipc_v1.h"

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Kullanim: %s [--tui | --dump | --headless] [--no-reader] "
            "[--cols N] [--bench-hold-ms MS] <url-veya-dosya>\n",
            prog);
}

int main(int argc, char **argv) {
    int mode_dump = 0;
    int mode_headless = 0;
    int reader_mode = 1;
    int cols = 80;
    int hold_ms = 0;
    const char *target = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--tui") == 0) {
            mode_dump = 0;
            mode_headless = 0;
        } else if (strcmp(argv[i], "--dump") == 0) {
            mode_dump = 1;
        } else if (strcmp(argv[i], "--headless") == 0) {
            mode_headless = 1;
        } else if (strcmp(argv[i], "--no-reader") == 0) {
            reader_mode = 0;
        } else if (strcmp(argv[i], "--cols") == 0 && i + 1 < argc) {
            cols = atoi(argv[++i]);
            if (cols < 20) cols = 20;
        } else if (strcmp(argv[i], "--bench-hold-ms") == 0 && i + 1 < argc) {
            hold_ms = atoi(argv[++i]);
            if (hold_ms < 0) hold_ms = 0;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "Bilinmeyen secenek: %s\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        } else {
            target = argv[i];
        }
    }

    if (!target) {
        print_usage(argv[0]);
        return 2;
    }

    if (mode_headless || mode_dump || hold_ms > 0) {
        kr_doc doc;
        if (kr_doc_init(&doc) != 0) return 1;
        kr_cookie_jar jar;
        memset(&jar, 0, sizeof(jar));
        char final_url[KR_MAX_URL_LEN];
        char err[256] = "";
        kr_fetch_status st = kr_fetch_to_doc(
            target, &doc, &jar, reader_mode, final_url, sizeof(final_url), err, sizeof(err)
        );
        if (st != KR_FETCH_OK) {
            fprintf(stderr, "kirginc-reader: %s\n", err[0] ? err : "yukleme hatasi");
            kr_doc_destroy(&doc);
            return 1;
        }
        if (mode_dump) {
            kr_doc_dump_stdout(&doc, cols);
        } else if (mode_headless) {
            /* Faz 2 kirginc IPC bağlantısı gelene kadar temel özet çıktısı */
            printf("{\"proto_major\":%u,\"proto_minor\":%u,\"blocks\":%u,\"links\":%u,"
            "\"doc_bytes\":%zu,\"charset\":\"%s\"}\n",
            IPC_V1_PROTO_MAJOR, IPC_V1_PROTO_MINOR,
            doc.block_count, doc.link_count, kr_doc_used_bytes(&doc),
                   kr_charset_label(doc.charset));
            fflush(stdout);
        }
        if (hold_ms > 0) {
            /* kirginc-bench N=1/10/30 bellek örneklemesi için yerleşik bekleme */
            poll(NULL, 0, hold_ms);
        }
        kr_doc_destroy(&doc);
        return 0;
    }

    return kr_tui_run(target, reader_mode);
}
