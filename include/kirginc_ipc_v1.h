#ifndef KIRLANGIC_IPC_V1_H
#define KIRLANGIC_IPC_V1_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
    #endif

    #define IPC_V1_PROTO_MAJOR 1u
    #define IPC_V1_PROTO_MINOR 0u

    /* Yetenek maskesi (HELLO.cap_mask) */
    #define IPC_CAP_DISPLAY_LIST_V1    (1u << 0)
    #define IPC_CAP_MEMFD_ASSETS       (1u << 1)
    #define IPC_CAP_MEASURE_TEXT_BATCH (1u << 2)
    #define IPC_CAP_CAPTURE_Y1         (1u << 3)
    #define IPC_CAP_SET_VISIBLE        (1u << 4)
    #define IPC_CAP_METRICS_TABLE      (1u << 5)

    #define IPC_MAX_CTRL_PAYLOAD       (64u * 1024u)

    typedef enum {
        /* Kabuk -> Renderer */
        IPC_MSG_HELLO              = 1,
        IPC_MSG_LOAD_URL           = 10,
        IPC_MSG_GO_BACK            = 11,
        IPC_MSG_RELOAD             = 12,
        IPC_MSG_SET_VIEWPORT       = 13,
        IPC_MSG_SCROLL             = 14,
        IPC_MSG_KEY_EVENT          = 15,
        IPC_MSG_MOUSE_EVENT        = 16,
        IPC_MSG_SET_VISIBLE        = 17,
        IPC_MSG_CAPTURE_REQUEST    = 18,
        IPC_MSG_METRICS_TABLE_INIT = 19,
        IPC_MSG_ASSET_RELEASE      = 20,

        /* Renderer -> Kabuk */
        IPC_MSG_TITLE_CHANGED      = 100,
        IPC_MSG_URL_CHANGED        = 101,
        IPC_MSG_LOAD_STARTED       = 102,
        IPC_MSG_LOAD_PROGRESS      = 103,
        IPC_MSG_LOAD_FINISHED      = 104,
        IPC_MSG_LOAD_ERROR         = 105,
        IPC_MSG_CERT_ERROR         = 106,
        IPC_MSG_DOWNLOAD_STARTED   = 107,
        IPC_MSG_MEASURE_TEXT       = 108,
        IPC_MSG_DISPLAY_LIST_READY = 109,
        IPC_MSG_ASSET_READY        = 110
    } ipc_msg_type_t;

    typedef struct {
        uint32_t msg_type;    /* ipc_msg_type_t */
        uint32_t payload_len; /* <= IPC_MAX_CTRL_PAYLOAD */
        uint32_t seq_id;
        uint32_t flags;       /* Bit 0: SCM_RIGHTS ile memfd ekli */
    } ipc_frame_hdr_t;

    #define IPC_FRAME_FLAG_HAS_FD (1u << 0)

    typedef struct {
        uint16_t proto_major;
        uint16_t proto_minor;
        uint32_t cap_mask;
        uint32_t surec_id;
        uint32_t reserved;
    } ipc_hello_t;

    /* Çoklu Y0 sürecinde asset_id çakışmasını önleyen birleşik anahtar */
    typedef struct {
        uint32_t surec_id;
        uint32_t asset_id;
    } ipc_asset_key_t;

    typedef struct {
        ipc_asset_key_t key;
        uint32_t width;
        uint32_t height;
        uint32_t stride;
        uint32_t byte_len;
        uint32_t format; /* 1 = RGBA8888 (premultiplied) */
    } ipc_asset_ready_t;

    typedef struct {
        uint32_t dl_byte_len;
        uint32_t generation;
        uint32_t is_static_y1;
        uint32_t reserved;
    } ipc_display_list_ready_t;

    typedef struct {
        uint32_t width;
        uint32_t height;
    } ipc_viewport_t;

    typedef struct {
        uint32_t scroll_y;
    } ipc_scroll_t;

    typedef struct {
        uint8_t visible;
        uint8_t pad[3];
    } ipc_set_visible_t;

    /* Sabit metrik tablosu: 4 agirlik (normal, kalin, egik, mono) x 331 kod noktasi */
    #define IPC_METRICS_SLOTS       4u
    #define IPC_METRICS_CP_COUNT    331u
    #define IPC_METRICS_EM_SCALE    1024u
    #define IPC_METRICS_MISSING     0xFFFFu

    typedef struct {
        uint16_t em_scale;   /* IPC_METRICS_EM_SCALE */
        uint16_t cp_count;   /* IPC_METRICS_CP_COUNT */
        uint16_t slots;      /* IPC_METRICS_SLOTS */
        uint16_t reserved;
        /* Ardindan slots * cp_count adet uint16_t (1/em_scale em ilerleme genisligi) */
    } ipc_metrics_table_hdr_t;

    /* Toplu metin olcum istegi/yaniti (IPC_MSG_MEASURE_TEXT) */
    #define IPC_MEASURE_MAX_ITEMS   64u
    #define IPC_MEASURE_MAX_TEXT    8192u
    #define IPC_MEASURE_FLAG_RTL    (1u << 0)

    typedef struct {
        uint32_t item_count;
        uint32_t total_text_bytes;
        /* Ardindan item_count adet ipc_measure_item_t + total_text_bytes ham UTF-8 */
    } ipc_measure_req_hdr_t;

    typedef struct {
        uint32_t text_off;
        uint16_t text_len;
        uint8_t  style_slot;  /* 0: normal, 1: kalin, 2: egik, 3: mono */
        uint8_t  flags;       /* IPC_MEASURE_FLAG_RTL */
        uint16_t font_size_px;
        uint16_t reserved;
    } ipc_measure_item_t;

    typedef struct {
        uint32_t item_count;
        /* Ardindan item_count adet uint32_t width_q6 (1/64 px) */
    } ipc_measure_resp_hdr_t;

    static inline int ipc_metrics_cp_to_idx(uint32_t cp) {
        if (cp >= 0x20u && cp <= 0x7Eu) return (int)(cp - 0x20u);
        if (cp >= 0xA0u && cp <= 0xFFu) return (int)(95u + (cp - 0xA0u));
        if (cp >= 0x100u && cp <= 0x17Fu) return (int)(191u + (cp - 0x100u));
        switch (cp) {
            case 0x2010u: return 319;
            case 0x2011u: return 320;
            case 0x2013u: return 321;
            case 0x2014u: return 322;
            case 0x2018u: return 323;
            case 0x2019u: return 324;
            case 0x201Cu: return 325;
            case 0x201Du: return 326;
            case 0x2022u: return 327;
            case 0x2026u: return 328;
            case 0x20ACu: return 329;
            case 0x20BAu: return 330;
            default: return -1;
        }
    }

    static inline uint32_t ipc_metrics_idx_to_cp(uint32_t idx) {
        static const uint16_t extra[12] = {
            0x2010u, 0x2011u, 0x2013u, 0x2014u,
            0x2018u, 0x2019u, 0x201Cu, 0x201Du,
            0x2022u, 0x2026u, 0x20ACu, 0x20BAu
        };
        if (idx < 95u) return 0x20u + idx;
        if (idx < 191u) return 0xA0u + (idx - 95u);
        if (idx < 319u) return 0x100u + (idx - 191u);
        if (idx < IPC_METRICS_CP_COUNT) return extra[idx - 319u];
        return 0u;
    }

    /*
     * memfd ömür kuralı (Y0 -> kabuk):
     * 1. memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING)
     * 2. ftruncate + mmap + satır satır yaz + munmap (munmap F_SEAL_WRITE öncesi zorunlu)
     * 3. fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL)
     * 4. SCM_RIGHTS ile gönder + close(fd)
     */

    #ifdef __cplusplus
}
#endif

#endif /* KIRLANGIC_IPC_V1_H */
