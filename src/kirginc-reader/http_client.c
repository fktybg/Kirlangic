#include "http_client.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#ifdef KR_WITH_BEARSSL
#include <bearssl.h>
/* Derleme sırasında sistem CA paketinden üretilen .rodata trust anchor başlığı: */
#include "ca_anchors.h"
#endif

#define KR_MAX_REDIRECTS   5
#define KR_CONNECT_TO_MS   10000
#define KR_READ_TO_MS      15000

static int has_ctl(const char *s) {
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x20u || c == 0x7Fu) return 1;
    }
    return 0;
}

static void set_err(char *buf, size_t cap, const char *msg) {
    if (buf && cap > 0) {
        snprintf(buf, cap, "%s", msg);
    }
}

int kr_url_parse(const char *raw, kr_url *out) {
    if (!raw || !out || has_ctl(raw)) return -1;
    memset(out, 0, sizeof(*out));

    const char *p = strstr(raw, "://");
    if (!p) return -1;

    size_t slen = (size_t)(p - raw);
    if (slen == 0 || slen >= sizeof(out->scheme)) return -1;
    for (size_t i = 0; i < slen; i++) {
        out->scheme[i] = (char)kr_ascii_tolower((unsigned char)raw[i]);
    }
    out->scheme[slen] = '\0';

    if (strcmp(out->scheme, "http") == 0)       out->port = 80;
    else if (strcmp(out->scheme, "https") == 0) out->port = 443;
    else return -1;

    p += 3;
    const char *host_start = p;
    const char *host_end = p;

    if (*p == '[') {
        host_start = p + 1;
        host_end = strchr(host_start, ']');
        if (!host_end) return -1;
        p = host_end + 1;
    } else {
        while (*p && *p != ':' && *p != '/' && *p != '?' && *p != '#') p++;
        host_end = p;
    }

    size_t hlen = (size_t)(host_end - host_start);
    if (hlen == 0 || hlen >= sizeof(out->host)) return -1;
    memcpy(out->host, host_start, hlen);
    out->host[hlen] = '\0';

    if (*p == ':') {
        p++;
        unsigned long port = 0;
        if (*p < '0' || *p > '9') return -1;
        while (*p >= '0' && *p <= '9') {
            port = port * 10u + (unsigned long)(*p - '0');
            if (port > 65535u) return -1;
            p++;
        }
        if (port == 0) return -1;
        out->port = (uint16_t)port;
    }

    /* Fragment (#...) HTTP isteğinden çıkarılır */
    const char *hash = strchr(p, '#');
    size_t plen = hash ? (size_t)(hash - p) : strlen(p);
    if (plen == 0) {
        strcpy(out->path, "/");
    } else if (*p == '?') {
        if (plen + 1 >= sizeof(out->path)) return -1;
        out->path[0] = '/';
        memcpy(out->path + 1, p, plen);
        out->path[plen + 1] = '\0';
    } else {
        if (plen >= sizeof(out->path)) return -1;
        memcpy(out->path, p, plen);
        out->path[plen] = '\0';
    }
    return 0;
}

int kr_url_resolve(const kr_url *base, const char *rel, char *out, size_t out_cap) {
    if (!rel || !out || out_cap == 0) return -1;
    if (strstr(rel, "://")) {
        int n = snprintf(out, out_cap, "%s", rel);
        return (n > 0 && (size_t)n < out_cap) ? 0 : -1;
    }
    if (!base || base->host[0] == '\0') return -1;

    int default_port = (strcmp(base->scheme, "https") == 0) ? 443 : 80;
    char origin[320];
    if (base->port == default_port) {
        snprintf(origin, sizeof(origin), "%s://%s", base->scheme, base->host);
    } else {
        snprintf(origin, sizeof(origin), "%s://%s:%u", base->scheme, base->host, base->port);
    }

    if (strncmp(rel, "//", 2) == 0) {
        int n = snprintf(out, out_cap, "%s:%s", base->scheme, rel);
        return (n > 0 && (size_t)n < out_cap) ? 0 : -1;
    }
    if (rel[0] == '/') {
        int n = snprintf(out, out_cap, "%s%s", origin, rel);
        return (n > 0 && (size_t)n < out_cap) ? 0 : -1;
    }
    if (rel[0] == '#') {
        int n = snprintf(out, out_cap, "%s%s", origin, base->path);
        return (n > 0 && (size_t)n < out_cap) ? 0 : -1;
    }

    const char *q = strchr(base->path, '?');
    size_t plen = q ? (size_t)(q - base->path) : strlen(base->path);
    if (rel[0] == '?') {
        int n = snprintf(out, out_cap, "%s%.*s%s", origin, (int)plen, base->path, rel);
        return (n > 0 && (size_t)n < out_cap) ? 0 : -1;
    }

    /* Göreli dizin birleştirme */
    size_t dir_len = plen;
    while (dir_len > 0 && base->path[dir_len - 1] != '/') dir_len--;
    if (dir_len == 0) {
        int n = snprintf(out, out_cap, "%s/%s", origin, rel);
        return (n > 0 && (size_t)n < out_cap) ? 0 : -1;
    }
    int n = snprintf(out, out_cap, "%s%.*s%s", origin, (int)dir_len, base->path, rel);
    return (n > 0 && (size_t)n < out_cap) ? 0 : -1;
}

