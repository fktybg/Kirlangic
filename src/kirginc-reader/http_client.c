#include "http_client.h"
#include "kr_inflate.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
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

typedef int (*kr_sink_fn)(void *ctx, const uint8_t *buf, size_t len);

typedef struct {
    int    fd;
    size_t written;
    size_t max_bytes;
} kr_fd_sink_t;

static int parser_sink(void *ctx, const uint8_t *buf, size_t len) {
    kr_parser_feed((kr_parser *)ctx, buf, len);
    return 0;
}

static int write_all_fd(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static int fd_sink(void *ctx, const uint8_t *buf, size_t len) {
    kr_fd_sink_t *s = (kr_fd_sink_t *)ctx;
    if (len > s->max_bytes || s->written > s->max_bytes - len) {
        return -1;
    }
    if (len > 0 && write_all_fd(s->fd, buf, len) != 0) {
        return -1;
    }
    s->written += len;
    return 0;
}

static int feed_chunked(kr_chunk_dec *c, kr_sink_fn sink, void *sink_ctx,
                        const uint8_t *buf, size_t len) {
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
                if (sink(sink_ctx, buf + i, take) != 0) return -1;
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
    return 0;
}

static void store_set_cookie(kr_cookie_jar *jar, const char *val, const char *host) {
    if (!jar || !host || jar->count >= KR_MAX_COOKIES) return;
    const char *eq = strchr(val, '=');
    if (!eq) return;
    const char *semi = strchr(eq + 1, ';');
    size_t nlen = (size_t)(eq - val);
    size_t vlen = semi ? (size_t)(semi - (eq + 1)) : strlen(eq + 1);
    while (vlen > 0 && (eq[1 + vlen - 1] == '\r' || eq[1 + vlen - 1] == ' ')) vlen--;
    if (nlen == 0 || nlen >= 64 || vlen >= 192) return;
    size_t hlen = strlen(host);
    if (hlen == 0 || hlen >= sizeof(jar->items[0].domain)) return;

    kr_cookie *ck = &jar->items[jar->count++];
    memcpy(ck->name, val, nlen);
    ck->name[nlen] = '\0';
    memcpy(ck->value, eq + 1, vlen);
    ck->value[vlen] = '\0';
    memcpy(ck->domain, host, hlen + 1);
}

#define KR_CACHE_MAX_BODY   (2u * 1024u * 1024u)
#define KR_DOC_INF_MAX      (8u * 1024u * 1024u)
#define KR_CACHE_MAX_FILES  64
#define KR_MAX_HSTS_ENTRIES 128

static void kr_copy_str(char *dst, size_t cap, const char *src);

typedef struct {
    int            status;
    int            chunked;
    int64_t        clen;
    kr_charset     cs;
    kr_content_enc enc;
    int            cc_no_store;
    int            cc_no_cache;
    int            cc_has_max_age;
    uint32_t       cc_max_age;
    int            has_set_cookie;
    char           loc[KR_MAX_URL_LEN];
    char           etag[128];
    char           last_mod[128];
    char           sts[160];
    char           csp_img[2][256];
    uint8_t        csp_count;
} kr_http_meta;

static int is_ip_literal(const char *host) {
    if (!host || !host[0]) return 1;
    if (strchr(host, ':')) return 1;
    int all_num_dot = 1;
    for (const char *p = host; *p; p++) {
        if (!((*p >= '0' && *p <= '9') || *p == '.')) {
            all_num_dot = 0;
            break;
        }
    }
    return all_num_dot;
}

static int ci_eq_n(const char *a, size_t al, const char *b) {
    return kr_ascii_ieq(a, al, b);
}

static int ci_host_eq(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    return la == lb && kr_ascii_ieq(a, la, b);
}

static void format_origin(const kr_url *u, char *out, size_t cap) {
    if (!cap) return;
    int def_port = (strcmp(u->scheme, "https") == 0 && u->port == 443) ||
                   (strcmp(u->scheme, "http") == 0 && u->port == 80);
    int n = def_port
        ? snprintf(out, cap, "%s://%s", u->scheme, u->host)
        : snprintf(out, cap, "%s://%s:%u", u->scheme, u->host, (unsigned)u->port);
    if (n < 0 || (size_t)n >= cap) out[0] = '\0';
}

/* --- XDG cache / HSTS --- */
static int get_kr_cache_base(char *out, size_t cap, int create_dirs) {
    const char *xdg = getenv("XDG_CACHE_HOME");
    int n = 0;
    if (xdg && xdg[0] == '/') {
        n = snprintf(out, cap, "%s/kirlangic", xdg);
    } else {
        const char *home = getenv("HOME");
        if (!home || home[0] != '/') return -1;
        n = snprintf(out, cap, "%s/.cache/kirlangic", home);
    }
    if (n <= 0 || (size_t)n >= cap) return -1;
    if (create_dirs) {
        if (xdg && xdg[0] == '/') {
            (void)mkdir(xdg, 0700);
        } else {
            const char *home = getenv("HOME");
            char pbuf[512];
            int m = snprintf(pbuf, sizeof(pbuf), "%s/.cache", home);
            if (m > 0 && (size_t)m < sizeof(pbuf)) (void)mkdir(pbuf, 0700);
        }
        (void)mkdir(out, 0700);
    }
    return 0;
}

typedef struct {
    char    host[128];
    int64_t expires;
    uint8_t include_sub;
} kr_hsts_entry;

static kr_hsts_entry g_hsts[KR_MAX_HSTS_ENTRIES];
static int           g_hsts_count = 0;
static char          g_hsts_dir[384] = "";

static void hsts_load(void) {
    char base[384];
    if (get_kr_cache_base(base, sizeof(base), 0) != 0) return;
    if (strcmp(base, g_hsts_dir) == 0) return;
    kr_copy_str(g_hsts_dir, sizeof(g_hsts_dir), base);
    g_hsts_count = 0;

    char path[448];
    int n = snprintf(path, sizeof(path), "%s/hsts.txt", base);
    if (n <= 0 || (size_t)n >= sizeof(path)) return;
    FILE *fp = fopen(path, "r");
    if (!fp) return;

    int64_t now = (int64_t)time(NULL);
    char line[256];
    while (fgets(line, sizeof(line), fp) && g_hsts_count < KR_MAX_HSTS_ENTRIES) {
        char host[128];
        long long exp = 0;
        int inc = 0;
        if (sscanf(line, "%127s %lld %d", host, &exp, &inc) == 3 && exp > now) {
            kr_copy_str(g_hsts[g_hsts_count].host, sizeof(g_hsts[0].host), host);
            g_hsts[g_hsts_count].expires = (int64_t)exp;
            g_hsts[g_hsts_count].include_sub = inc ? 1u : 0u;
            g_hsts_count++;
        }
    }
    fclose(fp);
}

static void hsts_save(void) {
    char base[384];
    if (get_kr_cache_base(base, sizeof(base), 1) != 0) return;
    char tmp[480], dst[448];
    int nt = snprintf(tmp, sizeof(tmp), "%s/hsts.tmp.%ld", base, (long)getpid());
    int nd = snprintf(dst, sizeof(dst), "%s/hsts.txt", base);
    if (nt <= 0 || (size_t)nt >= sizeof(tmp) || nd <= 0 || (size_t)nd >= sizeof(dst)) return;

    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return;
    FILE *fp = fdopen(fd, "w");
    if (!fp) { close(fd); unlink(tmp); return; }

    int64_t now = (int64_t)time(NULL);
    for (int i = 0; i < g_hsts_count; i++) {
        if (g_hsts[i].expires > now) {
            fprintf(fp, "%s %lld %u\n", g_hsts[i].host,
                    (long long)g_hsts[i].expires, (unsigned)g_hsts[i].include_sub);
        }
    }
    if (fclose(fp) == 0) (void)rename(tmp, dst);
    else (void)unlink(tmp);
}

void kr_hsts_record_header(const char *host, const char *sts_val) {
    if (!host || !sts_val || !sts_val[0] || is_ip_literal(host)) return;
    size_t hlen = strlen(host);
    if (hlen == 0 || hlen >= sizeof(g_hsts[0].host)) return;

    int has_ma = 0, inc_sub = 0;
    uint64_t max_age = 0;
    const char *p = sts_val;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ';') p++;
        if (!*p) break;
        const char *seg = p;
        while (*p && *p != ';') p++;
        size_t slen = (size_t)(p - seg);
        while (slen > 0 && (seg[slen - 1] == ' ' || seg[slen - 1] == '\t')) slen--;
        if (slen >= 8 && kr_ascii_ieq(seg, 8, "max-age=")) {
            const char *v = seg + 8;
            size_t vl = slen - 8;
            if (vl >= 2 && v[0] == '"' && v[vl - 1] == '"') { v++; vl -= 2; }
            if (vl == 0) return;
            uint64_t acc = 0;
            for (size_t k = 0; k < vl; k++) {
                if (v[k] < '0' || v[k] > '9') return;
                if (acc < 315360000ULL) acc = acc * 10u + (uint64_t)(v[k] - '0');
            }
            max_age = acc;
            has_ma = 1;
        } else if (kr_ascii_ieq(seg, slen, "includesubdomains")) {
            inc_sub = 1;
        }
    }
    if (!has_ma) return;

    hsts_load();
    char hlow[128];
    for (size_t i = 0; i < hlen; i++) hlow[i] = (char)kr_ascii_tolower((unsigned char)host[i]);
    hlow[hlen] = '\0';

    int idx = -1;
    for (int i = 0; i < g_hsts_count; i++) {
        if (strcmp(g_hsts[i].host, hlow) == 0) { idx = i; break; }
    }

    if (max_age == 0) {
        if (idx >= 0) {
            g_hsts[idx] = g_hsts[--g_hsts_count];
            hsts_save();
        }
        return;
    }

    int64_t exp = (int64_t)time(NULL) + (int64_t)max_age;
    if (idx < 0) {
        if (g_hsts_count >= KR_MAX_HSTS_ENTRIES) {
            int oldest = 0;
            for (int i = 1; i < g_hsts_count; i++) {
                if (g_hsts[i].expires < g_hsts[oldest].expires) oldest = i;
            }
            idx = oldest;
        } else {
            idx = g_hsts_count++;
        }
    }
    kr_copy_str(g_hsts[idx].host, sizeof(g_hsts[0].host), hlow);
    g_hsts[idx].expires = exp;
    g_hsts[idx].include_sub = inc_sub ? 1u : 0u;
    hsts_save();
}

