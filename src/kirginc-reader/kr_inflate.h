#ifndef KR_INFLATE_H
#define KR_INFLATE_H

#include <stddef.h>
#include <stdint.h>

typedef int (*kr_inf_sink_fn)(void *ctx, const uint8_t *data, size_t len);

typedef enum {
    KR_ENC_IDENTITY = 0,
    KR_ENC_GZIP     = 1,
    KR_ENC_DEFLATE  = 2,
    KR_ENC_UNSUP    = 3
} kr_content_enc;

/* 0=OK, -1=veri/CRC hatasi, -2=boyut siniri, -3=sink hatasi */
int kr_inflate_auto(
    kr_content_enc  enc,
    const uint8_t  *in,
    size_t          in_len,
    size_t          max_out,
    kr_inf_sink_fn  sink,
    void           *sink_ctx,
    size_t         *out_total
);

#endif /* KR_INFLATE_H */
