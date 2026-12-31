#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ipc_client.h"
#include "html_parser.h"
#include "http_client.h"
#include "../../include/display_list_v1.h"
#include "../../include/kirginc_ipc_v1.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <poll.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING 0x0002U
#endif
#ifndef F_ADD_SEALS
#define F_ADD_SEALS   1033
#define F_GET_SEALS   1034
#define F_SEAL_SEAL   0x0001
#define F_SEAL_SHRINK 0x0002
#define F_SEAL_GROW   0x0004
#define F_SEAL_WRITE  0x0008
#endif
#ifndef MSG_CMSG_CLOEXEC
#define MSG_CMSG_CLOEXEC 0
#endif

#define KR_IPC_MAX_HISTORY 16
#define KR_DL_MAX_BYTES    (16u * 1024u * 1024u)
#define KR_STYLE_COUNT     11u
#define KR_CAP_SUPPORTED   (IPC_CAP_DISPLAY_LIST_V1 | IPC_CAP_MEMFD_ASSETS | IPC_CAP_MEASURE_TEXT_BATCH | IPC_CAP_METRICS_TABLE | IPC_CAP_SET_VISIBLE | IPC_CAP_CAPTURE_Y1)
#define KR_DEFER_MAX       4u
#define KR_MEAS_CACHE_MAX  4096u
#define KR_IMG_FETCH_MAX   (8u * 1024u * 1024u)
#define KR_IMG_MAX_DECODE  1024u

typedef struct {
    uint32_t asset_id;
    uint32_t w;
    uint32_t h;
    uint8_t  ready;
} kr_ipc_asset_t;

static const dl_style_t KR_STYLES[KR_STYLE_COUNT] = {
    /* 0: govde normal */
    { 16u, 0xFF1A1A1Au, 0xFFFFFFFFu, 0u },
    /* 1: govde kalin */
    { 16u, 0xFF1A1A1Au, 0xFFFFFFFFu, DL_STYLE_FLAG_BOLD },
    /* 2: govde egik */
    { 16u, 0xFF1A1A1Au, 0xFFFFFFFFu, DL_STYLE_FLAG_ITALIC },
    /* 3: monospace / pre / code */
    { 14u, 0xFF1E293Bu, 0xFFF1F5F9u, DL_STYLE_FLAG_MONO },
    /* 4: baglanti */
    { 16u, 0xFF0B57D0u, 0xFFFFFFFFu, DL_STYLE_FLAG_UNDERLINE },
    /* 5: H1 */
    { 26u, 0xFF0F172Au, 0xFFFFFFFFu, DL_STYLE_FLAG_BOLD },
    /* 6: H2 */
    { 22u, 0xFF0F172Au, 0xFFFFFFFFu, DL_STYLE_FLAG_BOLD },
    /* 7: H3 */
    { 18u, 0xFF1E293Bu, 0xFFFFFFFFu, DL_STYLE_FLAG_BOLD },
    /* 8: H4-H6 */
    { 16u, 0xFF1E293Bu, 0xFFFFFFFFu, DL_STYLE_FLAG_BOLD },
    /* 9: alinti */
    { 15u, 0xFF475569u, 0xFFF8FAFCu, DL_STYLE_FLAG_ITALIC },
    /* 10: gorsel alt / baslik */
    { 14u, 0xFF64748Bu, 0xFFFFFFFFu, DL_STYLE_FLAG_ITALIC }
};

typedef struct {
    char     url[KR_MAX_URL_LEN];
    uint32_t scroll_y;
} kr_ipc_hist_entry;

typedef struct {
    uint8_t  base;
    uint8_t  mark_lo; /* codepoint - 0x0300 */
    uint16_t composed;
} kr_nfc_pair_t;

static const kr_nfc_pair_t KR_NFC_LATIN[] = {
    {65u, 0u, 0x00C0u}, {65u, 1u, 0x00C1u}, {65u, 2u, 0x00C2u}, {65u, 3u, 0x00C3u},
    {65u, 4u, 0x0100u}, {65u, 6u, 0x0102u}, {65u, 8u, 0x00C4u}, {65u, 10u, 0x00C5u},
    {67u, 1u, 0x0106u}, {67u, 2u, 0x0108u}, {67u, 7u, 0x010Au}, {67u, 12u, 0x010Cu},
    {67u, 39u, 0x00C7u}, {68u, 12u, 0x010Eu}, {69u, 0u, 0x00C8u}, {69u, 1u, 0x00C9u},
    {69u, 2u, 0x00CAu}, {69u, 4u, 0x0112u}, {69u, 6u, 0x0114u}, {69u, 7u, 0x0116u},
    {69u, 8u, 0x00CBu}, {69u, 12u, 0x011Au}, {71u, 2u, 0x011Cu}, {71u, 6u, 0x011Eu},
    {71u, 7u, 0x0120u}, {71u, 39u, 0x0122u}, {72u, 2u, 0x0124u}, {73u, 0u, 0x00CCu},
    {73u, 1u, 0x00CDu}, {73u, 2u, 0x00CEu}, {73u, 3u, 0x0128u}, {73u, 4u, 0x012Au},
    {73u, 6u, 0x012Cu}, {73u, 7u, 0x0130u}, {73u, 8u, 0x00CFu}, {74u, 2u, 0x0134u},
    {75u, 39u, 0x0136u}, {76u, 1u, 0x0139u}, {76u, 12u, 0x013Du}, {76u, 39u, 0x013Bu},
    {78u, 1u, 0x0143u}, {78u, 3u, 0x00D1u}, {78u, 12u, 0x0147u}, {78u, 39u, 0x0145u},
    {79u, 0u, 0x00D2u}, {79u, 1u, 0x00D3u}, {79u, 2u, 0x00D4u}, {79u, 3u, 0x00D5u},
    {79u, 4u, 0x014Cu}, {79u, 6u, 0x014Eu}, {79u, 8u, 0x00D6u}, {82u, 1u, 0x0154u},
    {82u, 12u, 0x0158u}, {82u, 39u, 0x0156u}, {83u, 1u, 0x015Au}, {83u, 2u, 0x015Cu},
    {83u, 12u, 0x0160u}, {83u, 39u, 0x015Eu}, {84u, 12u, 0x0164u}, {84u, 39u, 0x0162u},
    {85u, 0u, 0x00D9u}, {85u, 1u, 0x00DAu}, {85u, 2u, 0x00DBu}, {85u, 3u, 0x0168u},
    {85u, 4u, 0x016Au}, {85u, 6u, 0x016Cu}, {85u, 8u, 0x00DCu}, {85u, 10u, 0x016Eu},
    {87u, 2u, 0x0174u}, {89u, 1u, 0x00DDu}, {89u, 2u, 0x0176u}, {89u, 8u, 0x0178u},
    {90u, 1u, 0x0179u}, {90u, 7u, 0x017Bu}, {90u, 12u, 0x017Du}, {97u, 0u, 0x00E0u},
    {97u, 1u, 0x00E1u}, {97u, 2u, 0x00E2u}, {97u, 3u, 0x00E3u}, {97u, 4u, 0x0101u},
    {97u, 6u, 0x0103u}, {97u, 8u, 0x00E4u}, {97u, 10u, 0x00E5u}, {99u, 1u, 0x0107u},
    {99u, 2u, 0x0109u}, {99u, 7u, 0x010Bu}, {99u, 12u, 0x010Du}, {99u, 39u, 0x00E7u},
    {100u, 12u, 0x010Fu}, {101u, 0u, 0x00E8u}, {101u, 1u, 0x00E9u}, {101u, 2u, 0x00EAu},
    {101u, 4u, 0x0113u}, {101u, 6u, 0x0115u}, {101u, 7u, 0x0117u}, {101u, 8u, 0x00EBu},
    {101u, 12u, 0x011Bu}, {103u, 2u, 0x011Du}, {103u, 6u, 0x011Fu}, {103u, 7u, 0x0121u},
    {103u, 39u, 0x0123u}, {104u, 2u, 0x0125u}, {105u, 0u, 0x00ECu}, {105u, 1u, 0x00EDu},
    {105u, 2u, 0x00EEu}, {105u, 3u, 0x0129u}, {105u, 4u, 0x012Bu}, {105u, 6u, 0x012Du},
    {105u, 8u, 0x00EFu}, {106u, 2u, 0x0135u}, {107u, 39u, 0x0137u}, {108u, 1u, 0x013Au},
    {108u, 12u, 0x013Eu}, {108u, 39u, 0x013Cu}, {110u, 1u, 0x0144u}, {110u, 3u, 0x00F1u},
    {110u, 12u, 0x0148u}, {110u, 39u, 0x0146u}, {111u, 0u, 0x00F2u}, {111u, 1u, 0x00F3u},
    {111u, 2u, 0x00F4u}, {111u, 3u, 0x00F5u}, {111u, 4u, 0x014Du}, {111u, 6u, 0x014Fu},
    {111u, 8u, 0x00F6u}, {114u, 1u, 0x0155u}, {114u, 12u, 0x0159u}, {114u, 39u, 0x0157u},
    {115u, 1u, 0x015Bu}, {115u, 2u, 0x015Du}, {115u, 12u, 0x0161u}, {115u, 39u, 0x015Fu},
    {116u, 12u, 0x0165u}, {116u, 39u, 0x0163u}, {117u, 0u, 0x00F9u}, {117u, 1u, 0x00FAu},
    {117u, 2u, 0x00FBu}, {117u, 3u, 0x0169u}, {117u, 4u, 0x016Bu}, {117u, 6u, 0x016Du},
    {117u, 8u, 0x00FCu}, {117u, 10u, 0x016Fu}, {119u, 2u, 0x0175u}, {121u, 1u, 0x00FDu},
    {121u, 2u, 0x0177u}, {121u, 8u, 0x00FFu}, {122u, 1u, 0x017Au}, {122u, 7u, 0x017Cu},
    {122u, 12u, 0x017Eu}
};

typedef struct {
    uint32_t msg_type;
    uint32_t seq_id;
    uint32_t len;
    uint8_t *data;
} kr_defer_msg_t;

typedef struct {
    uint16_t adv[IPC_METRICS_SLOTS][IPC_METRICS_CP_COUNT];
    int      has_table;
    uint32_t peer_caps;
    uint32_t next_seq;
    int      has_pending_vp;
    uint32_t pending_vp_w;
    int      has_pending_scroll;
    uint32_t pending_scroll_y;
    int      has_pending_vis;
    uint8_t  pending_vis;
    uint32_t defer_count;
    kr_defer_msg_t defer[KR_DEFER_MAX];
} kr_metrics_t;

typedef struct {
    uint64_t hash;
    uint32_t text_off;
    uint16_t text_len;
    uint16_t font_size_px;
    uint8_t  slot;
    uint8_t  flags;
    uint8_t  used;
    uint8_t  pad;
    uint32_t width_q6;
} kr_meas_entry_t;

typedef struct {
    kr_meas_entry_t *entries;
    uint32_t cap;
    uint32_t count;
} kr_meas_cache_t;

typedef struct {
    ipc_measure_item_t items[IPC_MEASURE_MAX_ITEMS];
    uint8_t  text[IPC_MEASURE_MAX_TEXT];
    uint32_t req_off[IPC_MEASURE_MAX_ITEMS];
    uint32_t item_count;
    uint32_t text_used;
} kr_meas_batch_t;