int kr_hsts_check_upgrade(const char *url, char *out, size_t out_cap) {
    if (!url || !out || out_cap < 10) return 0;
    kr_url u;
    if (kr_url_parse(url, &u) != 0 || strcmp(u.scheme, "http") != 0) return 0;
    if (is_ip_literal(u.host)) return 0;

    hsts_load();
    int64_t now = (int64_t)time(NULL);
    size_t hlen = strlen(u.host);
    int matched = 0;
    for (int i = 0; i < g_hsts_count; i++) {
        if (g_hsts[i].expires <= now) continue;
        size_t elen = strlen(g_hsts[i].host);
        if (hlen == elen && kr_ascii_ieq(u.host, hlen, g_hsts[i].host)) {
            matched = 1;
            break;
        }
        if (g_hsts[i].include_sub && hlen > elen + 1 &&
            u.host[hlen - elen - 1] == '.' &&
            kr_ascii_ieq(u.host + (hlen - elen), elen, g_hsts[i].host)) {
            matched = 1;
            break;
        }
    }
    if (!matched) return 0;
    int n = (u.port == 80)
        ? snprintf(out, out_cap, "https://%s%s", u.host, u.path)
        : snprintf(out, out_cap, "https://%s:%u%s", u.host, (unsigned)u.port, u.path);
    return (n > 0 && (size_t)n < out_cap) ? 1 : 0;
}

/* --- CSP img-src + Mixed Content --- */
int kr_csp_extract_img_src(const char *csp_hdr, char *out, size_t out_cap) {
    if (!out || out_cap == 0) return 0;
    out[0] = '\0';
    if (!csp_hdr || !csp_hdr[0]) return 0;

    const char *img_ptr = NULL;
    size_t img_len = 0;
    const char *def_ptr = NULL;
    size_t def_len = 0;

    const char *p = csp_hdr;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ';') p++;
        if (!*p || *p == ',') break;
        const char *name = p;
        while (*p && *p != ' ' && *p != '\t' && *p != ';' && *p != ',') p++;
        size_t nlen = (size_t)(p - name);
        while (*p == ' ' || *p == '\t') p++;
        const char *val = p;
        while (*p && *p != ';' && *p != ',') p++;
        size_t vlen = (size_t)(p - val);
        while (vlen > 0 && (val[vlen - 1] == ' ' || val[vlen - 1] == '\t')) vlen--;

        if (ci_eq_n(name, nlen, "img-src") && !img_ptr) {
            img_ptr = val;
            img_len = vlen;
        } else if (ci_eq_n(name, nlen, "default-src") && !def_ptr) {
            def_ptr = val;
            def_len = vlen;
        }
        if (*p == ';') p++;
    }

    const char *use_p = img_ptr ? img_ptr : def_ptr;
    size_t use_l = img_ptr ? img_len : def_len;
    if (!use_p) return 0;
    if (use_l == 0) {
        kr_copy_str(out, out_cap, "'none'");
        return 1;
    }
    size_t c = use_l < out_cap - 1 ? use_l : out_cap - 1;
    memcpy(out, use_p, c);
    out[c] = '\0';
    return 1;
}

