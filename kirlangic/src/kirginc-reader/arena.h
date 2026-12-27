#ifndef KR_ARENA_H
#define KR_ARENA_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

#define KR_ARENA_INVALID 0xFFFFFFFFu

typedef struct {
    uint8_t *base;
    size_t   cap;
    size_t   used;
    size_t   peak;
    int      owns_mmap;
} kr_arena;

static inline int kr_arena_init_mmap(kr_arena *a, size_t cap) {
    void *p = mmap(NULL, cap, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        a->base = NULL;
        a->cap = a->used = a->peak = 0;
        a->owns_mmap = 0;
        return -1;
    }
    a->base = (uint8_t *)p;
    a->cap = cap;
    a->used = 0;
    a->peak = 0;
    a->owns_mmap = 1;
    return 0;
}

static inline void kr_arena_init_slice(kr_arena *a, uint8_t *base, size_t cap) {
    a->base = base;
    a->cap = cap;
    a->used = 0;
    a->peak = 0;
    a->owns_mmap = 0;
}

static inline void kr_arena_reset(kr_arena *a) {
    a->used = 0;
}

static inline void kr_arena_destroy(kr_arena *a) {
    if (a->owns_mmap && a->base && a->cap > 0) {
        munmap(a->base, a->cap);
    }
    a->base = NULL;
    a->cap = a->used = a->peak = 0;
    a->owns_mmap = 0;
}

static inline uint32_t kr_arena_alloc(kr_arena *a, size_t size, size_t align) {
    if (!a || !a->base || align == 0 || (align & (align - 1u)) != 0) {
        return KR_ARENA_INVALID;
    }
    size_t mask = align - 1u;
    if (a->used > SIZE_MAX - mask) {
        return KR_ARENA_INVALID;
    }
    size_t aligned = (a->used + mask) & ~mask;
    if (size > a->cap || aligned > a->cap - size || aligned > (size_t)0xFFFFFFFEu) {
        return KR_ARENA_INVALID;
    }
    a->used = aligned + size;
    if (a->used > a->peak) {
        a->peak = a->used;
    }
    return (uint32_t)aligned;
}

static inline int kr_arena_push_byte(kr_arena *a, uint8_t b) {
    if (!a || !a->base || a->used >= a->cap) {
        return -1;
    }
    a->base[a->used++] = b;
    if (a->used > a->peak) {
        a->peak = a->used;
    }
    return 0;
}

static inline uint32_t kr_arena_push_bytes(kr_arena *a, const void *src, size_t len) {
    uint32_t off = kr_arena_alloc(a, len, 1);
    if (off == KR_ARENA_INVALID) {
        return KR_ARENA_INVALID;
    }
    if (len > 0) {
        memcpy(a->base + off, src, len);
    }
    return off;
}

#endif /* KR_ARENA_H */