static void metrics_init(kr_metrics_t *m, uint32_t peer_caps) {
    memset(m, 0, sizeof(*m));
    m->peer_caps = peer_caps;
    m->next_seq = 0x80000001u;
}

static void metrics_free(kr_metrics_t *m) {
    for (uint32_t i = 0; i < m->defer_count; i++) {
        free(m->defer[i].data);
        m->defer[i].data = NULL;
    }
    m->defer_count = 0u;
}

static void metrics_apply_init(kr_metrics_t *m, const uint8_t *pay, uint32_t pay_len) {
    if (pay_len < sizeof(ipc_metrics_table_hdr_t)) return;
    ipc_metrics_table_hdr_t th;
    memcpy(&th, pay, sizeof(th));
    size_t need = sizeof(th) +
                  (size_t)IPC_METRICS_SLOTS * (size_t)IPC_METRICS_CP_COUNT * sizeof(uint16_t);
    if (th.em_scale != IPC_METRICS_EM_SCALE ||
        th.cp_count != IPC_METRICS_CP_COUNT ||
        th.slots != IPC_METRICS_SLOTS ||
        pay_len < need) {
        return;
    }
    size_t off = sizeof(th);
    for (uint32_t sl = 0; sl < IPC_METRICS_SLOTS; sl++) {
        for (uint32_t idx = 0; idx < IPC_METRICS_CP_COUNT; idx++) {
            uint16_t v = 0u;
            memcpy(&v, pay + off, sizeof(v));
            m->adv[sl][idx] = v;
            off += sizeof(v);
        }
    }
    m->has_table = 1;
}

static uint32_t style_to_slot(const dl_style_t *st) {
    if (st->style_flags & DL_STYLE_FLAG_MONO) return 3u;
    if (st->style_flags & DL_STYLE_FLAG_BOLD) return 1u;
    if (st->style_flags & DL_STYLE_FLAG_ITALIC) return 2u;
    return 0u;
}

static int is_combining_mark(uint32_t cp) {
    return (cp >= 0x0300u && cp <= 0x036Fu) ||
           (cp >= 0x1AB0u && cp <= 0x1AFFu) ||
           (cp >= 0x1DC0u && cp <= 0x1DFFu) ||
           (cp >= 0x20D0u && cp <= 0x20FFu) ||
           (cp >= 0xFE20u && cp <= 0xFE2Fu);
}

static uint32_t kr_nfc_compose_latin(uint32_t base, uint32_t mark) {
    if (base < 0x41u || base > 0x7Au || mark < 0x0300u || mark > 0x0327u) return 0u;
    uint32_t ml = mark - 0x0300u;
    size_t lo = 0u, hi = sizeof(KR_NFC_LATIN) / sizeof(KR_NFC_LATIN[0]);
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        const kr_nfc_pair_t *e = &KR_NFC_LATIN[mid];
        if (e->base < base || (e->base == base && e->mark_lo < ml)) lo = mid + 1u;
        else if (e->base > base || e->mark_lo > ml) hi = mid;
        else return e->composed;
    }
    return 0u;
}

static uint32_t utf8_decode_one(const uint8_t *s, uint32_t len, uint32_t *pos) {
    uint32_t i = *pos;
    if (i >= len) return 0u;
    uint8_t b0 = s[i];
    if (b0 < 0x80u) {
        *pos = i + 1u;
        return b0;
    }
    if ((b0 & 0xE0u) == 0xC0u && i + 1u < len &&
        (s[i + 1u] & 0xC0u) == 0x80u) {
        uint32_t cp = ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)(s[i + 1u] & 0x3Fu);
        if (cp >= 0x80u) { *pos = i + 2u; return cp; }
    } else if ((b0 & 0xF0u) == 0xE0u && i + 2u < len &&
               (s[i + 1u] & 0xC0u) == 0x80u &&
               (s[i + 2u] & 0xC0u) == 0x80u) {
        uint32_t cp = ((uint32_t)(b0 & 0x0Fu) << 12) |
                      ((uint32_t)(s[i + 1u] & 0x3Fu) << 6) |
                      (uint32_t)(s[i + 2u] & 0x3Fu);
        if (cp >= 0x800u && !(cp >= 0xD800u && cp <= 0xDFFFu)) {
            *pos = i + 3u;
            return cp;
        }
    } else if ((b0 & 0xF8u) == 0xF0u && i + 3u < len &&
               (s[i + 1u] & 0xC0u) == 0x80u &&
               (s[i + 2u] & 0xC0u) == 0x80u &&
               (s[i + 3u] & 0xC0u) == 0x80u) {
        uint32_t cp = ((uint32_t)(b0 & 0x07u) << 18) |
                      ((uint32_t)(s[i + 1u] & 0x3Fu) << 12) |
                      ((uint32_t)(s[i + 2u] & 0x3Fu) << 6) |
                      (uint32_t)(s[i + 3u] & 0x3Fu);
        if (cp >= 0x10000u && cp <= 0x10FFFFu) {
            *pos = i + 4u;
            return cp;
        }
    }
    *pos = i + 1u;
    return 0xFFFDu;
}

static uint64_t meas_hash(const uint8_t *s, uint32_t len, uint8_t slot,
                          uint16_t px, uint8_t flags) {
    uint64_t h = 14695981039346656037ull;
    h ^= slot; h *= 1099511628211ull;
    h ^= flags; h *= 1099511628211ull;
    h ^= (uint8_t)(px & 0xFFu); h *= 1099511628211ull;
    h ^= (uint8_t)(px >> 8); h *= 1099511628211ull;
    for (uint32_t i = 0; i < len; i++) {
        h ^= s[i];
        h *= 1099511628211ull;
    }
    return h;
}

static void meas_cache_free(kr_meas_cache_t *c) {
    free(c->entries);
    c->entries = NULL;
    c->cap = 0u;
    c->count = 0u;
}

static int meas_cache_grow(kr_meas_cache_t *c) {
    uint32_t ncap = c->cap ? c->cap * 2u : 256u;
    if (ncap > KR_MEAS_CACHE_MAX) return -1;
    kr_meas_entry_t *ne = (kr_meas_entry_t *)calloc(ncap, sizeof(*ne));
    if (!ne) return -1;
    for (uint32_t i = 0; i < c->cap; i++) {
        if (!c->entries[i].used) continue;
        uint32_t idx = (uint32_t)(c->entries[i].hash & (uint64_t)(ncap - 1u));
        while (ne[idx].used) idx = (idx + 1u) & (ncap - 1u);
        ne[idx] = c->entries[i];
    }
    free(c->entries);
    c->entries = ne;
    c->cap = ncap;
    return 0;
}

static int meas_cache_find(const kr_meas_cache_t *c, const uint8_t *text_base,
                           uint32_t off, uint16_t len, uint8_t slot,
                           uint16_t px, uint8_t flags, uint32_t *out_q6) {
    if (!c || !c->entries || !c->cap) return 0;
    uint64_t h = meas_hash(text_base + off, len, slot, px, flags);
    uint32_t idx = (uint32_t)(h & (uint64_t)(c->cap - 1u));
    for (uint32_t step = 0; step < c->cap; step++) {
        const kr_meas_entry_t *e = &c->entries[idx];
        if (!e->used) return 0;
        if (e->hash == h && e->text_len == len && e->slot == slot &&
            e->font_size_px == px && e->flags == flags &&
            memcmp(text_base + e->text_off, text_base + off, len) == 0) {
            if (out_q6) *out_q6 = e->width_q6;
            return 1;
        }
        idx = (idx + 1u) & (c->cap - 1u);
    }
    return 0;
}

static void meas_cache_put(kr_meas_cache_t *c, const uint8_t *text_base,
                           uint32_t off, uint16_t len, uint8_t slot,
                           uint16_t px, uint8_t flags, uint32_t width_q6) {
    if (meas_cache_find(c, text_base, off, len, slot, px, flags, NULL)) return;
    if (!c->cap || (uint64_t)(c->count + 1u) * 10u >= (uint64_t)c->cap * 7u) {
        if (meas_cache_grow(c) != 0) return;
    }
    uint64_t h = meas_hash(text_base + off, len, slot, px, flags);
    uint32_t idx = (uint32_t)(h & (uint64_t)(c->cap - 1u));
    while (c->entries[idx].used) idx = (idx + 1u) & (c->cap - 1u);
    c->entries[idx].hash = h;
    c->entries[idx].text_off = off;
    c->entries[idx].text_len = len;
    c->entries[idx].font_size_px = px;
    c->entries[idx].slot = slot;
    c->entries[idx].flags = flags;
    c->entries[idx].used = 1u;
    c->entries[idx].pad = 0u;
    c->entries[idx].width_q6 = width_q6;
    c->count++;
}

static void metrics_defer_frame(kr_metrics_t *m, const ipc_frame_hdr_t *hdr,
                                const uint8_t *pay) {
    if (hdr->msg_type == IPC_MSG_METRICS_TABLE_INIT) {
        metrics_apply_init(m, pay, hdr->payload_len);
        return;
    }
    if (hdr->msg_type == IPC_MSG_SET_VIEWPORT && hdr->payload_len >= sizeof(ipc_viewport_t)) {
        ipc_viewport_t vp;
        memcpy(&vp, pay, sizeof(vp));
        m->has_pending_vp = 1;
        m->pending_vp_w = vp.width < 120u ? 120u : vp.width;
        return;
    }
    if (hdr->msg_type == IPC_MSG_SCROLL && hdr->payload_len >= sizeof(ipc_scroll_t)) {
        ipc_scroll_t sc;
        memcpy(&sc, pay, sizeof(sc));
        m->has_pending_scroll = 1;
        m->pending_scroll_y = sc.scroll_y;
        return;
    }
    if (hdr->msg_type == IPC_MSG_SET_VISIBLE && hdr->payload_len >= sizeof(ipc_set_visible_t)) {
        ipc_set_visible_t sv;
        memcpy(&sv, pay, sizeof(sv));
        m->has_pending_vis = 1;
        m->pending_vis = sv.visible ? 1u : 0u;
        return;
    }
    if (m->defer_count < KR_DEFER_MAX &&
        (hdr->msg_type == IPC_MSG_LOAD_URL || hdr->msg_type == IPC_MSG_GO_BACK ||
         hdr->msg_type == IPC_MSG_RELOAD || hdr->msg_type == IPC_MSG_CAPTURE_REQUEST)) {
        uint8_t *copy = NULL;
        if (hdr->payload_len > 0u) {
            copy = (uint8_t *)malloc(hdr->payload_len);
            if (!copy) return;
            memcpy(copy, pay, hdr->payload_len);
        }
        kr_defer_msg_t *d = &m->defer[m->defer_count++];
        d->msg_type = hdr->msg_type;
        d->seq_id = hdr->seq_id;
        d->len = hdr->payload_len;
        d->data = copy;
    }
}


static uint64_t align8_u64(uint64_t v) {
    return (v + 7ULL) & ~7ULL;
}