static int csp_tok_match(const char *tok, size_t tlen,
                         const kr_url *page, const kr_url *img) {
    if (tlen == 0) return 0;
    if (tlen == 1 && tok[0] == '*') {
        return strcmp(img->scheme, "http") == 0 || strcmp(img->scheme, "https") == 0;
    }
    if (ci_eq_n(tok, tlen, "'none'")) return 0;
    if (ci_eq_n(tok, tlen, "'self'")) {
        return strcmp(page->scheme, img->scheme) == 0 &&
               ci_host_eq(page->host, img->host) &&
               page->port == img->port;
    }
    if (tok[0] == '\'') return 0;

    if (tok[tlen - 1] == ':' && !memchr(tok, '/', tlen)) {
        return kr_ascii_ieq(img->scheme, strlen(img->scheme), tok) ? 0 :
               (tlen - 1 == strlen(img->scheme) &&
                strncasecmp(img->scheme, tok, tlen - 1) == 0);
    }

    char buf[256];
    if (tlen >= sizeof(buf)) return 0;
    memcpy(buf, tok, tlen);
    buf[tlen] = '\0';

    const char *cur = buf;
    const char *sch = strstr(cur, "://");
    char req_scheme[16] = "";
    if (sch) {
        size_t sl = (size_t)(sch - cur);
        if (sl == 0 || sl >= sizeof(req_scheme)) return 0;
        for (size_t i = 0; i < sl; i++) req_scheme[i] = (char)kr_ascii_tolower((unsigned char)cur[i]);
        req_scheme[sl] = '\0';
        if (strcmp(req_scheme, img->scheme) != 0) return 0;
        cur = sch + 3;
    } else {
        if (strcmp(page->scheme, "https") == 0) {
            if (strcmp(img->scheme, "https") != 0) return 0;
        } else if (strcmp(img->scheme, "http") != 0 && strcmp(img->scheme, "https") != 0) {
            return 0;
        }
    }

    const char *slash = strchr(cur, '/');
    const char *path_pat = slash ? slash : NULL;
    size_t auth_len = slash ? (size_t)(slash - cur) : strlen(cur);
    if (auth_len == 0) return 0;

    char auth[256];
    if (auth_len >= sizeof(auth)) return 0;
    memcpy(auth, cur, auth_len);
    auth[auth_len] = '\0';

    char *colon = strrchr(auth, ':');
    int port_any = 0;
    uint16_t req_port = 0;
    if (colon && !strchr(colon, ']')) {
        *colon++ = '\0';
        if (strcmp(colon, "*") == 0) {
            port_any = 1;
        } else {
            unsigned long pv = strtoul(colon, NULL, 10);
            if (pv == 0 || pv > 65535u) return 0;
            req_port = (uint16_t)pv;
        }
    } else {
        req_port = (strcmp(img->scheme, "https") == 0) ? 443u : 80u;
    }

    if (strcmp(auth, "*") == 0) {
        /* ok */
    } else if (strncmp(auth, "*.", 2) == 0) {
        const char *suf = auth + 1;
        size_t slen = strlen(suf), hlen = strlen(img->host);
        if (hlen <= slen || !kr_ascii_ieq(img->host + (hlen - slen), slen, suf)) return 0;
    } else {
        if (!ci_host_eq(auth, img->host)) return 0;
    }

    if (!port_any && img->port != req_port) return 0;

    if (path_pat && strcmp(path_pat, "/") != 0) {
        size_t ppl = strlen(path_pat);
        const char *q = strchr(img->path, '?');
        size_t ipl = q ? (size_t)(q - img->path) : strlen(img->path);
        if (path_pat[ppl - 1] == '/') {
            if (ipl < ppl || strncmp(img->path, path_pat, ppl) != 0) return 0;
        } else {
            if (ipl != ppl || strncmp(img->path, path_pat, ppl) != 0) return 0;
        }
    }
    return 1;
}

int kr_img_url_allowed(const kr_doc *doc, const char *img_url, char *reason, size_t reason_cap) {
    if (!img_url || !img_url[0]) {
        set_err(reason, reason_cap, "Bos gorsel URL");
        return 0;
    }
    if (!doc || !doc->page_origin[0]) return 1;

    kr_url page, img;
    if (kr_url_parse(doc->page_origin, &page) != 0) return 1;
    if (!strstr(img_url, "://")) return 1;
    if (kr_url_parse(img_url, &img) != 0) {
        set_err(reason, reason_cap, "Desteklenmeyen gorsel semasi");
        return 0;
    }

    if (strcmp(page.scheme, "https") == 0 && strcmp(img.scheme, "http") == 0) {
        set_err(reason, reason_cap, "Mixed content engellendi");
        return 0;
    }

    for (uint8_t i = 0; i < doc->csp_count && i < 2; i++) {
        const char *p = doc->csp_img_src[i];
        int ok = 0;
        while (*p) {
            while (*p == ' ' || *p == '\t') p++;
            if (!*p) break;
            const char *tok = p;
            while (*p && *p != ' ' && *p != '\t') p++;
            if (csp_tok_match(tok, (size_t)(p - tok), &page, &img)) {
                ok = 1;
                break;
            }
        }
        if (!ok) {
            set_err(reason, reason_cap, "CSP img-src engelledi");
            return 0;
        }
    }
    return 1;
}

/* --- Disk HTTP Cache --- */
typedef struct {
    int64_t    expires;
    int        has_max_age;
    int        no_cache;
    kr_charset cs;
    uint8_t    csp_count;
    char       etag[128];
    char       last_mod[128];
    char       csp_img[2][256];
    uint8_t   *body;
    size_t     body_len;
} kr_cache_entry;

static void cache_key_hex(const char *url, char out[65]) {
#ifdef KR_WITH_BEARSSL
    br_sha256_context ctx;
    unsigned char d[32];
    br_sha256_init(&ctx);
    br_sha256_update(&ctx, url, strlen(url));
    br_sha256_out(&ctx, d);
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[i * 2] = hx[d[i] >> 4];
        out[i * 2 + 1] = hx[d[i] & 0x0Fu];
    }
    out[64] = '\0';
#else
    uint64_t h1 = 14695981039346656037ULL, h2 = 5381ULL;
    for (const unsigned char *p = (const unsigned char *)url; *p; p++) {
        h1 ^= *p;
        h1 *= 1099511628211ULL;
        h2 = ((h2 << 5) + h2) ^ *p;
    }
    snprintf(out, 65, "%016llx%016llx",
             (unsigned long long)h1, (unsigned long long)h2);
#endif
}

static int cache_enabled(void) {
    const char *env = getenv("KR_NO_CACHE");
    return !(env && env[0] == '1');
}

static int cache_path_for(const char *url, char *out, size_t cap, int create_dirs) {
    char base[384];
    if (get_kr_cache_base(base, sizeof(base), create_dirs) != 0) return -1;
    char dir[416];
    int dn = snprintf(dir, sizeof(dir), "%s/http_cache", base);
    if (dn <= 0 || (size_t)dn >= sizeof(dir)) return -1;
    if (create_dirs) (void)mkdir(dir, 0700);
    char hex[65];
    cache_key_hex(url, hex);
    int pn = snprintf(out, cap, "%s/%s.krc", dir, hex);
    return (pn > 0 && (size_t)pn < cap) ? 0 : -1;
}

static void strip_eol(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = '\0';
}

