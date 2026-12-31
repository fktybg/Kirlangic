#ifndef KIRLANGIC_MEMFD_V1_H
#define KIRLANGIC_MEMFD_V1_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "kirginc_ipc_v1.h"

#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC       0x0001U
#endif
#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING 0x0002U
#endif
#ifndef F_ADD_SEALS
#define F_ADD_SEALS       1033
#define F_GET_SEALS       1034
#define F_SEAL_SEAL       0x0001
#define F_SEAL_SHRINK     0x0002
#define F_SEAL_GROW       0x0004
#define F_SEAL_WRITE      0x0008
#endif

#define KM_ASSET_FMT_RGBA8888_PREMUL 1u
#define KM_ASSET_MAX_DIM             16384u
#define KM_ASSET_MAX_BYTES           (64u * 1024u * 1024u)
#define KM_REQUIRED_SEALS \
    (F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL)

typedef int (*km_fill_row_fn)(void *ctx, uint32_t y,
                              uint8_t *dst_rgba, uint32_t width);

static inline int km_check_rgba_dims(uint32_t w, uint32_t h,
                                     uint32_t stride, uint32_t byte_len) {
    if (!w || !h || w > KM_ASSET_MAX_DIM || h > KM_ASSET_MAX_DIM) return -1;
    if (stride < w * 4u || byte_len > KM_ASSET_MAX_BYTES) return -1;
    uint64_t need = (uint64_t)stride * (uint64_t)h;
    if (!need || need > KM_ASSET_MAX_BYTES || need > (uint64_t)byte_len)
        return -1;
    return 0;
}

static inline int km_create_sealed_rgba(const char *name,
                                        uint32_t surec_id,
                                        uint32_t asset_id,
                                        uint32_t width, uint32_t height,
                                        km_fill_row_fn fill_row, void *ctx,
                                        int *out_fd,
                                        ipc_asset_ready_t *out_meta) {
    if (!fill_row || !out_fd || !out_meta) return -1;
    if (!width || !height || width > KM_ASSET_MAX_DIM ||
        height > KM_ASSET_MAX_DIM) return -1;
    uint32_t stride = width * 4u;
    uint64_t total64 = (uint64_t)stride * (uint64_t)height;
    if (!total64 || total64 > KM_ASSET_MAX_BYTES) return -1;
    size_t total = (size_t)total64;

    int fd = memfd_create(name ? name : "kr-asset",
                          MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)total) != 0) { close(fd); return -1; }
    void *map = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) { close(fd); return -1; }
    uint8_t *base = (uint8_t *)map;
    for (uint32_t y = 0; y < height; y++) {
        if (fill_row(ctx, y, base + (size_t)y * (size_t)stride, width) != 0) {
            munmap(map, total);
            close(fd);
            return -1;
        }
    }
    /* F_SEAL_WRITE oncesi munmap zorunlu */
    if (munmap(map, total) != 0) { close(fd); return -1; }
    if (fcntl(fd, F_ADD_SEALS, KM_REQUIRED_SEALS) != 0) {
        close(fd);
        return -1;
    }
    out_meta->key.surec_id = surec_id;
    out_meta->key.asset_id = asset_id;
    out_meta->width = width;
    out_meta->height = height;
    out_meta->stride = stride;
    out_meta->byte_len = (uint32_t)total;
    out_meta->format = KM_ASSET_FMT_RGBA8888_PREMUL;
    *out_fd = fd;
    return 0;
}

static inline int km_validate_asset_fd(int fd, const ipc_asset_ready_t *meta) {
    if (fd < 0 || !meta || meta->format != KM_ASSET_FMT_RGBA8888_PREMUL)
        return -1;
    if (km_check_rgba_dims(meta->width, meta->height,
                           meta->stride, meta->byte_len) != 0) return -1;
    int seals = fcntl(fd, F_GET_SEALS);
    if (seals < 0 || (seals & KM_REQUIRED_SEALS) != KM_REQUIRED_SEALS)
        return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0 ||
        (uint64_t)st.st_size < (uint64_t)meta->byte_len) return -1;
    return 0;
}

/* Premultiplied RGBA8888 -> Cairo CAIRO_FORMAT_ARGB32 (0xAARRGGBB) */
static inline void km_rgba_to_cairo_argb32_row(const uint8_t *rgba,
                                               uint32_t *argb_out,
                                               uint32_t width) {
    for (uint32_t x = 0; x < width; x++) {
        uint32_t r = rgba[x * 4u + 0u], g = rgba[x * 4u + 1u];
        uint32_t b = rgba[x * 4u + 2u], a = rgba[x * 4u + 3u];
        argb_out[x] = (a << 24) | (r << 16) | (g << 8) | b;
    }
}

#endif /* KIRLANGIC_MEMFD_V1_H */
