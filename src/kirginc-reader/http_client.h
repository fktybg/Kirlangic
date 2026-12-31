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
/* 0=OK, -1=hata/tasma, -2=POST desteklenmiyor (Y3 onerilir) */
int kr_csp_extract_img_src(const char *csp_hdr, char *out, size_t out_cap);
/* 1=izinli, 0=engellendi (CSP img-src veya mixed-content) */
int kr_img_url_allowed(const kr_doc *doc, const char *img_url, char *reason, size_t reason_cap);
void kr_hsts_record_header(const char *host, const char *sts_val);
/* 1=https'e yukseltildi, 0=degismedi */
int kr_hsts_check_upgrade(const char *url, char *out, size_t out_cap);

int kr_form_build_get_url(
    const kr_doc       *doc,
    uint32_t            form_idx,
    const char         *base_url,
    const char *const  *edit_vals,
    size_t              edit_count,
    char               *out,
    size_t              out_cap
);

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

kr_fetch_status kr_fetch_to_fd(
    const char    *url_or_path,
    int            out_fd,
    kr_cookie_jar *jar,
    size_t         max_bytes,
    size_t        *out_bytes,
    char          *err_buf,
    size_t         err_cap
);

kr_fetch_status kr_fetch_to_fd_ex(
    const char    *url_or_path,
    int            out_fd,
    kr_cookie_jar *jar,
    size_t         max_bytes,
    size_t        *out_bytes,
    const kr_doc  *policy_doc,
    char          *err_buf,
    size_t         err_cap
);

#endif /* KR_HTTP_CLIENT_H */
