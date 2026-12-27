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