static int ipc_send_frame(int sock_fd, uint32_t msg_type, uint32_t seq_id,
                          const void *payload, uint32_t payload_len, int attach_fd) {
    if (payload_len > IPC_MAX_CTRL_PAYLOAD) return -1;

    ipc_frame_hdr_t hdr;
    hdr.msg_type = msg_type;
    hdr.payload_len = payload_len;
    hdr.seq_id = seq_id;
    hdr.flags = (attach_fd >= 0) ? IPC_FRAME_FLAG_HAS_FD : 0u;

    const uint8_t *hp = (const uint8_t *)&hdr;
    size_t hrem = sizeof(hdr);
    const uint8_t *pp = (const uint8_t *)payload;
    size_t prem = payload_len;

    union {
        char buf[CMSG_SPACE(sizeof(int))];
        struct cmsghdr align;
    } cmsg_u;
    int fd_sent = 0;

    while (hrem > 0 || prem > 0) {
        struct iovec iov[2];
        int iovcnt = 0;
        if (hrem > 0) {
            iov[iovcnt].iov_base = (void *)hp;
            iov[iovcnt].iov_len = hrem;
            iovcnt++;
        }
        if (prem > 0) {
            iov[iovcnt].iov_base = (void *)pp;
            iov[iovcnt].iov_len = prem;
            iovcnt++;
        }

        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = iov;
        msg.msg_iovlen = (size_t)iovcnt;

        if (!fd_sent && attach_fd >= 0) {
            memset(&cmsg_u, 0, sizeof(cmsg_u));
            msg.msg_control = cmsg_u.buf;
            msg.msg_controllen = sizeof(cmsg_u.buf);
            struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type = SCM_RIGHTS;
            cmsg->cmsg_len = CMSG_LEN(sizeof(int));
            memcpy(CMSG_DATA(cmsg), &attach_fd, sizeof(int));
        }

        ssize_t n = sendmsg(sock_fd, &msg, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        fd_sent = 1;
        size_t left = (size_t)n;
        if (hrem > 0) {
            size_t step = left < hrem ? left : hrem;
            hp += step;
            hrem -= step;
            left -= step;
        }
        if (left > 0 && prem > 0) {
            size_t step = left < prem ? left : prem;
            pp += step;
            prem -= step;
        }
    }
    return 0;
}

static int ipc_send_str(int sock_fd, uint32_t msg_type, uint32_t seq_id,
                        const char *s, size_t len) {
    if (len > IPC_MAX_CTRL_PAYLOAD) len = IPC_MAX_CTRL_PAYLOAD;
    return ipc_send_frame(sock_fd, msg_type, seq_id, s, (uint32_t)len, -1);
}

static int recv_chunk(int sock_fd, uint8_t *buf, size_t len, int *got_fd) {
    size_t got = 0;
    union {
        char buf[CMSG_SPACE(sizeof(int) * 2)];
        struct cmsghdr align;
    } cmsg_u;

    while (got < len) {
        struct iovec iov;
        iov.iov_base = buf + got;
        iov.iov_len = len - got;

        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        memset(&cmsg_u, 0, sizeof(cmsg_u));
        msg.msg_control = cmsg_u.buf;
        msg.msg_controllen = sizeof(cmsg_u.buf);

        ssize_t n = recvmsg(sock_fd, &msg, MSG_CMSG_CLOEXEC);
        if (n == 0) return (got == 0) ? 0 : -1;
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }

        for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS &&
                cmsg->cmsg_len >= CMSG_LEN(0)) {
                size_t data_bytes = (size_t)cmsg->cmsg_len - CMSG_LEN(0);
                size_t nfds = data_bytes / sizeof(int);
                const unsigned char *p = CMSG_DATA(cmsg);
                for (size_t i = 0; i < nfds; i++) {
                    int rfd = -1;
                    memcpy(&rfd, p + i * sizeof(int), sizeof(int));
                    if (got_fd && *got_fd < 0) {
                        *got_fd = rfd;
                    } else if (rfd >= 0) {
                        close(rfd);
                    }
                }
            }
        }

        got += (size_t)n;
    }
    return 1;
}

static int ipc_recv_frame(int sock_fd, ipc_frame_hdr_t *hdr, uint8_t *payload_buf,
                          size_t buf_cap, int *got_fd) {
    if (got_fd) *got_fd = -1;
    int r = recv_chunk(sock_fd, (uint8_t *)hdr, sizeof(*hdr), got_fd);
    if (r <= 0) return r;
    if (hdr->payload_len > IPC_MAX_CTRL_PAYLOAD || hdr->payload_len > buf_cap) {
        if (got_fd && *got_fd >= 0) {
            close(*got_fd);
            *got_fd = -1;
        }
        return -1;
    }
    if (hdr->payload_len > 0) {
        r = recv_chunk(sock_fd, payload_buf, hdr->payload_len, got_fd);
        if (r <= 0) {
            if (got_fd && *got_fd >= 0) {
                close(*got_fd);
                *got_fd = -1;
            }
            return -1;
        }
    }
    return 1;
}

static uint32_t kr_doc_text_span(const kr_doc *doc) {
    uint32_t max_end = 0;
    const kr_block *blks = kr_doc_blocks(doc);
    for (uint32_t i = 0; i < doc->block_count; i++) {
        uint64_t end = (uint64_t)blks[i].text_off + (uint64_t)blks[i].text_len;
        if (end <= KR_DOC_TEXT_CAP && end > max_end) max_end = (uint32_t)end;
    }
    return max_end;
}

static uint32_t kr_doc_urls_span(const kr_doc *doc) {
    uint32_t max_end = 0;
    const kr_link *links = kr_doc_links(doc);
    for (uint32_t i = 0; i < doc->link_count; i++) {
        uint64_t end = (uint64_t)links[i].url_off + (uint64_t)links[i].url_len;
        if (end <= KR_DOC_URLS_CAP && end > max_end) max_end = (uint32_t)end;
    }
    return max_end;
}

static uint32_t select_style_id(const kr_block *b) {
    switch (b->kind) {
        case KR_KIND_H1: return 5u;
        case KR_KIND_H2: return 6u;
        case KR_KIND_H3: return 7u;
        case KR_KIND_H4:
        case KR_KIND_H5:
        case KR_KIND_H6: return 8u;
        case KR_KIND_PRE: return 3u;
        case KR_KIND_QUOTE: return 9u;
        case KR_KIND_FIGCAPTION:
        case KR_KIND_IMG: return 10u;
        default: break;
    }
    if (b->flags & KR_BLK_MONO) return 3u;
    if (b->link_id != KR_NO_LINK) return 4u;
    if (b->flags & KR_BLK_BOLD) return 1u;
    if (b->flags & KR_BLK_ITALIC) return 2u;
    return 0u;
}

static uint32_t approx_char_px(uint32_t font_px, int is_mono) {
    uint32_t w = is_mono ? (font_px * 60u + 50u) / 100u : (font_px * 52u + 50u) / 100u;
    return w < 5u ? 5u : w;
}


static int is_block_break_kind(uint8_t kind) {
    switch (kind) {
        case KR_KIND_H1:
        case KR_KIND_H2:
        case KR_KIND_H3:
        case KR_KIND_H4:
        case KR_KIND_H5:
        case KR_KIND_H6:
        case KR_KIND_P:
        case KR_KIND_LI:
        case KR_KIND_PRE:
        case KR_KIND_QUOTE:
        case KR_KIND_HR:
        case KR_KIND_BR:
        case KR_KIND_IMG:
        case KR_KIND_TABLE_ROW:
        case KR_KIND_DT:
        case KR_KIND_DD:
        case KR_KIND_FIGCAPTION:
            return 1;
        default:
            return 0;
    }
}

typedef struct {
    int32_t          vp_w;
    int32_t          margin_x;
    int32_t          cur_x;
    int32_t          cur_y;
    int32_t          line_h;
    int              line_has_text;
    uint32_t         cmds_count;
    uint32_t         hits_count;
    dl_cmd_t        *cmds;
    dl_hit_region_t *hits;
} dl_layout_ctx_t;

static void emit_fill_rect(dl_layout_ctx_t *ctx, int32_t x, int32_t y,
                           int32_t w, int32_t h, uint32_t argb) {
    if (ctx->cmds) {
        dl_cmd_t *c = &ctx->cmds[ctx->cmds_count];
        memset(c, 0, sizeof(*c));
        c->cmd_type = DL_CMD_FILL_RECT;
        c->data.rect_cmd.rect.x = x;
        c->data.rect_cmd.rect.y = y;
        c->data.rect_cmd.rect.w = w;
        c->data.rect_cmd.rect.h = h;
        c->data.rect_cmd.argb = argb;
        c->data.rect_cmd.line_width = 0u;
    }
    ctx->cmds_count++;
}

static void emit_lang_hint(dl_layout_ctx_t *ctx, uint32_t off, uint32_t len) {
    if (ctx->cmds) {
        dl_cmd_t *c = &ctx->cmds[ctx->cmds_count];
        memset(c, 0, sizeof(*c));
        c->cmd_type = DL_CMD_LANG_HINT;
        c->data.lang.lang_utf8_offset = off;
        c->data.lang.lang_utf8_len = len;
    }
    ctx->cmds_count++;
}

static void emit_draw_asset(dl_layout_ctx_t *ctx, int32_t x, int32_t y,
                            int32_t w, int32_t h, uint32_t asset_id,
                            uint32_t link_id, uint32_t link_count) {
    if (w <= 0 || h <= 0 || asset_id == DL_NO_ASSET) return;
    if (ctx->cmds) {
        dl_cmd_t *c = &ctx->cmds[ctx->cmds_count];
        memset(c, 0, sizeof(*c));
        c->cmd_type = DL_CMD_DRAW_ASSET;
        c->data.asset.rect.x = x;
        c->data.asset.rect.y = y;
        c->data.asset.rect.w = w;
        c->data.asset.rect.h = h;
        c->data.asset.asset_id = asset_id;
        c->data.asset.flags = 0u;
    }
    ctx->cmds_count++;

    if (link_id < link_count) {
        if (ctx->hits) {
            dl_hit_region_t *hr = &ctx->hits[ctx->hits_count];
            hr->rect.x = x;
            hr->rect.y = y;
            hr->rect.w = w;
            hr->rect.h = h;
            hr->link_id = link_id;
        }
        ctx->hits_count++;
    }
}

static void emit_text_slice(dl_layout_ctx_t *ctx, uint32_t off, uint32_t len,
                            uint32_t style_id, int32_t x, int32_t y,
                            uint32_t width_px, int32_t lh, uint32_t text_flags,
                            uint32_t link_id, uint32_t link_count) {
    if (len == 0) return;
    if (ctx->cmds) {
        dl_cmd_t *c = &ctx->cmds[ctx->cmds_count];
        memset(c, 0, sizeof(*c));
        c->cmd_type = DL_CMD_DRAW_TEXT;
        c->data.text.utf8_offset = off;
        c->data.text.utf8_len = len;
        c->data.text.style_id = style_id;
        c->data.text.x = x;
        c->data.text.y = y;
        c->data.text.width = width_px;
        c->data.text.flags = text_flags;
    }
    ctx->cmds_count++;

    if (link_id < link_count) {
        if (ctx->hits) {
            dl_hit_region_t *h = &ctx->hits[ctx->hits_count];
            h->rect.x = x;
            h->rect.y = y;
            h->rect.w = (int32_t)width_px;
            h->rect.h = lh;
            h->link_id = link_id;
        }
        ctx->hits_count++;
    }
}