static void cache_entry_free(kr_cache_entry *e) {
    free(e->body);
    memset(e, 0, sizeof(*e));
}

static int cache_load(const char *url, kr_cache_entry *e) {
    memset(e, 0, sizeof(*e));
    if (!cache_enabled()) return -1;
    char path[512];
    if (cache_path_for(url, path, sizeof(path), 0) != 0) return -1;
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;

    char line[320];
    long long exp = 0;
    int has_ma = 0, no_c = 0, cs_i = 0, csp_c = 0;
    unsigned long long blen = 0;
    if (!fgets(line, sizeof(line), fp) ||
        sscanf(line, "KRC1 %lld %d %d %d %d %llu",
               &exp, &has_ma, &no_c, &cs_i, &csp_c, &blen) != 6 ||
        blen > KR_CACHE_MAX_BODY || csp_c < 0 || csp_c > 2) {
        fclose(fp);
        return -1;
    }
    if (!fgets(e->etag, sizeof(e->etag), fp) ||
        !fgets(e->last_mod, sizeof(e->last_mod), fp) ||
        !fgets(e->csp_img[0], sizeof(e->csp_img[0]), fp) ||
        !fgets(e->csp_img[1], sizeof(e->csp_img[1]), fp)) {
        fclose(fp);
        return -1;
    }
    strip_eol(e->etag);
    strip_eol(e->last_mod);
    strip_eol(e->csp_img[0]);
    strip_eol(e->csp_img[1]);

    if (blen > 0) {
        e->body = (uint8_t *)malloc((size_t)blen);
        if (!e->body || fread(e->body, 1, (size_t)blen, fp) != (size_t)blen) {
            fclose(fp);
            cache_entry_free(e);
            return -1;
        }
    }
    fclose(fp);
    e->expires = (int64_t)exp;
    e->has_max_age = has_ma;
    e->no_cache = no_c;
    e->cs = (kr_charset)cs_i;
    e->csp_count = (uint8_t)csp_c;
    e->body_len = (size_t)blen;
    return 0;
}

static void cache_prune(void) {
    char base[384], dir[416];
    if (get_kr_cache_base(base, sizeof(base), 0) != 0) return;
    int dn = snprintf(dir, sizeof(dir), "%s/http_cache", base);
    if (dn <= 0 || (size_t)dn >= sizeof(dir)) return;
    DIR *dp = opendir(dir);
    if (!dp) return;

    int count = 0;
    time_t oldest_t = 0;
    char oldest_path[640] = "";
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        size_t nl = strlen(de->d_name);
        if (nl < 5 || strcmp(de->d_name + nl - 4, ".krc") != 0) continue;
        char fp[640];
        int m = snprintf(fp, sizeof(fp), "%s/%s", dir, de->d_name);
        if (m <= 0 || (size_t)m >= sizeof(fp)) continue;
        struct stat st;
        if (stat(fp, &st) == 0) {
            count++;
            if (!oldest_path[0] || st.st_mtime < oldest_t) {
                oldest_t = st.st_mtime;
                kr_copy_str(oldest_path, sizeof(oldest_path), fp);
            }
        }
    }
    closedir(dp);
    if (count > KR_CACHE_MAX_FILES && oldest_path[0]) (void)unlink(oldest_path);
}

static void cache_store(const char *url, const kr_http_meta *m,
                        const uint8_t *body, size_t body_len) {
    if (!cache_enabled() || body_len > KR_CACHE_MAX_BODY) return;
    if (m->cc_no_store || m->has_set_cookie) return;
    if (!m->cc_has_max_age && !m->etag[0] && !m->last_mod[0]) return;

    char path[512], tmp[544];
    if (cache_path_for(url, path, sizeof(path), 1) != 0) return;
    int tn = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
    if (tn <= 0 || (size_t)tn >= sizeof(tmp)) return;

    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return;
    FILE *fp = fdopen(fd, "wb");
    if (!fp) { close(fd); unlink(tmp); return; }

    int64_t exp = m->cc_has_max_age ? ((int64_t)time(NULL) + (int64_t)m->cc_max_age) : 0;
    fprintf(fp, "KRC1 %lld %d %d %d %u %llu\n%s\n%s\n%s\n%s\n",
            (long long)exp, m->cc_has_max_age, m->cc_no_cache, (int)m->cs,
            (unsigned)m->csp_count, (unsigned long long)body_len,
            m->etag, m->last_mod, m->csp_img[0], m->csp_img[1]);
    int ok = (body_len == 0 || fwrite(body, 1, body_len, fp) == body_len);
    if (fclose(fp) == 0 && ok) {
        (void)rename(tmp, path);
        cache_prune();
    } else {
        (void)unlink(tmp);
    }
}

static void parse_cache_control(const char *v, size_t vlen, kr_http_meta *m) {
    size_t i = 0;
    while (i < vlen) {
        while (i < vlen && (v[i] == ' ' || v[i] == '\t' || v[i] == ',')) i++;
        size_t s = i;
        while (i < vlen && v[i] != ',') i++;
        size_t l = i - s;
        while (l > 0 && (v[s + l - 1] == ' ' || v[s + l - 1] == '\t')) l--;
        if (kr_ascii_ieq(v + s, l, "no-store")) m->cc_no_store = 1;
        else if (kr_ascii_ieq(v + s, l, "no-cache")) m->cc_no_cache = 1;
        else if (l > 8 && kr_ascii_ieq(v + s, 8, "max-age=")) {
            const char *d = v + s + 8;
            size_t dl = l - 8;
            if (dl >= 2 && d[0] == '"' && d[dl - 1] == '"') { d++; dl -= 2; }
            uint32_t acc = 0;
            int valid = (dl > 0);
            for (size_t k = 0; k < dl; k++) {
                if (d[k] < '0' || d[k] > '9') { valid = 0; break; }
                if (acc < 31536000u) acc = acc * 10u + (uint32_t)(d[k] - '0');
            }
            if (valid) {
                m->cc_has_max_age = 1;
                m->cc_max_age = acc;
            }
        }
    }
}

