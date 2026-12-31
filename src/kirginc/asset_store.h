#ifndef KIRLANGIC_ASSET_STORE_H
#define KIRLANGIC_ASSET_STORE_H

#include "../../include/kirginc_memfd_v1.h"
#include <cairo.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

#define KR_ASSET_CACHE_MAX_SLOTS 64u
#define KR_ASSET_CACHE_MAX_BYTES (32u * 1024u * 1024u)

typedef struct {
    int in_use;
    ipc_asset_key_t key;
    uint32_t width, height;
    size_t bytes;
    uint64_t last_used;
    cairo_surface_t *surf;
} kr_asset_slot_t;

typedef struct {
    kr_asset_slot_t slots[KR_ASSET_CACHE_MAX_SLOTS];
    size_t count, used_bytes;
    uint64_t tick;
} kr_asset_store_t;

static inline void kr_asset_slot_free(kr_asset_store_t *s, kr_asset_slot_t *sl) {
    if (!sl->in_use) return;
    if (sl->surf) cairo_surface_destroy(sl->surf);
    s->used_bytes = (s->used_bytes >= sl->bytes) ? (s->used_bytes - sl->bytes) : 0;
    if (s->count > 0) s->count--;
    memset(sl, 0, sizeof(*sl));
}

static inline void kr_asset_store_free(kr_asset_store_t *s) {
    if (!s) return;
    for (size_t i = 0; i < KR_ASSET_CACHE_MAX_SLOTS; i++) kr_asset_slot_free(s, &s->slots[i]);
    s->tick = 0;
}

static inline kr_asset_slot_t *kr_asset_find(kr_asset_store_t *s,
                                             uint32_t sid, uint32_t aid) {
    for (size_t i = 0; i < KR_ASSET_CACHE_MAX_SLOTS; i++) {
        kr_asset_slot_t *sl = &s->slots[i];
        if (sl->in_use && sl->key.surec_id == sid && sl->key.asset_id == aid) return sl;
    }
    return NULL;
}

static inline void kr_asset_remove(kr_asset_store_t *s, uint32_t sid, uint32_t aid) {
    kr_asset_slot_t *sl = s ? kr_asset_find(s, sid, aid) : NULL;
    if (sl) kr_asset_slot_free(s, sl);
}

static inline void kr_asset_clear_proc(kr_asset_store_t *s, uint32_t sid) {
    if (!s) return;
    for (size_t i = 0; i < KR_ASSET_CACHE_MAX_SLOTS; i++)
        if (s->slots[i].in_use && s->slots[i].key.surec_id == sid)
            kr_asset_slot_free(s, &s->slots[i]);
}

static inline int kr_asset_evict_lru(kr_asset_store_t *s) {
    size_t best = KR_ASSET_CACHE_MAX_SLOTS;
    uint64_t oldest = UINT64_MAX;
    for (size_t i = 0; i < KR_ASSET_CACHE_MAX_SLOTS; i++) {
        if (s->slots[i].in_use && s->slots[i].last_used <= oldest) {
            oldest = s->slots[i].last_used;
            best = i;
        }
    }
    if (best == KR_ASSET_CACHE_MAX_SLOTS) return -1;
    kr_asset_slot_free(s, &s->slots[best]);
    return 0;
}

static inline int kr_asset_put_memfd(kr_asset_store_t *s, int mfd,
                                     const ipc_asset_ready_t *meta) {
    if (!s || !meta || km_validate_asset_fd(mfd, meta) != 0) return -1;
    if ((uint64_t)meta->width * 4ull * meta->height > KR_ASSET_CACHE_MAX_BYTES) return -1;

    cairo_surface_t *surf = cairo_image_surface_create(
        CAIRO_FORMAT_ARGB32, (int)meta->width, (int)meta->height);
    if (!surf || cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) goto fail;
    int ds = cairo_image_surface_get_stride(surf);
    if (ds <= 0 || (uint32_t)ds < meta->width * 4u || (uint32_t)ds % 4u != 0u) goto fail;
    uint64_t sb64 = (uint64_t)(uint32_t)ds * meta->height;
    if (sb64 > KR_ASSET_CACHE_MAX_BYTES) goto fail;
    size_t sb = (size_t)sb64;

    const uint8_t *ro = (const uint8_t *)mmap(NULL, meta->byte_len, PROT_READ, MAP_SHARED, mfd, 0);
    if (ro == MAP_FAILED) goto fail;
    uint8_t *dst = cairo_image_surface_get_data(surf);
    if (!dst) { munmap((void *)ro, meta->byte_len); goto fail; }
    cairo_surface_flush(surf);
    for (uint32_t y = 0; y < meta->height; y++)
        km_rgba_to_cairo_argb32_row(ro + (size_t)y * meta->stride,
                                    (uint32_t *)(void *)(dst + (size_t)y * (size_t)ds),
                                    meta->width);
    munmap((void *)ro, meta->byte_len);
    cairo_surface_mark_dirty(surf);

    kr_asset_slot_t *sl = kr_asset_find(s, meta->key.surec_id, meta->key.asset_id);
    if (sl) kr_asset_slot_free(s, sl);
    while (s->count >= KR_ASSET_CACHE_MAX_SLOTS ||
           sb > KR_ASSET_CACHE_MAX_BYTES - s->used_bytes) {
        if (kr_asset_evict_lru(s) != 0) goto fail;
    }
    for (size_t i = 0; i < KR_ASSET_CACHE_MAX_SLOTS; i++)
        if (!s->slots[i].in_use) { sl = &s->slots[i]; break; }
    if (!sl) goto fail;
    sl->in_use = 1;
    sl->key = meta->key;
    sl->width = meta->width;
    sl->height = meta->height;
    sl->bytes = sb;
    sl->last_used = ++s->tick;
    sl->surf = surf;
    s->count++;
    s->used_bytes += sb;
    return 0;
fail:
    if (surf) cairo_surface_destroy(surf);
    return -1;
}

static inline int kr_asset_draw(kr_asset_store_t *s, cairo_t *cr,
                                uint32_t sid, uint32_t aid,
                                double x, double y, double w, double h) {
    if (!s || !cr || w <= 0.0 || h <= 0.0) return -1;
    kr_asset_slot_t *sl = kr_asset_find(s, sid, aid);
    if (!sl || !sl->surf) return -1;
    sl->last_used = ++s->tick;
    cairo_save(cr);
    cairo_translate(cr, x, y);
    if (w != (double)sl->width || h != (double)sl->height)
        cairo_scale(cr, w / (double)sl->width, h / (double)sl->height);
    cairo_set_source_surface(cr, sl->surf, 0.0, 0.0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
    cairo_rectangle(cr, 0.0, 0.0, (double)sl->width, (double)sl->height);
    cairo_fill(cr);
    cairo_restore(cr);
    return 0;
}

#endif /* KIRLANGIC_ASSET_STORE_H */