static int connect_tcp(const char *host, uint16_t port) {
    char pstr[16];
    snprintf(pstr, sizeof(pstr), "%u", (unsigned)port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    if (getaddrinfo(host, pstr, &hints, &res) != 0) {
        return -1;
    }

    int fd = -1;
    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;

        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);

        int rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc == 0) {
            break;
        }
        if (errno == EINPROGRESS) {
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            int pr = poll(&pfd, 1, KR_CONNECT_TO_MS);
            if (pr > 0) {
                int so_err = 0;
                socklen_t sl = sizeof(so_err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &sl) == 0 && so_err == 0) {
                    break;
                }
            }
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

static ssize_t sock_poll_read(int fd, uint8_t *buf, size_t len) {
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    int pr = poll(&pfd, 1, KR_READ_TO_MS);
    if (pr <= 0) return -1;
    for (;;) {
        ssize_t n = read(fd, buf, len);
        if (n < 0 && errno == EINTR) continue;
        return n;
    }
}

static int sock_poll_write_all(int fd, const uint8_t *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLOUT;
        int pr = poll(&pfd, 1, KR_CONNECT_TO_MS);
        if (pr <= 0) return -1;
        ssize_t n = write(fd, buf + sent, len - sent);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

#ifdef KR_WITH_BEARSSL
static int br_sock_read(void *ctx, unsigned char *buf, size_t len) {
    int fd = *(int *)ctx;
    ssize_t n = sock_poll_read(fd, buf, len);
    return (n <= 0) ? -1 : (int)n;
}

static int br_sock_write(void *ctx, const unsigned char *buf, size_t len) {
    int fd = *(int *)ctx;
    struct pollfd pfd = { .fd = fd, .events = POLLOUT };
    if (poll(&pfd, 1, KR_CONNECT_TO_MS) <= 0) return -1;
    for (;;) {
        ssize_t n = write(fd, buf, len);
        if (n < 0 && errno == EINTR) continue;
        return (n <= 0) ? -1 : (int)n;
    }
}

static void kr_ssl_client_init_minimal(
    br_ssl_client_context *cc,
    br_x509_minimal_context *xc,
    const br_x509_trust_anchor *trust_anchors,
    size_t trust_anchors_num
) {
    static const uint16_t suites[] = {
        BR_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
        BR_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
        BR_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
        BR_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
        BR_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
        BR_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384
    };

    br_ssl_client_zero(cc);
    br_ssl_engine_set_versions(&cc->eng, BR_TLS12, BR_TLS12);
    br_ssl_engine_set_suites(&cc->eng, suites, sizeof(suites) / sizeof(suites[0]));
    br_ssl_engine_set_default_aes_gcm(&cc->eng);
    br_ssl_engine_set_default_chapol(&cc->eng);
    br_ssl_engine_set_default_ec(&cc->eng);
    br_ssl_engine_set_default_ecdsa(&cc->eng);
    br_ssl_engine_set_default_rsavrfy(&cc->eng);
    br_ssl_engine_set_prf_sha256(&cc->eng, &br_tls12_sha256_prf);
    br_ssl_engine_set_prf_sha384(&cc->eng, &br_tls12_sha384_prf);
    br_ssl_engine_set_hash(&cc->eng, br_sha256_ID, &br_sha256_vtable);
    br_ssl_engine_set_hash(&cc->eng, br_sha384_ID, &br_sha384_vtable);
    br_ssl_engine_set_hash(&cc->eng, br_sha512_ID, &br_sha512_vtable);

    br_x509_minimal_init(xc, &br_sha256_vtable, trust_anchors, trust_anchors_num);
    br_x509_minimal_set_rsa(xc, br_ssl_engine_get_rsavrfy(&cc->eng));
    br_x509_minimal_set_ecdsa(xc, br_ssl_engine_get_ec(&cc->eng), br_ssl_engine_get_ecdsa(&cc->eng));
    br_x509_minimal_set_hash(xc, br_sha256_ID, &br_sha256_vtable);
    br_x509_minimal_set_hash(xc, br_sha384_ID, &br_sha384_vtable);
    br_x509_minimal_set_hash(xc, br_sha512_ID, &br_sha512_vtable);
    br_ssl_engine_set_x509(&cc->eng, &xc->vtable);
}
#endif

/* Akışkan HTTP/1.1 chunked kod çözücüsü */
typedef struct {
    int    state; /* 0=hex, 1=lf, 2=data, 3=cr, 4=end_lf, 5=done */
    size_t remain;
} kr_chunk_dec;

static void feed_chunked(kr_chunk_dec *c, kr_parser *p, const uint8_t *buf, size_t len) {
    size_t i = 0;
    while (i < len && c->state != 5) {
        uint8_t b = buf[i];
        switch (c->state) {
            case 0:
                if (b >= '0' && b <= '9') c->remain = c->remain * 16u + (size_t)(b - '0');
                else if (b >= 'a' && b <= 'f') c->remain = c->remain * 16u + (size_t)(b - 'a' + 10);
                else if (b >= 'A' && b <= 'F') c->remain = c->remain * 16u + (size_t)(b - 'A' + 10);
                else if (b == ';') c->state = 1;
                else if (b == '\r') c->state = 1;
                else if (b == '\n') c->state = (c->remain == 0) ? 5 : 2;
                i++;
            break;
            case 1:
                if (b == '\n') c->state = (c->remain == 0) ? 5 : 2;
                i++;
            break;
            case 2: {
                size_t avail = len - i;
                size_t take = (avail < c->remain) ? avail : c->remain;
                kr_parser_feed(p, buf + i, take);
                i += take;
                c->remain -= take;
                if (c->remain == 0) c->state = 3;
                break;
            }
            case 3:
                if (b == '\r') c->state = 4;
                else if (b == '\n') { c->state = 0; c->remain = 0; }
                i++;
                break;
            case 4:
                if (b == '\n') { c->state = 0; c->remain = 0; }
                i++;
                break;
        }
    }
}

static void store_set_cookie(kr_cookie_jar *jar, const char *val, const char *host) {
    if (!jar || jar->count >= KR_MAX_COOKIES) return;
    const char *eq = strchr(val, '=');
    if (!eq) return;
    const char *semi = strchr(eq + 1, ';');
    size_t nlen = (size_t)(eq - val);
    size_t vlen = semi ? (size_t)(semi - (eq + 1)) : strlen(eq + 1);
    while (vlen > 0 && (eq[1 + vlen - 1] == '\r' || eq[1 + vlen - 1] == ' ')) vlen--;
    if (nlen == 0 || nlen >= 64 || vlen >= 192) return;

    kr_cookie *ck = &jar->items[jar->count++];
    memcpy(ck->name, val, nlen);
    ck->name[nlen] = '\0';
    memcpy(ck->value, eq + 1, vlen);
    ck->value[vlen] = '\0';
    snprintf(ck->domain, sizeof(ck->domain), "%s", host);
}

static int parse_http_headers(
    const char *hdr, size_t len, const char *host,
    kr_cookie_jar *jar, int *status_out, int *chunked_out,
    int64_t *clen_out, kr_charset *cs_out, char *loc_out, size_t loc_cap
) {
    *status_out = 0;
    *chunked_out = 0;
    *clen_out = -1;
    *cs_out = KR_CS_AUTO;
    if (loc_out && loc_cap > 0) loc_out[0] = '\0';

    const char *p = hdr;
    const char *end = hdr + len;
    const char *nl = memchr(p, '\n', (size_t)(end - p));
    if (!nl) return -1;

    /* HTTP/1.x NNN ... */
    const char *sp = memchr(p, ' ', (size_t)(nl - p));
    if (!sp) return -1;
    *status_out = atoi(sp + 1);

    p = nl + 1;
    while (p < end) {
        nl = memchr(p, '\n', (size_t)(end - p));
        size_t llen = nl ? (size_t)(nl - p) : (size_t)(end - p);
        while (llen > 0 && p[llen - 1] == '\r') llen--;
        if (llen == 0) break;

        const char *colon = memchr(p, ':', llen);
        if (colon) {
            size_t klen = (size_t)(colon - p);
            const char *v = colon + 1;
            size_t vlen = llen - klen - 1;
            while (vlen > 0 && (*v == ' ' || *v == '\t')) { v++; vlen--; }

            if (kr_ascii_ieq(p, klen, "transfer-encoding") && vlen >= 7) {
                for (size_t i = 0; i + 7 <= vlen; i++) {
                    if (kr_ascii_ieq(v + i, 7, "chunked")) { *chunked_out = 1; break; }
                }
            } else if (kr_ascii_ieq(p, klen, "content-length")) {
                char num[32];
                size_t c = vlen < 31 ? vlen : 31;
                memcpy(num, v, c);
                num[c] = '\0';
                *clen_out = strtoll(num, NULL, 10);
            } else if (kr_ascii_ieq(p, klen, "location") && loc_out && loc_cap > 0) {
                size_t c = vlen < loc_cap - 1 ? vlen : loc_cap - 1;
                memcpy(loc_out, v, c);
                loc_out[c] = '\0';
            } else if (kr_ascii_ieq(p, klen, "content-type")) {
                for (size_t i = 0; i + 8 <= vlen; i++) {
                    if (kr_ascii_ieq(v + i, 8, "charset=")) {
                        const char *cs = v + i + 8;
                        size_t cl = 0;
                        while (i + 8 + cl < vlen && cs[cl] != ';' && cs[cl] != ' ') cl++;
                        *cs_out = kr_parse_charset_name(cs, cl);
                        break;
                    }
                }
            } else if (kr_ascii_ieq(p, klen, "set-cookie")) {
                char cbuf[320];
                size_t c = vlen < sizeof(cbuf) - 1 ? vlen : sizeof(cbuf) - 1;
                memcpy(cbuf, v, c);
                cbuf[c] = '\0';
                store_set_cookie(jar, cbuf, host);
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    return 0;
}

static kr_fetch_status fetch_local_file(
    const char *path, kr_doc *doc, int reader_mode, char *err_buf, size_t err_cap
) {
    if (strncmp(path, "file://", 7) == 0) path += 7;
        int fd = open(path, O_RDONLY);
    if (fd < 0) {
        set_err(err_buf, err_cap, "Yerel dosya acilamadi");
        return KR_FETCH_ERR_IO;
    }
    kr_doc_reset(doc);
    kr_parser parser;
    kr_parser_init(&parser, doc, reader_mode, KR_CS_AUTO);

    uint8_t buf[4096];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            set_err(err_buf, err_cap, "Dosya okuma hatasi");
            return KR_FETCH_ERR_IO;
        }
        if (n == 0) break;
        kr_parser_feed(&parser, buf, (size_t)n);
    }
    close(fd);
    kr_parser_finish(&parser);
    return KR_FETCH_OK;
}

kr_fetch_status kr_fetch_to_doc(
    const char    *url_or_path,
    kr_doc        *doc,
    kr_cookie_jar *jar,
    int            reader_mode,
    char          *final_url,
    size_t         final_url_cap,
    char          *err_buf,
    size_t         err_cap
) {
    if (!strstr(url_or_path, "://") || strncmp(url_or_path, "file://", 7) == 0) {
        if (final_url && final_url_cap > 0) {
            snprintf(final_url, final_url_cap, "%s", url_or_path);
        }
        return fetch_local_file(url_or_path, doc, reader_mode, err_buf, err_cap);
    }

    char cur_url[KR_MAX_URL_LEN];
    snprintf(cur_url, sizeof(cur_url), "%s", url_or_path);

    for (int redir = 0; redir <= KR_MAX_REDIRECTS; redir++) {
        kr_url u;
        if (kr_url_parse(cur_url, &u) != 0) {
            set_err(err_buf, err_cap, "Gecersiz URL");
            return KR_FETCH_ERR_URL;
        }
        int use_tls = (strcmp(u.scheme, "https") == 0);
        #ifndef KR_WITH_BEARSSL
        if (use_tls) {
            set_err(err_buf, err_cap, "HTTPS icin WITH_BEARSSL=1 ile derleyin");
            return KR_FETCH_ERR_TLS_DISABLED;
        }
        #endif
        int fd = connect_tcp(u.host, u.port);
        if (fd < 0) {
            set_err(err_buf, err_cap, "TCP baglantisi kurulamadi");
            return KR_FETCH_ERR_IO;
        }

        char req[2048];
        int rlen = snprintf(
            req, sizeof(req),
                            "GET %s HTTP/1.1\r\n"
                            "Host: %s\r\n"
                            "User-Agent: KirlangicReader/0.2 (+https://github.com/fktybg/Kirlangic)\r\n"
                            "Accept: text/html,text/plain;q=0.9,*/*;q=0.1\r\n"
                            "Accept-Encoding: identity\r\n"
                            "Connection: close\r\n",
                            u.path, u.host
        );
        if (jar && jar->count > 0 && rlen > 0 && (size_t)rlen < sizeof(req)) {
            int added = 0;
            for (int i = 0; i < jar->count; i++) {
                if (strcmp(jar->items[i].domain, u.host) == 0) {
                    if (!added) {
                        rlen += snprintf(req + rlen, sizeof(req) - (size_t)rlen, "Cookie: ");
                        added = 1;
                    } else {
                        rlen += snprintf(req + rlen, sizeof(req) - (size_t)rlen, "; ");
                    }
                    rlen += snprintf(req + rlen, sizeof(req) - (size_t)rlen, "%s=%s",
                                     jar->items[i].name, jar->items[i].value);
                }
            }
            if (added && (size_t)rlen + 2 < sizeof(req)) {
                req[rlen++] = '\r';
                req[rlen++] = '\n';
            }
        }
        if (rlen <= 0 || (size_t)rlen + 2 >= sizeof(req)) {
            close(fd);
            set_err(err_buf, err_cap, "Istek cok uzun");
            return KR_FETCH_ERR_URL;
        }
        req[rlen++] = '\r';
        req[rlen++] = '\n';

        #ifdef KR_WITH_BEARSSL
        br_ssl_client_context sc;
        br_x509_minimal_context xc;
        unsigned char iobuf[BR_SSL_BUFSIZE_MONO];
        br_sslio_context ioc;

        if (use_tls) {
            kr_ssl_client_init_minimal(&sc, &xc, TAs, TAs_NUM);
            /* bidi=0 -> BR_SSL_BUFSIZE_MONO (~16,7 KiB, yari-dupleks) */
            br_ssl_engine_set_buffer(&sc.eng, iobuf, sizeof(iobuf), 0);
            br_ssl_client_reset(&sc, u.host, 0);
            br_sslio_init(&ioc, &sc.eng, br_sock_read, &fd, br_sock_write, &fd);
            if (br_sslio_write_all(&ioc, req, (size_t)rlen) != 0 ||
                br_sslio_flush(&ioc) != 0) {
                close(fd);
            if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "TLS el sikisma / yazma hatasi (kod %d)", br_ssl_engine_last_error(&sc.eng));
            return KR_FETCH_ERR_TLS_FAIL;
                }
        } else
            #endif
        {
            if (sock_poll_write_all(fd, (const uint8_t *)req, (size_t)rlen) != 0) {
                close(fd);
                set_err(err_buf, err_cap, "HTTP istek gonderilemedi");
                return KR_FETCH_ERR_IO;
            }
        }

        uint8_t hbuf[16384];
        size_t hused = 0;
        size_t hdr_end = 0;
        uint8_t rbuf[4096];

        while (hdr_end == 0) {
            ssize_t n;
            #ifdef KR_WITH_BEARSSL
            n = use_tls ? br_sslio_read(&ioc, rbuf, sizeof(rbuf))
            : sock_poll_read(fd, rbuf, sizeof(rbuf));
            #else
            n = sock_poll_read(fd, rbuf, sizeof(rbuf));
            #endif
            if (n <= 0) {
                close(fd);
                #ifdef KR_WITH_BEARSSL
                if (use_tls && err_buf && err_cap > 0) {
                    snprintf(err_buf, err_cap, "Yanit basligi okunamadi (TLS kod %d)",
                             br_ssl_engine_last_error(&sc.eng));
                } else
#endif
                set_err(err_buf, err_cap, "Yanit basligi okunamadi");
                return KR_FETCH_ERR_IO;
            }
            if (hused + (size_t)n > sizeof(hbuf)) {
                close(fd);
                set_err(err_buf, err_cap, "HTTP basligi 16 KiB sinirini asti");
                return KR_FETCH_ERR_HTTP;
            }
            memcpy(hbuf + hused, rbuf, (size_t)n);
            hused += (size_t)n;

            for (size_t i = 0; i + 3 < hused; i++) {
                if (hbuf[i] == '\r' && hbuf[i + 1] == '\n' &&
                    hbuf[i + 2] == '\r' && hbuf[i + 3] == '\n') {
                    hdr_end = i + 4;
                break;
                    }
            }
        }

        int status = 0, chunked = 0;
        int64_t clen = -1;
        kr_charset cs = KR_CS_AUTO;
        char loc[KR_MAX_URL_LEN];
        if (parse_http_headers((const char *)hbuf, hdr_end, u.host, jar,
            &status, &chunked, &clen, &cs, loc, sizeof(loc)) != 0) {
            close(fd);
        set_err(err_buf, err_cap, "HTTP basligi cozumlenemedi");
        return KR_FETCH_ERR_HTTP;
            }

            if ((status == 301 || status == 302 || status == 303 ||
                status == 307 || status == 308) && loc[0] != '\0') {
                #ifdef KR_WITH_BEARSSL
                if (use_tls) br_sslio_close(&ioc);
                #endif
                close(fd);
                char next_url[KR_MAX_URL_LEN];
            if (kr_url_resolve(&u, loc, next_url, sizeof(next_url)) != 0) {
                set_err(err_buf, err_cap, "Gecersiz yonlendirme URL");
                return KR_FETCH_ERR_HTTP;
            }
            snprintf(cur_url, sizeof(cur_url), "%s", next_url);
            continue;
                }

                if (final_url && final_url_cap > 0) {
                    snprintf(final_url, final_url_cap, "%s", cur_url);
                }

                kr_doc_reset(doc);
                kr_parser parser;
                kr_parser_init(&parser, doc, reader_mode, cs);
                kr_chunk_dec cdec;
                memset(&cdec, 0, sizeof(cdec));

                size_t body_tail = hused - hdr_end;
                int64_t got = 0;
                if (body_tail > 0) {
                    if (chunked) feed_chunked(&cdec, &parser, hbuf + hdr_end, body_tail);
                    else         kr_parser_feed(&parser, hbuf + hdr_end, body_tail);
                    got += (int64_t)body_tail;
                }

                while (!(chunked && cdec.state == 5) && (clen < 0 || got < clen)) {
                    ssize_t n;
                    #ifdef KR_WITH_BEARSSL
                    n = use_tls ? br_sslio_read(&ioc, rbuf, sizeof(rbuf))
                    : sock_poll_read(fd, rbuf, sizeof(rbuf));
                    #else
                    n = sock_poll_read(fd, rbuf, sizeof(rbuf));
                    #endif
                    if (n <= 0) break;
                    if (chunked) feed_chunked(&cdec, &parser, rbuf, (size_t)n);
                    else         kr_parser_feed(&parser, rbuf, (size_t)n);
                    got += n;
                }

                #ifdef KR_WITH_BEARSSL
                if (use_tls) br_sslio_close(&ioc);
                #endif
                close(fd);
        kr_parser_finish(&parser);

        if (status >= 400) {
            if (err_buf && err_cap > 0) {
                snprintf(err_buf, err_cap, "HTTP %d", status);
            }
            return KR_FETCH_ERR_HTTP;
        }
        return KR_FETCH_OK;
    }

    set_err(err_buf, err_cap, "Yonlendirme siniri asildi");
    return KR_FETCH_ERR_REDIRECT_LIMIT;
}
