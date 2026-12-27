#ifndef KR_HTTP_CLIENT_H
#define KR_HTTP_CLIENT_H

#include <stddef.h>
#include "html_parser.h"

#define KR_MAX_URL_LEN   1024
#define KR_MAX_HOST_LEN  256
#define KR_MAX_PATH_LEN  768
#define KR_MAX_COOKIES   8

typedef struct {
    char name[64];
    char value[192];
    char domain[128];
} kr_cookie;

typedef struct {
    kr_cookie items[KR_MAX_COOKIES];
    int       count;
} kr_cookie_jar;

typedef struct {
    char     scheme[16];
    char     host[KR_MAX_HOST_LEN];
    uint16_t port;
    char     path[KR_MAX_PATH_LEN];
} kr_url;

typedef enum {
    KR_FETCH_OK = 0,
    KR_FETCH_ERR_URL,
    KR_FETCH_ERR_IO,
    KR_FETCH_ERR_TLS_DISABLED,
    KR_FETCH_ERR_TLS_FAIL,
    KR_FETCH_ERR_HTTP,
    KR_FETCH_ERR_REDIRECT_LIMIT,
    KR_FETCH_ERR_TIMEOUT
} kr_fetch_status;

int kr_url_parse(const char *raw, kr_url *out);
int kr_url_resolve(const kr_url *base, const char *rel, char *out, size_t out_cap);

kr_fetch_status kr_fetch_to_doc(
    const char    *url_or_path,
    kr_doc        *doc,
    kr_cookie_jar *jar,
    int            reader_mode,
    char          *final_url,
    size_t         final_url_cap,
    char          *err_buf,
    size_t         err_cap
);

#endif /* KR_HTTP_CLIENT_H */