static int parse_http_headers(
    const char *hdr, size_t len, const char *host,
    kr_cookie_jar *jar, kr_http_meta *m
) {
    memset(m, 0, sizeof(*m));
    m->clen = -1;
    m->cs = KR_CS_AUTO;
    m->enc = KR_ENC_IDENTITY;

    const char *p = hdr;
    const char *end = hdr + len;
    const char *nl = memchr(p, '\n', (size_t)(end - p));
    if (!nl) return -1;

    const char *sp = memchr(p, ' ', (size_t)(nl - p));
    if (!sp) return -1;
    m->status = atoi(sp + 1);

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
                    if (kr_ascii_ieq(v + i, 7, "chunked")) { m->chunked = 1; break; }
                }
            } else if (kr_ascii_ieq(p, klen, "content-length")) {
                char num[32];
                size_t c = vlen < 31 ? vlen : 31;
                memcpy(num, v, c);
                num[c] = '\0';
                m->clen = strtoll(num, NULL, 10);
            } else if (kr_ascii_ieq(p, klen, "content-encoding")) {
                size_t el = vlen;
                while (el > 0 && (v[el - 1] == ' ' || v[el - 1] == '\t')) el--;
                if (el == 0 || kr_ascii_ieq(v, el, "identity")) m->enc = KR_ENC_IDENTITY;
                else if (kr_ascii_ieq(v, el, "gzip") || kr_ascii_ieq(v, el, "x-gzip")) m->enc = KR_ENC_GZIP;
                else if (kr_ascii_ieq(v, el, "deflate")) m->enc = KR_ENC_DEFLATE;
                else m->enc = KR_ENC_UNSUP;
            } else if (kr_ascii_ieq(p, klen, "location")) {
                size_t c = vlen < sizeof(m->loc) - 1 ? vlen : sizeof(m->loc) - 1;
                memcpy(m->loc, v, c);
                m->loc[c] = '\0';
            } else if (kr_ascii_ieq(p, klen, "content-type")) {
                for (size_t i = 0; i + 8 <= vlen; i++) {
                    if (kr_ascii_ieq(v + i, 8, "charset=")) {
                        const char *cs = v + i + 8;
                        size_t cl = 0;
                        while (i + 8 + cl < vlen && cs[cl] != ';' && cs[cl] != ' ') cl++;
                        m->cs = kr_parse_charset_name(cs, cl);
                        break;
                    }
                }
            } else if (kr_ascii_ieq(p, klen, "set-cookie")) {
                m->has_set_cookie = 1;
                char cbuf[320];
                size_t c = vlen < sizeof(cbuf) - 1 ? vlen : sizeof(cbuf) - 1;
                memcpy(cbuf, v, c);
                cbuf[c] = '\0';
                store_set_cookie(jar, cbuf, host);
            } else if (kr_ascii_ieq(p, klen, "strict-transport-security")) {
                size_t c = vlen < sizeof(m->sts) - 1 ? vlen : sizeof(m->sts) - 1;
                memcpy(m->sts, v, c);
                m->sts[c] = '\0';
            } else if (kr_ascii_ieq(p, klen, "content-security-policy")) {
                if (m->csp_count < 2) {
                    char cbuf[1024];
                    size_t c = vlen < sizeof(cbuf) - 1 ? vlen : sizeof(cbuf) - 1;
                    memcpy(cbuf, v, c);
                    cbuf[c] = '\0';
                    if (kr_csp_extract_img_src(cbuf, m->csp_img[m->csp_count],
                                               sizeof(m->csp_img[0]))) {
                        m->csp_count++;
                    }
                }
            } else if (kr_ascii_ieq(p, klen, "cache-control")) {
                parse_cache_control(v, vlen, m);
            } else if (kr_ascii_ieq(p, klen, "etag")) {
                size_t c = vlen < sizeof(m->etag) - 1 ? vlen : sizeof(m->etag) - 1;
                memcpy(m->etag, v, c);
                m->etag[c] = '\0';
            } else if (kr_ascii_ieq(p, klen, "last-modified")) {
                size_t c = vlen < sizeof(m->last_mod) - 1 ? vlen : sizeof(m->last_mod) - 1;
                memcpy(m->last_mod, v, c);
                m->last_mod[c] = '\0';
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    return 0;
}

typedef struct {
    uint8_t *buf;
    size_t   len;
    size_t   cap;
    size_t   max_bytes;
    int      overflow;
} kr_mem_buf;

static int mem_sink_append(kr_mem_buf *mb, const uint8_t *data, size_t n) {
    if (mb->overflow) return -1;
    if (n > mb->max_bytes || mb->len > mb->max_bytes - n) {
        mb->overflow = 1;
        return -1;
    }
    if (mb->len + n > mb->cap) {
        size_t ncap = mb->cap ? mb->cap * 2u : 16384u;
        while (ncap < mb->len + n) ncap *= 2u;
        if (ncap > mb->max_bytes) ncap = mb->max_bytes;
        uint8_t *nb = (uint8_t *)realloc(mb->buf, ncap);
        if (!nb) {
            mb->overflow = 1;
            return -1;
        }
        mb->buf = nb;
        mb->cap = ncap;
    }
    memcpy(mb->buf + mb->len, data, n);
    mb->len += n;
    return 0;
}

static int mem_sink(void *ctx, const uint8_t *data, size_t n) {
    return mem_sink_append((kr_mem_buf *)ctx, data, n);
}

typedef struct {
    kr_sink_fn  inner;
    void       *inner_ctx;
    kr_mem_buf *cap;
} kr_tee_ctx;

static int tee_sink(void *ctx, const uint8_t *data, size_t n) {
    kr_tee_ctx *t = (kr_tee_ctx *)ctx;
    if (t->cap && !t->cap->overflow) {
        (void)mem_sink_append(t->cap, data, n);
    }
    return t->inner(t->inner_ctx, data, n);
}

static void apply_doc_policy(kr_doc *doc, const kr_url *u,
                             const char csp[2][256], uint8_t csp_count) {
    format_origin(u, doc->page_origin, sizeof(doc->page_origin));
    doc->csp_count = csp_count <= 2 ? csp_count : 2;
    for (uint8_t i = 0; i < 2; i++) {
        if (i < doc->csp_count) kr_copy_str(doc->csp_img_src[i], sizeof(doc->csp_img_src[0]), csp[i]);
        else doc->csp_img_src[i][0] = '\0';
    }
}

static kr_fetch_status fetch_local_sink(
    const char *path, kr_sink_fn sink, void *sink_ctx,
    char *err_buf, size_t err_cap
) {
    if (strncmp(path, "file://", 7) == 0) path += 7;
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        set_err(err_buf, err_cap, "Yerel dosya acilamadi");
        return KR_FETCH_ERR_IO;
    }

    uint8_t buf[8192];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            set_err(err_buf, err_cap, "Dosya okuma hatasi");
            return KR_FETCH_ERR_IO;
        }
        if (n == 0) break;
        if (sink(sink_ctx, buf, (size_t)n) != 0) {
            close(fd);
            set_err(err_buf, err_cap, "Dosya yazma/boyut siniri hatasi");
            return KR_FETCH_ERR_IO;
        }
    }
    close(fd);
    return KR_FETCH_OK;
}