static int is_ws_byte(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static uint32_t q6_to_px(uint64_t q6) {
    if (q6 > (uint64_t)UINT32_MAX - 32u) return UINT32_MAX >> 6;
    return (uint32_t)((q6 + 32u) / 64u);
}

static int table_adv_q6(const kr_metrics_t *m, uint32_t slot, uint32_t font_px,
                        uint32_t cp, uint32_t *out_q6) {
    if (!m || !m->has_table) return 0;
    if (slot >= IPC_METRICS_SLOTS) slot = 0u;
    if (cp == 0x00ADu) {
        *out_q6 = 0u;
        return 1;
    }
    int idx = ipc_metrics_cp_to_idx(cp);
    if (idx < 0) return 0;
    uint16_t em_adv = m->adv[slot][idx];
    if (em_adv == IPC_METRICS_MISSING) return 0;
    uint32_t px = font_px < 8u ? 8u : font_px;
    *out_q6 = (uint32_t)(((uint64_t)em_adv * (uint64_t)px + 8u) / 16u);
    return 1;
}

static uint32_t space_adv_q6(const kr_metrics_t *m, uint32_t slot, uint32_t font_px) {
    uint32_t adv = 0u;
    if (table_adv_q6(m, slot, font_px, 0x20u, &adv)) return adv;
    return approx_char_px(font_px, slot == 3u) * 64u;
}

static uint32_t decode_cluster_cp(const uint8_t *s, uint32_t len, uint32_t *pos,
                                  int *out_composed_tail) {
    uint32_t cp = utf8_decode_one(s, len, pos);
    if (out_composed_tail) *out_composed_tail = 0;
    if (cp >= 0x41u && cp <= 0x7Au && *pos < len) {
        uint32_t peek = *pos;
        uint32_t next_cp = utf8_decode_one(s, len, &peek);
        uint32_t comp = kr_nfc_compose_latin(cp, next_cp);
        if (comp != 0u) {
            *pos = peek;
            if (out_composed_tail) *out_composed_tail = 1;
            return comp;
        }
    }
    return cp;
}

static int try_measure_table_q6(const kr_metrics_t *m, const uint8_t *s, uint32_t len,
                                uint32_t slot, uint32_t font_px, uint8_t flags,
                                uint64_t *out_q6) {
    if (!m || !m->has_table || (flags & IPC_MEASURE_FLAG_RTL)) return 0;
    uint32_t sp_q6 = space_adv_q6(m, slot, font_px);
    uint64_t sum = 0u;
    uint32_t pos = 0u;
    while (pos < len) {
        uint32_t cp = decode_cluster_cp(s, len, &pos, NULL);
        if (cp == '\r' || cp == '\n' || cp == 0xFEFFu) continue;
        if (cp == '\t') {
            sum += (uint64_t)sp_q6 * 4u;
            continue;
        }
        uint32_t adv = 0u;
        if (!table_adv_q6(m, slot, font_px, cp, &adv)) return 0;
        sum += adv;
    }
    if (out_q6) *out_q6 = sum;
    return 1;
}

static uint64_t measure_fallback_q6(const kr_metrics_t *m, const uint8_t *s, uint32_t len,
                                    uint32_t slot, uint32_t font_px) {
    uint32_t sp_q6 = space_adv_q6(m, slot, font_px);
    uint32_t fb_q6 = approx_char_px(font_px, slot == 3u) * 64u;
    uint64_t sum = 0u;
    uint32_t pos = 0u;
    while (pos < len) {
        uint32_t cp = decode_cluster_cp(s, len, &pos, NULL);
        if (cp == '\r' || cp == '\n' || cp == 0xFEFFu) continue;
        if (cp == '\t') {
            sum += (uint64_t)sp_q6 * 4u;
            continue;
        }
        if (is_combining_mark(cp)) continue;
        uint32_t adv = 0u;
        if (table_adv_q6(m, slot, font_px, cp, &adv)) sum += adv;
        else sum += fb_q6;
    }
    return sum;
}

static uint64_t measure_slice_q6(const kr_metrics_t *m, const kr_meas_cache_t *cache,
                                 const uint8_t *text_base, uint32_t off, uint32_t len,
                                 uint32_t slot, uint32_t font_px, uint8_t flags) {
    if (len == 0u) return 0u;
    uint64_t tq6 = 0u;
    if (try_measure_table_q6(m, text_base + off, len, slot, font_px, flags, &tq6)) {
        return tq6;
    }
    uint32_t cq6 = 0u;
    if (len <= IPC_MEASURE_MAX_TEXT &&
        meas_cache_find(cache, text_base, off, (uint16_t)len,
                        (uint8_t)slot, (uint16_t)font_px, flags, &cq6)) {
        return cq6;
    }
    return measure_fallback_q6(m, text_base + off, len, slot, font_px);
}

static int meas_batch_flush(int sock_fd, kr_metrics_t *m, kr_meas_batch_t *b,
                            kr_meas_cache_t *cache, const uint8_t *text_base) {
    if (b->item_count == 0u) return 0;
    if (sock_fd < 0 || !(m->peer_caps & IPC_CAP_MEASURE_TEXT_BATCH)) {
        b->item_count = 0u;
        b->text_used = 0u;
        return 0;
    }

    uint8_t req[sizeof(ipc_measure_req_hdr_t) +
                IPC_MEASURE_MAX_ITEMS * sizeof(ipc_measure_item_t) +
                IPC_MEASURE_MAX_TEXT];
    ipc_measure_req_hdr_t rh;
    rh.item_count = b->item_count;
    rh.total_text_bytes = b->text_used;
    size_t roff = 0u;
    memcpy(req + roff, &rh, sizeof(rh)); roff += sizeof(rh);
    size_t items_sz = (size_t)b->item_count * sizeof(ipc_measure_item_t);
    memcpy(req + roff, b->items, items_sz); roff += items_sz;
    if (b->text_used > 0u) {
        memcpy(req + roff, b->text, b->text_used);
        roff += b->text_used;
    }

    uint32_t seq = m->next_seq++;
    if (m->next_seq < 0x80000000u) m->next_seq = 0x80000001u;
    if (ipc_send_frame(sock_fd, IPC_MSG_MEASURE_TEXT, seq, req, (uint32_t)roff, -1) != 0) {
        b->item_count = 0u;
        b->text_used = 0u;
        return -1;
    }

    uint8_t resp[IPC_MAX_CTRL_PAYLOAD + 1u];
    ipc_frame_hdr_t hdr;
    int got_fd = -1;
    for (;;) {
        int r = ipc_recv_frame(sock_fd, &hdr, resp, IPC_MAX_CTRL_PAYLOAD, &got_fd);
        if (got_fd >= 0) { close(got_fd); got_fd = -1; }
        if (r <= 0) {
            b->item_count = 0u;
            b->text_used = 0u;
            return -1;
        }
        if (hdr.msg_type == IPC_MSG_MEASURE_TEXT && hdr.seq_id == seq) {
            if (hdr.payload_len >= sizeof(ipc_measure_resp_hdr_t)) {
                ipc_measure_resp_hdr_t oh;
                memcpy(&oh, resp, sizeof(oh));
                size_t need = sizeof(oh) + (size_t)b->item_count * sizeof(uint32_t);
                if (oh.item_count == b->item_count && hdr.payload_len >= need) {
                    const uint8_t *wp = resp + sizeof(oh);
                    for (uint32_t i = 0; i < b->item_count; i++) {
                        uint32_t wq6 = 0u;
                        memcpy(&wq6, wp + (size_t)i * sizeof(uint32_t), sizeof(uint32_t));
                        const ipc_measure_item_t *it = &b->items[i];
                        meas_cache_put(cache, text_base, b->req_off[i], it->text_len,
                                       it->style_slot, it->font_size_px, it->flags, wq6);
                    }
                }
            }
            break;
        }
        metrics_defer_frame(m, &hdr, resp);
    }

    b->item_count = 0u;
    b->text_used = 0u;
    return 0;
}

static int meas_batch_enqueue(int sock_fd, kr_metrics_t *m, kr_meas_batch_t *b,
                              kr_meas_cache_t *cache, const uint8_t *text_base,
                              uint32_t off, uint32_t len, uint32_t slot,
                              uint32_t font_px, uint8_t flags) {
    if (len == 0u || len > IPC_MEASURE_MAX_TEXT) return 0;
    if (try_measure_table_q6(m, text_base + off, len, slot, font_px, flags, NULL)) return 0;
    if (meas_cache_find(cache, text_base, off, (uint16_t)len,
                        (uint8_t)slot, (uint16_t)font_px, flags, NULL)) {
        return 0;
    }
    if (b->item_count >= IPC_MEASURE_MAX_ITEMS ||
        b->text_used + len > IPC_MEASURE_MAX_TEXT) {
        if (meas_batch_flush(sock_fd, m, b, cache, text_base) != 0) return -1;
    }
    for (uint32_t i = 0; i < b->item_count; i++) {
        const ipc_measure_item_t *it = &b->items[i];
        if (it->text_len == len && it->style_slot == slot &&
            it->font_size_px == font_px && it->flags == flags &&
            memcmp(text_base + b->req_off[i], text_base + off, len) == 0) {
            return 0;
        }
    }
    uint32_t idx = b->item_count++;
    ipc_measure_item_t *it = &b->items[idx];
    it->text_off = b->text_used;
    it->text_len = (uint16_t)len;
    it->style_slot = (uint8_t)slot;
    it->flags = flags;
    it->font_size_px = (uint16_t)font_px;
    it->reserved = 0u;
    b->req_off[idx] = off;
    memcpy(b->text + b->text_used, text_base + off, len);
    b->text_used += len;
    return 0;
}

static int premeasure_doc(int sock_fd, kr_metrics_t *m, const kr_doc *doc,
                          const uint8_t *text_base, uint32_t text_used,
                          const kr_ipc_asset_t *assets, kr_meas_cache_t *cache) {
    if (sock_fd < 0 || !(m->peer_caps & IPC_CAP_MEASURE_TEXT_BATCH) || !text_base) {
        return 0;
    }
    kr_meas_batch_t batch;
    batch.item_count = 0u;
    batch.text_used = 0u;

    const kr_block *blks = kr_doc_blocks(doc);
    for (uint32_t i = 0; i < doc->block_count; i++) {
        const kr_block *b = &blks[i];
        if (b->kind == KR_KIND_IMG && assets &&
            b->level >= 1u && b->level <= KR_MAX_DOC_IMGS &&
            assets[b->level - 1u].ready &&
            assets[b->level - 1u].w > 0u && assets[b->level - 1u].h > 0u) {
            continue;
        }
        if (b->text_len == 0u ||
            (uint64_t)b->text_off + (uint64_t)b->text_len > (uint64_t)text_used) {
            continue;
        }
        uint32_t style_id = select_style_id(b);
        const dl_style_t *st = &KR_STYLES[style_id];
        uint32_t slot = style_to_slot(st);
        uint8_t mflags = (b->flags & KR_BLK_RTL) ? IPC_MEASURE_FLAG_RTL : 0u;
        int is_pre = ((b->flags & KR_BLK_PREWRAP) != 0) || b->kind == KR_KIND_PRE;
        const uint8_t *s = text_base + b->text_off;
        uint32_t pos = 0u;
        if (is_pre) {
            while (pos < b->text_len) {
                uint32_t ls = pos;
                while (pos < b->text_len && s[pos] != '\n') pos++;
                if (pos > ls &&
                    meas_batch_enqueue(sock_fd, m, &batch, cache, text_base,
                                       b->text_off + ls, pos - ls,
                                       slot, st->font_size_px, mflags) != 0) {
                    return -1;
                }
                if (pos < b->text_len && s[pos] == '\n') pos++;
            }
        } else {
            while (pos < b->text_len) {
                while (pos < b->text_len && is_ws_byte(s[pos])) pos++;
                uint32_t ts = pos;
                while (pos < b->text_len && !is_ws_byte(s[pos])) pos++;
                if (pos > ts &&
                    meas_batch_enqueue(sock_fd, m, &batch, cache, text_base,
                                       b->text_off + ts, pos - ts,
                                       slot, st->font_size_px, mflags) != 0) {
                    return -1;
                }
            }
        }
    }
    return meas_batch_flush(sock_fd, m, &batch, cache, text_base);
}

static void run_layout_pass(const kr_doc *doc, const uint8_t *text_base,
                            uint32_t text_used, uint32_t lang_off,
                            uint32_t lang_len, int32_t vp_w,
                            const kr_ipc_asset_t *assets,
                            const kr_metrics_t *metrics,
                            const kr_meas_cache_t *cache,
                            dl_layout_ctx_t *ctx) {
    dl_cmd_t *saved_cmds = ctx->cmds;
    dl_hit_region_t *saved_hits = ctx->hits;
    memset(ctx, 0, sizeof(*ctx));
    ctx->cmds = saved_cmds;
    ctx->hits = saved_hits;

    ctx->vp_w = vp_w < 120 ? 120 : vp_w;
    ctx->margin_x = 16;
    ctx->cur_x = ctx->margin_x;
    ctx->cur_y = 16;
    ctx->line_h = 22;

    if (lang_len > 0) emit_lang_hint(ctx, lang_off, lang_len);

    const kr_block *blks = kr_doc_blocks(doc);
    for (uint32_t i = 0; i < doc->block_count; i++) {
        const kr_block *b = &blks[i];
        uint32_t style_id = select_style_id(b);
        const dl_style_t *st = &KR_STYLES[style_id];
        uint32_t slot = style_to_slot(st);
        uint8_t mflags = (b->flags & KR_BLK_RTL) ? IPC_MEASURE_FLAG_RTL : 0u;
        int32_t lh = (int32_t)(st->font_size_px + (st->font_size_px / 3u) + 2u);
        uint32_t ch_px = approx_char_px(st->font_size_px, slot == 3u);
        uint32_t sp_q6 = space_adv_q6(metrics, slot, st->font_size_px);

        int32_t indent = 0;
        if (b->kind == KR_KIND_LI) indent = 20;
        else if (b->kind == KR_KIND_QUOTE || b->kind == KR_KIND_PRE) indent = 24;
        else if (b->kind == KR_KIND_DD) indent = 20;

        int new_line = ((b->flags & KR_BLK_NEW_PARA) != 0) || is_block_break_kind(b->kind);
        if (new_line) {
            if (ctx->line_has_text) {
                ctx->cur_y += ctx->line_h;
                ctx->line_has_text = 0;
            }
            if (b->kind >= KR_KIND_H1 && b->kind <= KR_KIND_H6) {
                if (i > 0) ctx->cur_y += 10;
            } else if ((b->flags & KR_BLK_NEW_PARA) != 0 && i > 0) {
                ctx->cur_y += 6;
            }
            ctx->cur_x = ctx->margin_x + indent;
            ctx->line_h = lh;
        } else if (lh > ctx->line_h) {
            ctx->line_h = lh;
        }

        if (b->kind == KR_KIND_BR) {
            ctx->cur_y += ctx->line_h;
            ctx->cur_x = ctx->margin_x;
            ctx->line_has_text = 0;
            continue;
        }
        if (b->kind == KR_KIND_HR) {
            emit_fill_rect(ctx, ctx->margin_x, ctx->cur_y + 6,
                           ctx->vp_w - 2 * ctx->margin_x, 1, 0xFFCBD5E1u);
            ctx->cur_y += 14;
            ctx->cur_x = ctx->margin_x;
            ctx->line_has_text = 0;
            continue;
        }
        if (b->kind == KR_KIND_IMG) {
            if (assets && b->level >= 1u && b->level <= KR_MAX_DOC_IMGS) {
                const kr_ipc_asset_t *am = &assets[b->level - 1u];
                if (am->ready && am->w > 0u && am->h > 0u) {
                    int32_t max_w = ctx->vp_w - 2 * ctx->margin_x;
                    if (max_w < 32) max_w = 32;
                    uint32_t dw = am->w, dh = am->h;
                    if (dw > (uint32_t)max_w) {
                        dh = (uint32_t)(((uint64_t)dh * (uint64_t)max_w + dw / 2u) / dw);
                        dw = (uint32_t)max_w;
                        if (dh == 0u) dh = 1u;
                    }
                    emit_draw_asset(ctx, ctx->margin_x, ctx->cur_y + 4,
                                    (int32_t)dw, (int32_t)dh, am->asset_id,
                                    b->link_id, doc->link_count);
                    ctx->cur_y += (int32_t)dh + 10;
                    ctx->cur_x = ctx->margin_x;
                    ctx->line_has_text = 0;
                    continue;
                }
            }
        }

        if (b->text_len == 0 || !text_base) continue;
        if ((uint64_t)b->text_off + (uint64_t)b->text_len > (uint64_t)text_used) continue;

        uint32_t text_flags = 0u;
        if (b->flags & KR_BLK_RTL) text_flags |= DL_TEXT_FLAG_RTL;
        if ((b->flags & KR_BLK_PREWRAP) || b->kind == KR_KIND_PRE) {
            text_flags |= DL_TEXT_FLAG_PREWRAP;
        }

        const uint8_t *s = text_base + b->text_off;
        uint32_t pos = 0;
        int32_t max_x = ctx->vp_w - ctx->margin_x;

        if (text_flags & DL_TEXT_FLAG_PREWRAP) {
            while (pos < b->text_len) {
                uint32_t line_start = pos;
                while (pos < b->text_len && s[pos] != '\n') pos++;
                uint32_t slen = pos - line_start;
                if (slen > 0) {
                    uint64_t wq6 = measure_slice_q6(metrics, cache, text_base,
                                                    b->text_off + line_start, slen,
                                                    slot, st->font_size_px, mflags);
                    uint32_t wpx = q6_to_px(wq6);
                    if (b->kind == KR_KIND_PRE) {
                        emit_fill_rect(ctx, ctx->margin_x + indent - 6, ctx->cur_y,
                                       ctx->vp_w - 2 * ctx->margin_x - indent + 12,
                                       lh, st->bg_argb);
                    }
                    emit_text_slice(ctx, b->text_off + line_start, slen, style_id,
                                    ctx->margin_x + indent, ctx->cur_y, wpx, lh,
                                    text_flags, b->link_id, doc->link_count);
                }
                ctx->cur_y += lh;
                ctx->cur_x = ctx->margin_x + indent;
                ctx->line_has_text = 0;
                if (pos < b->text_len && s[pos] == '\n') pos++;
            }
            continue;
        }

        while (pos < b->text_len) {
            if (!ctx->line_has_text) {
                while (pos < b->text_len && s[pos] == ' ') pos++;
                if (pos >= b->text_len) break;
            }

            int32_t avail_px = max_x - ctx->cur_x;
            if (avail_px < (int32_t)ch_px * 4 && ctx->line_has_text) {
                ctx->cur_y += ctx->line_h;
                ctx->cur_x = ctx->margin_x + indent;
                ctx->line_h = lh;
                ctx->line_has_text = 0;
                continue;
            }
            if (avail_px < (int32_t)ch_px) avail_px = (int32_t)ch_px;
            uint64_t avail_q6 = (uint64_t)avail_px * 64u;

            uint32_t seg_start = pos;
            uint32_t seg_end = pos;
            uint64_t seg_q6 = 0u;
            uint32_t last_word_end = pos;
            uint64_t last_word_q6 = 0u;
            int force_wrap = 0;

            while (pos < b->text_len) {
                if (s[pos] == '\n') {
                    pos++;
                    force_wrap = 1;
                    break;
                }
                if (is_ws_byte(s[pos])) {
                    uint64_t ws_q6 = 0u;
                    while (pos < b->text_len && s[pos] != '\n' && is_ws_byte(s[pos])) {
                        if (s[pos] == '\t') ws_q6 += (uint64_t)sp_q6 * 4u;
                        else if (s[pos] == ' ') ws_q6 += (uint64_t)sp_q6;
                        pos++;
                    }
                    if (seg_q6 + ws_q6 > avail_q6 && seg_end > seg_start) {
                        force_wrap = 1;
                        break;
                    }
                    seg_q6 += ws_q6;
                    seg_end = pos;
                    continue;
                }

                uint32_t tok_start = pos;
                while (pos < b->text_len && !is_ws_byte(s[pos])) pos++;
                uint32_t tok_len = pos - tok_start;
                uint64_t tok_q6 = measure_slice_q6(metrics, cache, text_base,
                                                   b->text_off + tok_start, tok_len,
                                                   slot, st->font_size_px, mflags);
                if (seg_q6 + tok_q6 <= avail_q6) {
                    seg_q6 += tok_q6;
                    seg_end = pos;
                    last_word_end = pos;
                    last_word_q6 = seg_q6;
                    continue;
                }
                if (seg_end > seg_start || ctx->line_has_text) {
                    pos = tok_start;
                    force_wrap = 1;
                    break;
                }
                /* Tek kelime satir genisliginden uzun: kume (cluster) sinirindan bol */
                uint32_t cp_pos = tok_start;
                uint64_t fb_q6 = (uint64_t)ch_px * 64u;
                while (cp_pos < pos) {
                    uint32_t prev = cp_pos;
                    uint32_t cp = decode_cluster_cp(s, pos, &cp_pos, NULL);
                    while (cp_pos < pos) {
                        uint32_t p2 = cp_pos;
                        uint32_t nc = utf8_decode_one(s, pos, &p2);
                        if (!is_combining_mark(nc)) break;
                        cp_pos = p2;
                    }
                    uint32_t add = 0u;
                    if (cp == 0xFEFFu) add = 0u;
                    else if (!table_adv_q6(metrics, slot, st->font_size_px, cp, &add))
                        add = (uint32_t)fb_q6;
                    if (seg_q6 + add > avail_q6 && seg_end > seg_start) {
                        pos = prev;
                        force_wrap = 1;
                        break;
                    }
                    seg_q6 += add;
                    seg_end = cp_pos;
                    last_word_end = cp_pos;
                    last_word_q6 = seg_q6;
                }
                if (force_wrap) break;
            }

            if (force_wrap && last_word_end > seg_start) {
                seg_end = last_word_end;
                seg_q6 = last_word_q6;
            }
            uint32_t slen = seg_end - seg_start;
            if (slen > 0 && last_word_end > seg_start) {
                uint32_t wpx = q6_to_px(seg_q6);
                if (b->kind == KR_KIND_QUOTE) {
                    emit_fill_rect(ctx, ctx->margin_x + 8, ctx->cur_y,
                                   3, lh, 0xFF94A3B8u);
                }
                emit_text_slice(ctx, b->text_off + seg_start, slen, style_id,
                                ctx->cur_x, ctx->cur_y, wpx, lh,
                                text_flags, b->link_id, doc->link_count);
                ctx->cur_x += (int32_t)wpx;
                ctx->line_has_text = 1;
            }
            if (force_wrap || pos < b->text_len) {
                ctx->cur_y += ctx->line_h;
                ctx->cur_x = ctx->margin_x + indent;
                ctx->line_h = lh;
                ctx->line_has_text = 0;
            }
        }
    }

    if (ctx->line_has_text) {
        ctx->cur_y += ctx->line_h;
        ctx->line_has_text = 0;
    }
    ctx->cur_y += 16;
}

static int build_dl_memfd(int sock_fd, kr_metrics_t *metrics,
                          kr_meas_cache_t *mcache,
                          const kr_doc *doc, uint32_t vp_w, int is_static_y1,
                          const kr_ipc_asset_t *assets,
                          uint32_t *out_byte_len) {
    uint32_t text_used = kr_doc_text_span(doc);
    uint32_t urls_used = kr_doc_urls_span(doc);
    uint32_t lang_len = (uint32_t)strnlen(doc->lang, sizeof(doc->lang));
    const uint8_t *text_base = (const uint8_t *)doc->text.base;
    const uint8_t *urls_base = (const uint8_t *)doc->urls.base;

    if (premeasure_doc(sock_fd, metrics, doc, text_base, text_used, assets, mcache) != 0) {
        return -1;
    }

    dl_layout_ctx_t pass1;
    memset(&pass1, 0, sizeof(pass1));
    run_layout_pass(doc, text_base, text_used, text_used, lang_len, (int32_t)vp_w,
                    assets, metrics, mcache, &pass1);

    uint64_t off = align8_u64((uint64_t)sizeof(dl_header_t));
    uint64_t text_off = off;
    uint64_t text_total = (uint64_t)text_used + (uint64_t)lang_len;
    off = align8_u64(off + text_total);
    if (off > KR_DL_MAX_BYTES) return -1;

    uint64_t urls_off = off;
    off = align8_u64(off + (uint64_t)urls_used);
    if (off > KR_DL_MAX_BYTES) return -1;

    uint64_t styles_off = off;
    off = align8_u64(off + (uint64_t)KR_STYLE_COUNT * sizeof(dl_style_t));
    if (off > KR_DL_MAX_BYTES) return -1;

    uint64_t cmds_off = off;
    off = align8_u64(off + (uint64_t)pass1.cmds_count * sizeof(dl_cmd_t));
    if (off > KR_DL_MAX_BYTES) return -1;

    uint64_t hits_off = off;
    off = align8_u64(off + (uint64_t)pass1.hits_count * sizeof(dl_hit_region_t));
    if (off > KR_DL_MAX_BYTES) return -1;

    uint64_t links_off = off;
    off = align8_u64(off + (uint64_t)doc->link_count * sizeof(dl_link_url_t));
    if (off == 0 || off > KR_DL_MAX_BYTES) return -1;

    uint64_t assets_off = off;
    size_t total_size = (size_t)off;

    int mfd = memfd_create("kirginc-dl-v1", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (mfd < 0) return -1;
    if (ftruncate(mfd, (off_t)total_size) != 0) {
        close(mfd);
        return -1;
    }

    uint8_t *map = mmap(NULL, total_size, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    if (map == MAP_FAILED) {
        close(mfd);
        return -1;
    }

    if (text_used > 0 && text_base) memcpy(map + text_off, text_base, text_used);
    if (lang_len > 0) memcpy(map + text_off + text_used, doc->lang, lang_len);
    if (urls_used > 0 && urls_base) memcpy(map + urls_off, urls_base, urls_used);
    memcpy(map + styles_off, KR_STYLES, sizeof(KR_STYLES));

    dl_link_url_t *dst_links = (dl_link_url_t *)(map + links_off);
    const kr_link *src_links = kr_doc_links(doc);
    for (uint32_t i = 0; i < doc->link_count; i++) {
        dst_links[i].link_id = i;
        dst_links[i].url_offset = src_links[i].url_off;
        dst_links[i].url_len = src_links[i].url_len;
        dst_links[i].flags = 0u;
    }

    dl_layout_ctx_t pass2;
    memset(&pass2, 0, sizeof(pass2));
    pass2.cmds = (dl_cmd_t *)(map + cmds_off);
    pass2.hits = (dl_hit_region_t *)(map + hits_off);
    run_layout_pass(doc, text_base, text_used, text_used, lang_len, (int32_t)vp_w,
                    assets, metrics, mcache, &pass2);
    if (pass2.cmds_count != pass1.cmds_count || pass2.hits_count != pass1.hits_count) {
        munmap(map, total_size);
        close(mfd);
        return -1;
    }

    dl_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = DL_V1_MAGIC;
    hdr.version_major = (uint16_t)DL_V1_VERSION_MAJOR;
    hdr.version_minor = (uint16_t)DL_V1_VERSION_MINOR;
    hdr.doc_flags = is_static_y1 ? DL_DOC_FLAG_STATIC_Y1 : 0u;
    hdr.viewport_width = vp_w < 120u ? 120u : vp_w;
    hdr.content_height = pass1.cur_y > 0 ? (uint32_t)pass1.cur_y : 0u;
    hdr.text_off = (uint32_t)text_off;
    hdr.text_len = (uint32_t)text_total;
    hdr.urls_off = (uint32_t)urls_off;
    hdr.urls_len = urls_used;
    hdr.styles_off = (uint32_t)styles_off;
    hdr.styles_count = KR_STYLE_COUNT;
    hdr.cmds_off = (uint32_t)cmds_off;
    hdr.cmds_count = pass1.cmds_count;
    hdr.hits_off = (uint32_t)hits_off;
    hdr.hits_count = pass1.hits_count;
    hdr.links_off = (uint32_t)links_off;
    hdr.links_count = doc->link_count;
    hdr.assets_off = (uint32_t)assets_off;
    hdr.assets_count = 0u;
    memcpy(map, &hdr, sizeof(hdr));

    /* munmap F_SEAL_WRITE oncesi zorunludur */
    if (munmap(map, total_size) != 0) {
        close(mfd);
        return -1;
    }
    if (fcntl(mfd, F_ADD_SEALS,
              F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) != 0) {
        close(mfd);
        return -1;
    }
    *out_byte_len = (uint32_t)total_size;
    return mfd;
}

static int find_img_helper(char *out, size_t cap) {
    const char *env = getenv("KIRGINC_IMG_BIN");
    if (env && env[0] && access(env, X_OK) == 0) {
        size_t n = strlen(env);
        if (n < cap) { memcpy(out, env, n + 1u); return 0; }
    }
    char exe[768];
    ssize_t rl = readlink("/proc/self/exe", exe, sizeof(exe) - 1u);
    if (rl > 0) {
        exe[rl] = '\0';
        char *sl = strrchr(exe, '/');
        if (sl) {
            *sl = '\0';
            static const char *const rels[] = {
                "/kirginc-img",
                "/../../build/kirginc-img"
            };
            for (size_t i = 0; i < 2u; i++) {
                size_t el = strlen(exe), rl2 = strlen(rels[i]);
                if (el + rl2 < cap) {
                    memcpy(out, exe, el);
                    memcpy(out + el, rels[i], rl2 + 1u);
                    if (access(out, X_OK) == 0) return 0;
                }
            }
        }
    }
    static const char *const cands[] = {
        "./build/kirginc-img",
        "build/kirginc-img",
        "./kirginc-img"
    };
    for (size_t i = 0; i < 3u; i++) {
        if (access(cands[i], X_OK) == 0 && strlen(cands[i]) < cap) {
            strcpy(out, cands[i]);
            return 0;
        }
    }
    return -1;
}

static int resolve_img_url(const char *base_url, const char *src,
                           char *out, size_t out_cap) {
    if (!base_url || !src || !src[0] || out_cap == 0u) return -1;
    int is_http_base = (strncmp(base_url, "http://", 7) == 0 ||
                        strncmp(base_url, "https://", 8) == 0);

    if (strstr(src, "://")) {
        int is_http_src = (strncmp(src, "http://", 7) == 0 ||
                           strncmp(src, "https://", 8) == 0);
        int is_file_src = (strncmp(src, "file://", 7) == 0);
        if (is_http_base && !is_http_src) return -1;
        if (!is_http_src && !is_file_src) return -1;
        size_t sl = strlen(src);
        if (sl >= out_cap) return -1;
        memcpy(out, src, sl + 1u);
        return 0;
    }

    if (src[0] == '/' && src[1] == '/') {
        if (!is_http_base) return -1;
        const char *scheme = (strncmp(base_url, "https://", 8) == 0) ? "https:" : "http:";
        size_t pl = strlen(scheme), sl = strlen(src);
        if (pl + sl >= out_cap) return -1;
        memcpy(out, scheme, pl);
        memcpy(out + pl, src, sl + 1u);
        return 0;
    }

    if (is_http_base) {
        kr_url bu;
        if (kr_url_parse(base_url, &bu) != 0) return -1;
        return kr_url_resolve(&bu, src, out, out_cap);
    }

    const char *bp = (strncmp(base_url, "file://", 7) == 0) ? (base_url + 7) : base_url;
    size_t sl = strlen(src);
    if (src[0] == '/') {
        if (sl >= out_cap) return -1;
        memcpy(out, src, sl + 1u);
        return 0;
    }
    const char *slash = strrchr(bp, '/');
    if (!slash) {
        if (sl >= out_cap) return -1;
        memcpy(out, src, sl + 1u);
        return 0;
    }
    size_t dlen = (size_t)(slash - bp) + 1u;
    if (dlen + sl >= out_cap) return -1;
    memcpy(out, bp, dlen);
    memcpy(out + dlen, src, sl + 1u);
    return 0;
}

static int decode_img_via_helper(const char *helper, int in_fd,
                                 uint32_t surec_id, uint32_t asset_id,
                                 uint32_t max_w, uint32_t max_h,
                                 uint32_t seq_id,
                                 ipc_asset_ready_t *out_meta,
                                 int *out_asset_fd) {
    *out_asset_fd = -1;
    if (lseek(in_fd, 0, SEEK_SET) != 0) return -1;

    int sv[2] = { -1, -1 };
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(sv[0]);
        close(sv[1]);
        return -1;
    }
    if (pid == 0) {
        close(sv[0]);
        int cfd = sv[1];
        if (cfd == STDIN_FILENO || cfd == STDOUT_FILENO) {
            cfd = fcntl(cfd, F_DUPFD, 3);
            if (cfd < 0) _exit(127);
        } else {
            (void)fcntl(cfd, F_SETFD, 0);
        }
        if (in_fd != STDIN_FILENO) {
            if (dup2(in_fd, STDIN_FILENO) < 0) _exit(127);
            close(in_fd);
        } else {
            (void)fcntl(in_fd, F_SETFD, 0);
        }
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) {
            if (dn != STDOUT_FILENO) {
                (void)dup2(dn, STDOUT_FILENO);
                close(dn);
            }
        }
        char sid_s[16], aid_s[16], mw_s[16], mh_s[16], seq_s[16], sfd_s[16];
        snprintf(sid_s, sizeof(sid_s), "%u", surec_id);
        snprintf(aid_s, sizeof(aid_s), "%u", asset_id);
        snprintf(mw_s, sizeof(mw_s), "%u", max_w);
        snprintf(mh_s, sizeof(mh_s), "%u", max_h);
        snprintf(seq_s, sizeof(seq_s), "%u", seq_id);
        snprintf(sfd_s, sizeof(sfd_s), "%d", cfd);
        char *av[] = {
            (char *)helper, "--in", "-",
            "--surec-id", sid_s, "--asset-id", aid_s,
            "--max-w", mw_s, "--max-h", mh_s,
            "--seq-id", seq_s, "--sock-fd", sfd_s,
            NULL
        };
        execv(helper, av);
        _exit(127);
    }

    close(sv[1]);
    ipc_frame_hdr_t ahdr;
    uint8_t abuf[128];
    int mfd = -1;
    int r = ipc_recv_frame(sv[0], &ahdr, abuf, sizeof(abuf) - 1u, &mfd);
    close(sv[0]);

    int wst = 0;
    while (waitpid(pid, &wst, 0) < 0 && errno == EINTR) {}

    if (r <= 0 || mfd < 0 || !WIFEXITED(wst) || WEXITSTATUS(wst) != 0 ||
        ahdr.msg_type != IPC_MSG_ASSET_READY ||
        ahdr.payload_len != sizeof(ipc_asset_ready_t)) {
        if (mfd >= 0) close(mfd);
        return -1;
    }
    memcpy(out_meta, abuf, sizeof(*out_meta));
    if (out_meta->key.surec_id != surec_id || out_meta->key.asset_id != asset_id ||
        out_meta->width == 0u || out_meta->height == 0u) {
        close(mfd);
        return -1;
    }
    *out_asset_fd = mfd;
    return 0;
}

static int send_display_list(int sock_fd, uint32_t seq_id, kr_metrics_t *metrics,
                             kr_meas_cache_t *mcache, const kr_doc *doc,
                             uint32_t vp_w, uint32_t generation, int is_static_y1,
                             const kr_ipc_asset_t *assets);

static uint64_t now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0u;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int check_ipc_cancel(int sock_fd) {
    struct pollfd pfd;
    pfd.fd = sock_fd;
    pfd.events = POLLIN | POLLHUP | POLLERR;
    pfd.revents = 0;
    int pr = poll(&pfd, 1, 0);
    if (pr <= 0) return 0;
    if (pfd.revents & (POLLHUP | POLLERR)) return -1;
    if (pfd.revents & POLLIN) {
        uint32_t next_type = 0u;
        ssize_t n = recv(sock_fd, &next_type, sizeof(next_type), MSG_PEEK | MSG_DONTWAIT);
        if (n == 0) return -1;
        if (n == (ssize_t)sizeof(next_type) &&
            (next_type == IPC_MSG_LOAD_URL ||
             next_type == IPC_MSG_GO_BACK ||
             next_type == IPC_MSG_RELOAD)) {
            return 1;
        }
    }
    return 0;
}

static int fetch_and_send_assets(int sock_fd, uint32_t seq_id, kr_metrics_t *metrics,
                                 kr_meas_cache_t *mcache, const kr_doc *doc,
                                 kr_cookie_jar *jar, const char *base_url,
                                 uint32_t surec_id, uint32_t vp_w,
                                 uint32_t *generation, uint32_t *next_asset_id,
                                 kr_ipc_asset_t *assets_out) {
    if (doc->img_count == 0u || !doc->urls.base) return 0;

    char helper[1024];
    if (find_img_helper(helper, sizeof(helper)) != 0) return 0;

    uint32_t max_w = (vp_w > 32u) ? (vp_w - 32u) : 320u;
    if (max_w < 320u) max_w = 320u;
    if (max_w > KR_IMG_MAX_DECODE) max_w = KR_IMG_MAX_DECODE;
    uint32_t max_h = KR_IMG_MAX_DECODE;

    uint32_t count = doc->img_count <= KR_MAX_DOC_IMGS ? doc->img_count : KR_MAX_DOC_IMGS;
    const uint8_t *ubase = (const uint8_t *)doc->urls.base;
    uint32_t ready_total = 0u;
    uint32_t dirty_dl = 0u;
    uint64_t last_dl_ms = now_ms();

    for (uint32_t i = 0; i < count; i++) {
        int c_rc = check_ipc_cancel(sock_fd);
        if (c_rc < 0) return -1;
        if (c_rc > 0) break;

        uint32_t uoff = doc->imgs[i].url_off;
        uint32_t ulen = doc->imgs[i].url_len;
        if (ulen == 0u || (uint64_t)uoff + ulen > (uint64_t)doc->urls.used ||
            ulen >= KR_MAX_URL_LEN) {
            continue;
        }
        int dup_idx = -1;
        for (uint32_t j = 0; j < i; j++) {
            if (assets_out[j].ready &&
                doc->imgs[j].url_len == ulen &&
                memcmp(ubase + doc->imgs[j].url_off, ubase + uoff, ulen) == 0) {
                dup_idx = (int)j;
                break;
            }
        }
        if (dup_idx >= 0) {
            assets_out[i] = assets_out[dup_idx];
            ready_total++;
            dirty_dl++;
        } else {
            char raw_src[KR_MAX_URL_LEN];
            memcpy(raw_src, ubase + uoff, ulen);
            raw_src[ulen] = '\0';

            char full_url[KR_MAX_URL_LEN];
            if (resolve_img_url(base_url, raw_src, full_url, sizeof(full_url)) != 0) {
                continue;
            }

            char hsts_url[KR_MAX_URL_LEN];
            if (kr_hsts_check_upgrade(full_url, hsts_url, sizeof(hsts_url)) == 1) {
                size_t hl = strlen(hsts_url);
                if (hl < sizeof(full_url)) memcpy(full_url, hsts_url, hl + 1);
            }
            char block_reason[128] = "";
            if (!kr_img_url_allowed(doc, full_url, block_reason, sizeof(block_reason))) {
                continue;
            }

            int in_fd = memfd_create("kr-img-in", MFD_CLOEXEC);
            if (in_fd < 0) continue;

            size_t got = 0;
            char ierr[128] = "";
            kr_fetch_status fst = kr_fetch_to_fd_ex(
                full_url, in_fd, jar, KR_IMG_FETCH_MAX, &got, doc, ierr, sizeof(ierr)
            );
            if (fst != KR_FETCH_OK || got == 0u) {
                close(in_fd);
                continue;
            }

            uint32_t aid = (*next_asset_id)++;
            if (aid == 0u || aid == DL_NO_ASSET) {
                *next_asset_id = 2u;
                aid = 1u;
            }

            ipc_asset_ready_t am;
            int amfd = -1;
            int drc = decode_img_via_helper(helper, in_fd, surec_id, aid,
                                            max_w, max_h, seq_id, &am, &amfd);
            close(in_fd);
            if (drc != 0) continue;

            int src = ipc_send_frame(sock_fd, IPC_MSG_ASSET_READY, seq_id,
                                     &am, (uint32_t)sizeof(am), amfd);
            close(amfd);
            if (src != 0) return -1;

            assets_out[i].asset_id = aid;
            assets_out[i].w = am.width;
            assets_out[i].h = am.height;
            assets_out[i].ready = 1u;
            ready_total++;
            dirty_dl++;
        }

        uint64_t tnow = now_ms();
        if (ready_total == 1u || dirty_dl >= 4u || tnow - last_dl_ms >= 400u) {
            (*generation)++;
            if (send_display_list(sock_fd, seq_id, metrics, mcache, doc, vp_w, *generation, 0, assets_out) != 0) {
                return -1;
            }
            dirty_dl = 0u;
            last_dl_ms = tnow;
        }
    }

    if (dirty_dl > 0u) {
        (*generation)++;
        if (send_display_list(sock_fd, seq_id, metrics, mcache, doc, vp_w, *generation, 0, assets_out) != 0) {
            return -1;
        }
    }
    return 0;
}

static int send_display_list(int sock_fd, uint32_t seq_id, kr_metrics_t *metrics,
                             kr_meas_cache_t *mcache, const kr_doc *doc,
                             uint32_t vp_w, uint32_t generation, int is_static_y1,
                             const kr_ipc_asset_t *assets) {
    uint32_t byte_len = 0;
    int mfd = build_dl_memfd(sock_fd, metrics, mcache, doc, vp_w, is_static_y1, assets, &byte_len);
    if (mfd < 0) return -1;

    ipc_display_list_ready_t msg;
    msg.dl_byte_len = byte_len;
    msg.generation = generation;
    msg.is_static_y1 = is_static_y1 ? 1u : 0u;
    msg.reserved = 0u;

    int rc = ipc_send_frame(sock_fd, IPC_MSG_DISPLAY_LIST_READY, seq_id,
                            &msg, (uint32_t)sizeof(msg), mfd);
    close(mfd);
    return rc;
}

static int load_and_publish(int sock_fd, uint32_t seq_id, kr_metrics_t *metrics,
                            kr_meas_cache_t *mcache, kr_doc *doc,
                            kr_cookie_jar *jar, int reader_mode,
                            const char *url, uint32_t surec_id, uint32_t vp_w,
                            uint32_t *generation, uint32_t *next_asset_id,
                            kr_ipc_asset_t *assets,
                            char *final_url_out, size_t final_url_cap) {
    if (ipc_send_str(sock_fd, IPC_MSG_LOAD_STARTED, seq_id, url, strlen(url)) != 0) {
        return -1;
    }
    memset(assets, 0, KR_MAX_DOC_IMGS * sizeof(*assets));
    meas_cache_free(mcache);
    kr_doc_reset(doc);
    char err[256] = "";
    kr_fetch_status st = kr_fetch_to_doc(
        url, doc, jar, reader_mode, final_url_out, final_url_cap, err, sizeof(err)
    );
    if (st != KR_FETCH_OK) {
        const char *m = err[0] ? err : "yukleme hatasi";
        uint32_t mt = (st == KR_FETCH_ERR_TLS_FAIL) ? IPC_MSG_CERT_ERROR : IPC_MSG_LOAD_ERROR;
        return ipc_send_str(sock_fd, mt, seq_id, m, strlen(m));
    }

    (*generation)++;
    if (ipc_send_str(sock_fd, IPC_MSG_URL_CHANGED, seq_id,
                     final_url_out, strnlen(final_url_out, final_url_cap)) != 0) {
        return -1;
    }
    if (ipc_send_str(sock_fd, IPC_MSG_TITLE_CHANGED, seq_id,
                     doc->title, doc->title_len) != 0) {
        return -1;
    }
    if (send_display_list(sock_fd, seq_id, metrics, mcache, doc, vp_w, *generation, 0, assets) != 0) {
        return -1;
    }
    if (fetch_and_send_assets(sock_fd, seq_id, metrics, mcache, doc, jar, final_url_out,
                              surec_id, vp_w, generation, next_asset_id, assets) != 0) {
        return -1;
    }
    return ipc_send_frame(sock_fd, IPC_MSG_LOAD_FINISHED, seq_id, NULL, 0u, -1);
}

int kr_ipc_run(int ipc_fd, int reader_mode) {
    static uint8_t payload[IPC_MAX_CTRL_PAYLOAD + 1u];
    ipc_frame_hdr_t hdr;
    int got_fd = -1;

    /* 1. HELLO el sikismasi */
    if (ipc_recv_frame(ipc_fd, &hdr, payload, IPC_MAX_CTRL_PAYLOAD, &got_fd) <= 0) {
        return 1;
    }
    if (got_fd >= 0) close(got_fd);
    if (hdr.msg_type != IPC_MSG_HELLO || hdr.payload_len < sizeof(ipc_hello_t)) {
        return 1;
    }
    ipc_hello_t in_hello;
    memcpy(&in_hello, payload, sizeof(in_hello));
    if (in_hello.proto_major != IPC_V1_PROTO_MAJOR) {
        return 1;
    }

    ipc_hello_t out_hello;
    out_hello.proto_major = (uint16_t)IPC_V1_PROTO_MAJOR;
    out_hello.proto_minor = (uint16_t)IPC_V1_PROTO_MINOR;
    out_hello.cap_mask = KR_CAP_SUPPORTED;
    out_hello.surec_id = in_hello.surec_id ? in_hello.surec_id : 1u;
    out_hello.reserved = 0u;
    if (ipc_send_frame(ipc_fd, IPC_MSG_HELLO, hdr.seq_id,
                       &out_hello, (uint32_t)sizeof(out_hello), -1) != 0) {
        return 1;
    }

    kr_doc doc;
    if (kr_doc_init(&doc) != 0) return 1;
    kr_cookie_jar jar;
    memset(&jar, 0, sizeof(jar));

    kr_ipc_hist_entry hist[KR_IPC_MAX_HISTORY];
    memset(hist, 0, sizeof(hist));
    int hist_count = 0;

    uint32_t surec_id = out_hello.surec_id;
    uint32_t next_asset_id = 1u;
    kr_ipc_asset_t assets[KR_MAX_DOC_IMGS];
    memset(assets, 0, sizeof(assets));

    kr_metrics_t metrics;
    metrics_init(&metrics, in_hello.cap_mask);
    kr_meas_cache_t mcache;
    memset(&mcache, 0, sizeof(mcache));

    uint32_t vp_w = 800u;
    uint32_t generation = 0u;
    int has_doc = 0;
    int visible = 1;
    char cur_url[KR_MAX_URL_LEN] = "";

    for (;;) {
        if (metrics.has_pending_vis) {
            visible = metrics.pending_vis ? 1 : 0;
            (void)visible;
            metrics.has_pending_vis = 0;
        }
        if (metrics.has_pending_scroll) {
            if (hist_count > 0) hist[hist_count - 1].scroll_y = metrics.pending_scroll_y;
            metrics.has_pending_scroll = 0;
        }
        if (metrics.has_pending_vp) {
            uint32_t nvp = metrics.pending_vp_w;
            metrics.has_pending_vp = 0;
            if (nvp != vp_w) {
                vp_w = nvp;
                if (has_doc) {
                    generation++;
                    if (send_display_list(ipc_fd, 0u, &metrics, &mcache, &doc, vp_w, generation, 0, assets) != 0) {
                        meas_cache_free(&mcache);
                        metrics_free(&metrics);
                        kr_doc_destroy(&doc);
                        return 1;
                    }
                }
            }
        }
        if (metrics.defer_count > 0u) {
            kr_defer_msg_t dm = metrics.defer[0];
            if (metrics.defer_count > 1u) {
                memmove(&metrics.defer[0], &metrics.defer[1],
                        (metrics.defer_count - 1u) * sizeof(metrics.defer[0]));
            }
            metrics.defer_count--;
            hdr.msg_type = dm.msg_type;
            hdr.payload_len = dm.len;
            hdr.seq_id = dm.seq_id;
            hdr.flags = 0u;
            if (dm.len > 0u && dm.data) memcpy(payload, dm.data, dm.len);
            free(dm.data);
        } else {
            int r = ipc_recv_frame(ipc_fd, &hdr, payload, IPC_MAX_CTRL_PAYLOAD, &got_fd);
            if (got_fd >= 0) {
                close(got_fd);
                got_fd = -1;
            }
            if (r == 0) break;
            if (r < 0) {
                meas_cache_free(&mcache);
                metrics_free(&metrics);
                kr_doc_destroy(&doc);
                return 1;
            }
        }
        payload[hdr.payload_len] = '\0';

        switch (hdr.msg_type) {
            case IPC_MSG_LOAD_URL: {
                if (hdr.payload_len == 0 || hdr.payload_len >= KR_MAX_URL_LEN) {
                    const char *e = "Gecersiz URL uzunlugu";
                    if (ipc_send_str(ipc_fd, IPC_MSG_LOAD_ERROR, hdr.seq_id, e, strlen(e)) != 0) {
                        meas_cache_free(&mcache);
                        metrics_free(&metrics);
                        kr_doc_destroy(&doc);
                        return 1;
                    }
                    break;
                }
                char target[KR_MAX_URL_LEN];
                memcpy(target, payload, hdr.payload_len);
                target[hdr.payload_len] = '\0';

                char final_url[KR_MAX_URL_LEN] = "";
                if (load_and_publish(ipc_fd, hdr.seq_id, &metrics, &mcache, &doc, &jar, reader_mode,
                                     target, surec_id, vp_w, &generation,
                                     &next_asset_id, assets,
                                     final_url, sizeof(final_url)) != 0) {
                    meas_cache_free(&mcache);
                    metrics_free(&metrics);
                    kr_doc_destroy(&doc);
                    return 1;
                }
                if (final_url[0]) {
                    strncpy(cur_url, final_url, sizeof(cur_url) - 1u);
                    cur_url[sizeof(cur_url) - 1u] = '\0';
                    if (hist_count < KR_IPC_MAX_HISTORY) {
                        strncpy(hist[hist_count].url, cur_url, sizeof(hist[0].url) - 1u);
                        hist[hist_count].scroll_y = 0u;
                        hist_count++;
                    } else {
                        memmove(&hist[0], &hist[1],
                                (KR_IPC_MAX_HISTORY - 1) * sizeof(hist[0]));
                        strncpy(hist[KR_IPC_MAX_HISTORY - 1].url, cur_url,
                                sizeof(hist[0].url) - 1u);
                        hist[KR_IPC_MAX_HISTORY - 1].scroll_y = 0u;
                    }
                    has_doc = 1;
                }
                break;
            }
            case IPC_MSG_GO_BACK: {
                if (hist_count <= 1) {
                    const char *e = "Gecmis bos";
                    if (ipc_send_str(ipc_fd, IPC_MSG_LOAD_ERROR, hdr.seq_id, e, strlen(e)) != 0) {
                        meas_cache_free(&mcache);
                        metrics_free(&metrics);
                        kr_doc_destroy(&doc);
                        return 1;
                    }
                    break;
                }
                hist_count--;
                char final_url[KR_MAX_URL_LEN] = "";
                if (load_and_publish(ipc_fd, hdr.seq_id, &metrics, &mcache, &doc, &jar, reader_mode,
                                     hist[hist_count - 1].url, surec_id, vp_w, &generation,
                                     &next_asset_id, assets,
                                     final_url, sizeof(final_url)) != 0) {
                    meas_cache_free(&mcache);
                    metrics_free(&metrics);
                    kr_doc_destroy(&doc);
                    return 1;
                }
                if (final_url[0]) {
                    strncpy(cur_url, final_url, sizeof(cur_url) - 1u);
                    cur_url[sizeof(cur_url) - 1u] = '\0';
                    has_doc = 1;
                }
                break;
            }
            case IPC_MSG_RELOAD: {
                if (!has_doc || cur_url[0] == '\0') break;
                char final_url[KR_MAX_URL_LEN] = "";
                if (load_and_publish(ipc_fd, hdr.seq_id, &metrics, &mcache, &doc, &jar, reader_mode,
                                     cur_url, surec_id, vp_w, &generation,
                                     &next_asset_id, assets,
                                     final_url, sizeof(final_url)) != 0) {
                    meas_cache_free(&mcache);
                    metrics_free(&metrics);
                    kr_doc_destroy(&doc);
                    return 1;
                }
                break;
            }
            case IPC_MSG_SET_VIEWPORT: {
                if (hdr.payload_len >= sizeof(ipc_viewport_t)) {
                    ipc_viewport_t vp;
                    memcpy(&vp, payload, sizeof(vp));
                    vp_w = vp.width < 120u ? 120u : vp.width;
                    if (has_doc) {
                        generation++;
                        if (send_display_list(ipc_fd, hdr.seq_id, &metrics, &mcache, &doc, vp_w, generation, 0, assets) != 0) {
                            meas_cache_free(&mcache);
                            metrics_free(&metrics);
                            kr_doc_destroy(&doc);
                            return 1;
                        }
                    }
                }
                break;
            }
            case IPC_MSG_SCROLL: {
                if (hdr.payload_len >= sizeof(ipc_scroll_t) && hist_count > 0) {
                    ipc_scroll_t sc;
                    memcpy(&sc, payload, sizeof(sc));
                    hist[hist_count - 1].scroll_y = sc.scroll_y;
                }
                break;
            }
            case IPC_MSG_SET_VISIBLE: {
                if (hdr.payload_len >= sizeof(ipc_set_visible_t)) {
                    ipc_set_visible_t sv;
                    memcpy(&sv, payload, sizeof(sv));
                    visible = sv.visible ? 1 : 0;
                    (void)visible;
                }
                break;
            }
            case IPC_MSG_METRICS_TABLE_INIT: {
                metrics_apply_init(&metrics, payload, hdr.payload_len);
                meas_cache_free(&mcache);
                if (has_doc) {
                    generation++;
                    if (send_display_list(ipc_fd, hdr.seq_id, &metrics, &mcache, &doc, vp_w, generation, 0, assets) != 0) {
                        meas_cache_free(&mcache);
                        metrics_free(&metrics);
                        kr_doc_destroy(&doc);
                        return 1;
                    }
                }
                break;
            }
            case IPC_MSG_CAPTURE_REQUEST: {
                if (has_doc) {
                    generation++;
                    if (send_display_list(ipc_fd, hdr.seq_id, &metrics, &mcache, &doc, vp_w, generation, 1, assets) != 0) {
                        meas_cache_free(&mcache);
                        metrics_free(&metrics);
                        kr_doc_destroy(&doc);
                        return 1;
                    }
                }
                break;
            }
            default:
                break;
        }
    }

    meas_cache_free(&mcache);
    metrics_free(&metrics);
    kr_doc_destroy(&doc);
    return 0;
}