static kr_fetch_status kr_fetch_internal(
    const char    *url_or_path,
    kr_doc        *doc,
    kr_parser     *parser,
    kr_fd_sink_t  *fsink,
    kr_cookie_jar *jar,
    int            reader_mode,
    const char    *accept_hdr,
    const kr_doc  *policy_doc,
    char          *final_url,
    size_t         final_url_cap,
    char          *err_buf,
    size_t         err_cap
) {
    if (!strstr(url_or_path, "://") || strncmp(url_or_path, "file://", 7) == 0) {
        if (policy_doc && policy_doc->page_origin[0] != '\0') {
            set_err(err_buf, err_cap, "Yerel gorsel yolu engellendi");
            return KR_FETCH_ERR_HTTP;
        }
        if (final_url && final_url_cap > 0) {
            kr_copy_str(final_url, final_url_cap, url_or_path);
        }
        if (doc && parser) {
            kr_doc_reset(doc);
            kr_parser_init(parser, doc, reader_mode, KR_CS_AUTO);
            kr_fetch_status st = fetch_local_sink(url_or_path, parser_sink, parser, err_buf, err_cap);
            kr_parser_finish(parser);
            return st;
        }
        return fetch_local_sink(url_or_path, fd_sink, fsink, err_buf, err_cap);
    }

    char cur_url[KR_MAX_URL_LEN];
    kr_copy_str(cur_url, sizeof(cur_url), url_or_path);

    for (int redir = 0; redir <= KR_MAX_REDIRECTS; redir++) {
        kr_url u;
        if (kr_url_parse(cur_url, &u) != 0) {
            set_err(err_buf, err_cap, "Gecersiz URL");
            return KR_FETCH_ERR_URL;
        }
        if (strcmp(u.scheme, "http") == 0) {
            char upg[KR_MAX_URL_LEN];
            if (kr_hsts_check_upgrade(cur_url, upg, sizeof(upg)) == 1) {
                kr_copy_str(cur_url, sizeof(cur_url), upg);
                if (kr_url_parse(cur_url, &u) != 0) {
                    set_err(err_buf, err_cap, "Gecersiz HSTS URL");
                    return KR_FETCH_ERR_URL;
                }
            }
        }
        if (policy_doc && policy_doc->page_origin[0] != '\0') {
            char reason[128] = "";
            if (!kr_img_url_allowed(policy_doc, cur_url, reason, sizeof(reason))) {
                set_err(err_buf, err_cap, reason[0] ? reason : "CSP/mixed-content engelledi");
                return KR_FETCH_ERR_HTTP;
            }
        }
        int use_tls = (strcmp(u.scheme, "https") == 0);
#ifndef KR_WITH_BEARSSL
        if (use_tls) {
            set_err(err_buf, err_cap, "HTTPS icin WITH_BEARSSL=1 ile derleyin");
            return KR_FETCH_ERR_TLS_DISABLED;
        }
#endif

        int has_req_cookie = 0;
        if (jar && jar->count > 0) {
            for (int i = 0; i < jar->count; i++) {
                if (strcmp(jar->items[i].domain, u.host) == 0) {
                    has_req_cookie = 1;
                    break;
                }
            }
        }

        kr_cache_entry cent;
        int have_cache = 0;
        if (doc && parser && !has_req_cookie && cache_load(cur_url, &cent) == 0) {
            have_cache = 1;
            int64_t now = (int64_t)time(NULL);
            if (!cent.no_cache && cent.has_max_age && now < cent.expires) {
                if (final_url && final_url_cap > 0) kr_copy_str(final_url, final_url_cap, cur_url);
                kr_doc_reset(doc);
                kr_parser_init(parser, doc, reader_mode, cent.cs);
                if (cent.body_len > 0) kr_parser_feed(parser, cent.body, cent.body_len);
                kr_parser_finish(parser);
                apply_doc_policy(doc, &u, cent.csp_img, cent.csp_count);
                cache_entry_free(&cent);
                return KR_FETCH_OK;
            }
        }

        int fd = connect_tcp(u.host, u.port);
        if (fd < 0) {
            if (have_cache) cache_entry_free(&cent);
            set_err(err_buf, err_cap, "TCP baglantisi kurulamadi");
            return KR_FETCH_ERR_IO;
        }

        char req[2560];
        int rlen = snprintf(
            req, sizeof(req),
            "GET %s HTTP/1.1\r\n"
            "Host: %s\r\n"
            "User-Agent: KirlangicReader/0.2 (+https://github.com/fktybg/Kirlangic)\r\n"
            "Accept: %s\r\n"
            "Accept-Encoding: gzip, deflate\r\n"
            "Connection: close\r\n",
            u.path, u.host, accept_hdr
        );
        if (have_cache && rlen > 0 && (size_t)rlen < sizeof(req)) {
            if (cent.etag[0]) {
                rlen += snprintf(req + rlen, sizeof(req) - (size_t)rlen,
                                 "If-None-Match: %s\r\n", cent.etag);
            }
            if (cent.last_mod[0] && (size_t)rlen < sizeof(req)) {
                rlen += snprintf(req + rlen, sizeof(req) - (size_t)rlen,
                                 "If-Modified-Since: %s\r\n", cent.last_mod);
            }
        }
        if (has_req_cookie && rlen > 0 && (size_t)rlen < sizeof(req)) {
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
            if (have_cache) cache_entry_free(&cent);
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
            br_ssl_engine_set_buffer(&sc.eng, iobuf, sizeof(iobuf), 0);
            br_ssl_client_reset(&sc, u.host, 0);
            br_sslio_init(&ioc, &sc.eng, br_sock_read, &fd, br_sock_write, &fd);
            if (br_sslio_write_all(&ioc, req, (size_t)rlen) != 0 ||
                br_sslio_flush(&ioc) != 0) {
                close(fd);
                if (have_cache) cache_entry_free(&cent);
                if (err_buf && err_cap > 0) {
                    snprintf(err_buf, err_cap, "TLS el sikisma / yazma hatasi (kod %d)",
                             br_ssl_engine_last_error(&sc.eng));
                }
                return KR_FETCH_ERR_TLS_FAIL;
            }
        } else
#endif
        {
            if (sock_poll_write_all(fd, (const uint8_t *)req, (size_t)rlen) != 0) {
                close(fd);
                if (have_cache) cache_entry_free(&cent);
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
                if (have_cache) cache_entry_free(&cent);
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
                if (have_cache) cache_entry_free(&cent);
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

        kr_http_meta meta;
        if (parse_http_headers((const char *)hbuf, hdr_end, u.host, jar, &meta) != 0) {
            close(fd);
            if (have_cache) cache_entry_free(&cent);
            set_err(err_buf, err_cap, "HTTP basligi cozumlenemedi");
            return KR_FETCH_ERR_HTTP;
        }

        if (use_tls && meta.sts[0]) {
            kr_hsts_record_header(u.host, meta.sts);
        }

        if ((meta.status == 301 || meta.status == 302 || meta.status == 303 ||
             meta.status == 307 || meta.status == 308) && meta.loc[0] != '\0') {
#ifdef KR_WITH_BEARSSL
            if (use_tls) br_sslio_close(&ioc);
#endif
            close(fd);
            if (have_cache) cache_entry_free(&cent);
            char next_url[KR_MAX_URL_LEN];
            if (kr_url_resolve(&u, meta.loc, next_url, sizeof(next_url)) != 0) {
                set_err(err_buf, err_cap, "Gecersiz yonlendirme URL");
                return KR_FETCH_ERR_HTTP;
            }
            kr_copy_str(cur_url, sizeof(cur_url), next_url);
            continue;
        }

        if (meta.status == 304 && have_cache && doc && parser) {
#ifdef KR_WITH_BEARSSL
            if (use_tls) br_sslio_close(&ioc);
#endif
            close(fd);
            if (!meta.etag[0]) kr_copy_str(meta.etag, sizeof(meta.etag), cent.etag);
            if (!meta.last_mod[0]) kr_copy_str(meta.last_mod, sizeof(meta.last_mod), cent.last_mod);
            if (meta.cs == KR_CS_AUTO) meta.cs = cent.cs;
            if (meta.csp_count == 0 && cent.csp_count > 0) {
                meta.csp_count = cent.csp_count;
                kr_copy_str(meta.csp_img[0], sizeof(meta.csp_img[0]), cent.csp_img[0]);
                kr_copy_str(meta.csp_img[1], sizeof(meta.csp_img[1]), cent.csp_img[1]);
            }
            if (meta.cc_has_max_age && !has_req_cookie) {
                cache_store(cur_url, &meta, cent.body, cent.body_len);
            }
            if (final_url && final_url_cap > 0) kr_copy_str(final_url, final_url_cap, cur_url);
            kr_doc_reset(doc);
            kr_parser_init(parser, doc, reader_mode, meta.cs);
            if (cent.body_len > 0) kr_parser_feed(parser, cent.body, cent.body_len);
            kr_parser_finish(parser);
            apply_doc_policy(doc, &u, meta.csp_img, meta.csp_count);
            cache_entry_free(&cent);
            return KR_FETCH_OK;
        }
        if (have_cache) {
            cache_entry_free(&cent);
            have_cache = 0;
        }

        if (meta.enc == KR_ENC_UNSUP) {
#ifdef KR_WITH_BEARSSL
            if (use_tls) br_sslio_close(&ioc);
#endif
            close(fd);
            set_err(err_buf, err_cap, "Desteklenmeyen Content-Encoding");
            return KR_FETCH_ERR_HTTP;
        }

        if (!doc && meta.status >= 400) {
#ifdef KR_WITH_BEARSSL
            if (use_tls) br_sslio_close(&ioc);
#endif
            close(fd);
            if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "HTTP %d", meta.status);
            return KR_FETCH_ERR_HTTP;
        }
        if (!doc && fsink && meta.enc == KR_ENC_IDENTITY &&
            meta.clen >= 0 && (uint64_t)meta.clen > (uint64_t)fsink->max_bytes) {
#ifdef KR_WITH_BEARSSL
            if (use_tls) br_sslio_close(&ioc);
#endif
            close(fd);
            set_err(err_buf, err_cap, "Boyut siniri asildi");
            return KR_FETCH_ERR_HTTP;
        }

        if (final_url && final_url_cap > 0) {
            kr_copy_str(final_url, final_url_cap, cur_url);
        }

        int compressed = (meta.enc == KR_ENC_GZIP || meta.enc == KR_ENC_DEFLATE);
        int want_cache = (doc && parser && meta.status == 200 && !has_req_cookie &&
                          !meta.has_set_cookie && !meta.cc_no_store &&
                          (meta.cc_has_max_age || meta.etag[0] || meta.last_mod[0]) &&
                          cache_enabled());

        kr_mem_buf comp_mb;
        memset(&comp_mb, 0, sizeof(comp_mb));
        comp_mb.max_bytes = doc ? KR_CACHE_MAX_BODY :
                            (fsink && fsink->max_bytes < KR_DOC_INF_MAX ? fsink->max_bytes : KR_DOC_INF_MAX);

        kr_mem_buf cache_mb;
        memset(&cache_mb, 0, sizeof(cache_mb));
        cache_mb.max_bytes = KR_CACHE_MAX_BODY;

        kr_tee_ctx tee;
        memset(&tee, 0, sizeof(tee));

        kr_sink_fn sink = NULL;
        void *sink_ctx = NULL;
        if (compressed) {
            sink = mem_sink;
            sink_ctx = &comp_mb;
        } else if (doc && parser) {
            kr_doc_reset(doc);
            kr_parser_init(parser, doc, reader_mode, meta.cs);
            if (want_cache) {
                tee.inner = parser_sink;
                tee.inner_ctx = parser;
                tee.cap = &cache_mb;
                sink = tee_sink;
                sink_ctx = &tee;
            } else {
                sink = parser_sink;
                sink_ctx = parser;
            }
        } else {
            sink = fd_sink;
            sink_ctx = fsink;
        }

        kr_chunk_dec cdec;
        memset(&cdec, 0, sizeof(cdec));

        size_t body_tail = hused - hdr_end;
        int64_t got = 0;
        int sink_rc = 0;
        if (body_tail > 0) {
            size_t take = body_tail;
            if (!meta.chunked && meta.clen >= 0 && (int64_t)take > meta.clen) {
                take = (size_t)meta.clen;
            }
            if (meta.chunked) sink_rc = feed_chunked(&cdec, sink, sink_ctx, hbuf + hdr_end, take);
            else              sink_rc = sink(sink_ctx, hbuf + hdr_end, take);
            got += (int64_t)take;
        }

        while (sink_rc == 0 && !(meta.chunked && cdec.state == 5) &&
               (meta.clen < 0 || got < meta.clen)) {
            ssize_t n;
#ifdef KR_WITH_BEARSSL
            n = use_tls ? br_sslio_read(&ioc, rbuf, sizeof(rbuf))
                        : sock_poll_read(fd, rbuf, sizeof(rbuf));
#else
            n = sock_poll_read(fd, rbuf, sizeof(rbuf));
#endif
            if (n <= 0) break;
            size_t take = (size_t)n;
            if (!meta.chunked && meta.clen >= 0 && got + (int64_t)take > meta.clen) {
                take = (size_t)(meta.clen - got);
            }
            if (meta.chunked) sink_rc = feed_chunked(&cdec, sink, sink_ctx, rbuf, take);
            else              sink_rc = sink(sink_ctx, rbuf, take);
            got += (int64_t)take;
        }

#ifdef KR_WITH_BEARSSL
        if (use_tls) br_sslio_close(&ioc);
#endif
        close(fd);

        if (sink_rc != 0) {
            free(comp_mb.buf);
            free(cache_mb.buf);
            if (!compressed && doc && parser) kr_parser_finish(parser);
            set_err(err_buf, err_cap, "Indirme yazma/boyut siniri hatasi");
            return KR_FETCH_ERR_IO;
        }

        if (compressed) {
            size_t max_out = doc ? KR_DOC_INF_MAX : (fsink ? fsink->max_bytes : KR_DOC_INF_MAX);
            kr_inf_sink_fn isink = NULL;
            void *ictx = NULL;
            if (doc && parser) {
                kr_doc_reset(doc);
                kr_parser_init(parser, doc, reader_mode, meta.cs);
                if (want_cache) {
                    tee.inner = parser_sink;
                    tee.inner_ctx = parser;
                    tee.cap = &cache_mb;
                    isink = tee_sink;
                    ictx = &tee;
                } else {
                    isink = parser_sink;
                    ictx = parser;
                }
            } else {
                isink = fd_sink;
                ictx = fsink;
            }
            int irc = kr_inflate_auto(meta.enc, comp_mb.buf, comp_mb.len,
                                      max_out, isink, ictx, NULL);
            free(comp_mb.buf);
            if (doc && parser) kr_parser_finish(parser);
            if (irc != 0) {
                free(cache_mb.buf);
                set_err(err_buf, err_cap,
                        irc == -2 ? "Acilmis boyut siniri asildi" : "Sikistirma acma hatasi");
                return KR_FETCH_ERR_HTTP;
            }
        } else if (doc && parser) {
            kr_parser_finish(parser);
        }

        if (doc && parser) {
            apply_doc_policy(doc, &u, meta.csp_img, meta.csp_count);
            if (want_cache && !cache_mb.overflow) {
                cache_store(cur_url, &meta, cache_mb.buf, cache_mb.len);
            }
        }
        free(cache_mb.buf);

        if (meta.status >= 400) {
            if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "HTTP %d", meta.status);
            return KR_FETCH_ERR_HTTP;
        }
        return KR_FETCH_OK;
    }

    set_err(err_buf, err_cap, "Yonlendirme siniri asildi");
    return KR_FETCH_ERR_REDIRECT_LIMIT;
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
    kr_parser parser;
    return kr_fetch_internal(
        url_or_path, doc, &parser, NULL, jar, reader_mode,
        "text/html,text/plain;q=0.9,*/*;q=0.1",
        NULL, final_url, final_url_cap, err_buf, err_cap
    );
}

kr_fetch_status kr_fetch_to_fd_ex(
    const char    *url_or_path,
    int            out_fd,
    kr_cookie_jar *jar,
    size_t         max_bytes,
    size_t        *out_bytes,
    const kr_doc  *policy_doc,
    char          *err_buf,
    size_t         err_cap
) {
    if (out_bytes) *out_bytes = 0;
    if (out_fd < 0 || max_bytes == 0) {
        set_err(err_buf, err_cap, "Gecersiz hedef fd");
        return KR_FETCH_ERR_IO;
    }
    kr_fd_sink_t fsink;
    fsink.fd = out_fd;
    fsink.written = 0;
    fsink.max_bytes = max_bytes;
    kr_fetch_status st = kr_fetch_internal(
        url_or_path, NULL, NULL, &fsink, jar, 0,
        "image/png,image/jpeg,image/*;q=0.8,*/*;q=0.1",
        policy_doc, NULL, 0, err_buf, err_cap
    );
    if (out_bytes) *out_bytes = fsink.written;
    return st;
}

kr_fetch_status kr_fetch_to_fd(
    const char    *url_or_path,
    int            out_fd,
    kr_cookie_jar *jar,
    size_t         max_bytes,
    size_t        *out_bytes,
    char          *err_buf,
    size_t         err_cap
) {
    return kr_fetch_to_fd_ex(url_or_path, out_fd, jar, max_bytes,
                             out_bytes, NULL, err_buf, err_cap);
}


static int kr_url_enc_append(char *out, size_t cap, size_t *pos, const char *s, size_t n) {
    static const char hex[] = "0123456789ABCDEF";
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~') {
            if (*pos + 1 >= cap) return -1;
            out[(*pos)++] = (char)c;
        } else if (c == ' ') {
            if (*pos + 1 >= cap) return -1;
            out[(*pos)++] = '+';
        } else {
            if (*pos + 3 >= cap) return -1;
            out[(*pos)++] = '%';
            out[(*pos)++] = hex[c >> 4];
            out[(*pos)++] = hex[c & 0x0Fu];
        }
    }
    return 0;
}

static void kr_copy_str(char *dst, size_t cap, const char *src) {
    if (!cap) return;
    size_t n = strnlen(src, cap - 1);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

int kr_form_build_get_url(
    const kr_doc       *doc,
    uint32_t            form_idx,
    const char         *base_url,
    const char *const  *edit_vals,
    size_t              edit_count,
    char               *out,
    size_t              out_cap
) {
    if (!doc || !out || out_cap < 2 || form_idx >= doc->form_count) return -1;
    const kr_form *fm = &doc->forms[form_idx];
    if (fm->method != 0) return -2;

    char resolved[KR_MAX_URL_LEN];
    resolved[0] = '\0';
    if (fm->action_len > 0) {
        char act[KR_MAX_URL_LEN];
        size_t al = fm->action_len < sizeof(act) - 1 ? fm->action_len : sizeof(act) - 1;
        memcpy(act, doc->urls.base + fm->action_off, al);
        act[al] = '\0';
        if (strncmp(act, "http://", 7) == 0 || strncmp(act, "https://", 8) == 0) {
            memcpy(resolved, act, al + 1);
        } else if (base_url && base_url[0]) {
            kr_url bu;
            memset(&bu, 0, sizeof(bu));
            if (kr_url_parse(base_url, &bu) != 0 ||
                kr_url_resolve(&bu, act, resolved, sizeof(resolved)) != 0) {
                return -1;
            }
        } else {
            return -1;
        }
    } else if (base_url && base_url[0]) {
        kr_copy_str(resolved, sizeof(resolved), base_url);
    } else {
        return -1;
    }

    char *hash = strchr(resolved, '#');
    if (hash) *hash = '\0';

    size_t rlen = strlen(resolved);
    if (rlen + 1 >= out_cap) return -1;
    memcpy(out, resolved, rlen);
    size_t pos = rlen;

    int has_q = (strchr(resolved, '?') != NULL);
    int need_sep = has_q ? (pos > 0 && out[pos - 1] != '?' && out[pos - 1] != '&') : 0;
    size_t edit_i = 0;

    for (uint32_t i = 0; i < fm->input_count; i++) {
        uint32_t gi = fm->input_start + i;
        if (gi >= doc->form_input_count) break;
        const kr_form_input *in = &doc->form_inputs[gi];
        if (in->name_len == 0) continue;

        const char *val_ptr = NULL;
        size_t val_len = 0;
        if (in->type == KR_INPUT_TEXT || in->type == KR_INPUT_SEARCH) {
            if (edit_i < edit_count && edit_vals && edit_vals[edit_i]) {
                val_ptr = edit_vals[edit_i];
                val_len = strlen(val_ptr);
            } else {
                val_ptr = (const char *)(doc->urls.base + in->val_off);
                val_len = in->val_len;
            }
            edit_i++;
        } else if (in->type == KR_INPUT_HIDDEN) {
            val_ptr = (const char *)(doc->urls.base + in->val_off);
            val_len = in->val_len;
        } else {
            continue;
        }

        if (pos + 1 >= out_cap) return -1;
        if (!has_q) {
            out[pos++] = '?';
            has_q = 1;
        } else if (need_sep) {
            out[pos++] = '&';
        }
        need_sep = 1;

        if (kr_url_enc_append(out, out_cap, &pos,
                              (const char *)(doc->urls.base + in->name_off),
                              in->name_len) != 0) return -1;
        if (pos + 1 >= out_cap) return -1;
        out[pos++] = '=';
        if (kr_url_enc_append(out, out_cap, &pos, val_ptr, val_len) != 0) return -1;
    }
    out[pos] = '\0';
    return 0;
}
