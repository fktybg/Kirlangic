#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../../include/display_list_v1.h"
#include "../../include/kirginc_ipc_v1.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef F_GET_SEALS
#define F_GET_SEALS   1034
#define F_SEAL_SEAL   0x0001
#define F_SEAL_SHRINK 0x0002
#define F_SEAL_GROW   0x0004
#define F_SEAL_WRITE  0x0008
#endif
#ifndef MSG_CMSG_CLOEXEC
#define MSG_CMSG_CLOEXEC 0
#endif

static int ipc_send(int fd, uint32_t msg_type, uint32_t seq_id,
                    const void *payload, uint32_t payload_len) {
    ipc_frame_hdr_t hdr = { msg_type, payload_len, seq_id, 0u };
    const uint8_t *hp = (const uint8_t *)&hdr;
    size_t hrem = sizeof(hdr);
    const uint8_t *pp = (const uint8_t *)payload;
    size_t prem = payload_len;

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

        ssize_t n = sendmsg(fd, &msg, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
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

static int recv_chunk(int fd, uint8_t *buf, size_t len, int *got_fd) {
    size_t got = 0;
    union {
        char buf[CMSG_SPACE(sizeof(int) * 2)];
        struct cmsghdr align;
    } cmsg_u;

    while (got < len) {
        struct iovec iov = { buf + got, len - got };
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        memset(&cmsg_u, 0, sizeof(cmsg_u));
        msg.msg_control = cmsg_u.buf;
        msg.msg_controllen = sizeof(cmsg_u.buf);

        ssize_t n = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
        if (n == 0) return (got == 0) ? 0 : -1;
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS &&
                cmsg->cmsg_len >= CMSG_LEN(0)) {
                size_t nfds = ((size_t)cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                const unsigned char *p = CMSG_DATA(cmsg);
                for (size_t i = 0; i < nfds; i++) {
                    int rfd = -1;
                    memcpy(&rfd, p + i * sizeof(int), sizeof(int));
                    if (got_fd && *got_fd < 0) *got_fd = rfd;
                    else if (rfd >= 0) close(rfd);
                }
            }
        }
        got += (size_t)n;
    }
    return 1;
}

static int ipc_recv(int fd, ipc_frame_hdr_t *hdr, uint8_t *buf, size_t cap, int *got_fd) {
    if (got_fd) *got_fd = -1;
    int r = recv_chunk(fd, (uint8_t *)hdr, sizeof(*hdr), got_fd);
    if (r <= 0) return r;
    if (hdr->payload_len > cap || hdr->payload_len > IPC_MAX_CTRL_PAYLOAD) return -1;
    if (hdr->payload_len > 0) {
        r = recv_chunk(fd, buf, hdr->payload_len, got_fd);
        if (r <= 0) return -1;
    }
    buf[hdr->payload_len] = '\0';
    return 1;
}

static int in_bounds(uint64_t off, uint64_t len, uint64_t total) {
    return off <= total && len <= total - off;
}

static int validate_dl_memfd(int mfd, const ipc_display_list_ready_t *r,
                             int expect_y1, uint32_t expect_vp_w, int show_sample) {
    int want_seals = F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;
    int seals = fcntl(mfd, F_GET_SEALS);
    if (seals < 0 || (seals & want_seals) != want_seals) {
        fprintf(stderr, "HATA: memfd muhurleri eksik (seals=0x%x)\n", (unsigned)seals);
        return -1;
    }

    struct stat st;
    if (fstat(mfd, &st) != 0 || st.st_size < (off_t)sizeof(dl_header_t) ||
        (uint64_t)st.st_size != (uint64_t)r->dl_byte_len) {
        fprintf(stderr, "HATA: memfd boyutu uyusmuyor\n");
        return -1;
    }

    size_t sz = (size_t)st.st_size;
    const uint8_t *map = mmap(NULL, sz, PROT_READ, MAP_SHARED, mfd, 0);
    if (map == MAP_FAILED) {
        perror("mmap");
        return -1;
    }

    dl_header_t hdr;
    memcpy(&hdr, map, sizeof(hdr));
    int ok = 0;
    if (hdr.magic != DL_V1_MAGIC || hdr.version_major != DL_V1_VERSION_MAJOR) {
        fprintf(stderr, "HATA: gecersiz KDL1 basligi\n");
        goto out;
    }
    if (expect_y1 && (!(hdr.doc_flags & DL_DOC_FLAG_STATIC_Y1) || !r->is_static_y1)) {
        fprintf(stderr, "HATA: STATIC_Y1 bayragi eksik\n");
        goto out;
    }
    if (expect_vp_w > 0 && hdr.viewport_width != expect_vp_w) {
        fprintf(stderr, "HATA: viewport_width=%u (beklenen %u)\n",
                hdr.viewport_width, expect_vp_w);
        goto out;
    }

    if (!in_bounds(hdr.text_off, hdr.text_len, sz) ||
        !in_bounds(hdr.urls_off, hdr.urls_len, sz) ||
        !in_bounds(hdr.styles_off, (uint64_t)hdr.styles_count * sizeof(dl_style_t), sz) ||
        !in_bounds(hdr.cmds_off, (uint64_t)hdr.cmds_count * sizeof(dl_cmd_t), sz) ||
        !in_bounds(hdr.hits_off, (uint64_t)hdr.hits_count * sizeof(dl_hit_region_t), sz) ||
        !in_bounds(hdr.links_off, (uint64_t)hdr.links_count * sizeof(dl_link_url_t), sz)) {
        fprintf(stderr, "HATA: KDL1 bolum sinir disi\n");
        goto out;
    }

    const dl_cmd_t *cmds = (const dl_cmd_t *)(map + hdr.cmds_off);
    const dl_hit_region_t *hits = (const dl_hit_region_t *)(map + hdr.hits_off);
    const dl_link_url_t *links = (const dl_link_url_t *)(map + hdr.links_off);
    const uint8_t *text = map + hdr.text_off;
    const uint8_t *urls = map + hdr.urls_off;

    int printed = 0;
    for (uint32_t i = 0; i < hdr.cmds_count; i++) {
        if (cmds[i].cmd_type == DL_CMD_DRAW_TEXT) {
            const dl_draw_text_t *dt = &cmds[i].data.text;
            if (dt->style_id >= hdr.styles_count ||
                !in_bounds(dt->utf8_offset, dt->utf8_len, hdr.text_len)) {
                fprintf(stderr, "HATA: DRAW_TEXT sinir/stil hatasi (cmd %u)\n", i);
                goto out;
            }
            if (show_sample && printed < 5 && dt->utf8_len > 0) {
                printf("  [line %d y=%d w=%u s=%u] ", printed, dt->y, dt->width, dt->style_id);
                fwrite(text + dt->utf8_offset, 1, dt->utf8_len, stdout);
                fputc('\n', stdout);
                printed++;
            }
        } else if (cmds[i].cmd_type == DL_CMD_LANG_HINT) {
            if (!in_bounds(cmds[i].data.lang.lang_utf8_offset,
                           cmds[i].data.lang.lang_utf8_len, hdr.text_len)) {
                fprintf(stderr, "HATA: LANG_HINT sinir hatasi\n");
                goto out;
            }
        }
    }

    for (uint32_t i = 0; i < hdr.hits_count; i++) {
        if (hits[i].link_id >= hdr.links_count) {
            fprintf(stderr, "HATA: HIT_REGION link_id sinir disi\n");
            goto out;
        }
    }
    for (uint32_t i = 0; i < hdr.links_count; i++) {
        if (!in_bounds(links[i].url_offset, links[i].url_len, hdr.urls_len)) {
            fprintf(stderr, "HATA: LINK_URL sinir disi\n");
            goto out;
        }
    }

    printf("KDL1 OK | gen=%u y1=%u vp=%u h=%u | %zu B | cmds=%u hits=%u links=%u | seals=0x%x\n",
           r->generation, r->is_static_y1, hdr.viewport_width, hdr.content_height,
           sz, hdr.cmds_count, hdr.hits_count, hdr.links_count, (unsigned)seals);
    if (show_sample && hdr.links_count > 0) {
        printf("  [link 0] ");
        fwrite(urls + links[0].url_offset, 1, links[0].url_len, stdout);
        fputc('\n', stdout);
    }
    ok = 1;

out:
    munmap((void *)map, sz);
    return ok ? 0 : -1;
}

int main(int argc, char **argv) {
    const char *reader_bin = (argc > 1) ? argv[1] : "src/kirginc-reader/kirginc-reader";
    const char *target = (argc > 2) ? argv[2] : "/tmp/ornek.html";

    signal(SIGPIPE, SIG_IGN);

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        perror("socketpair");
        return 1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (pid == 0) {
        close(sv[0]);
        int fl = fcntl(sv[1], F_GETFD);
        if (fl >= 0) (void)fcntl(sv[1], F_SETFD, fl & ~FD_CLOEXEC);
        char fd_str[16];
        snprintf(fd_str, sizeof(fd_str), "%d", sv[1]);
        char *cargv[] = { (char *)reader_bin, (char *)"--ipc-fd", fd_str, NULL };
        execv(reader_bin, cargv);
        _exit(127);
    }
    close(sv[1]);
    int sock = sv[0];

    static uint8_t buf[IPC_MAX_CTRL_PAYLOAD + 1u];
    ipc_frame_hdr_t hdr;
    int mfd = -1;
    int rc = 1;
    uint32_t seq = 1u;

    /* 1. HELLO el sikismasi */
    ipc_hello_t hello = {
        (uint16_t)IPC_V1_PROTO_MAJOR, (uint16_t)IPC_V1_PROTO_MINOR,
        IPC_CAP_DISPLAY_LIST_V1 | IPC_CAP_SET_VISIBLE | IPC_CAP_CAPTURE_Y1,
        42u, 0u
    };
    if (ipc_send(sock, IPC_MSG_HELLO, seq++, &hello, (uint32_t)sizeof(hello)) != 0 ||
        ipc_recv(sock, &hdr, buf, IPC_MAX_CTRL_PAYLOAD, &mfd) <= 0 ||
        hdr.msg_type != IPC_MSG_HELLO || hdr.payload_len < sizeof(ipc_hello_t)) {
        fprintf(stderr, "HATA: HELLO basarisiz\n");
        goto done;
    }
    if (mfd >= 0) { close(mfd); mfd = -1; }
    ipc_hello_t rhello;
    memcpy(&rhello, buf, sizeof(rhello));
    printf("HELLO OK | proto=%u.%u surec_id=%u cap=0x%x\n",
           rhello.proto_major, rhello.proto_minor, rhello.surec_id, rhello.cap_mask);

    /* 2. SET_VIEWPORT (800x600) + LOAD_URL */
    ipc_viewport_t vp800 = { 800u, 600u };
    if (ipc_send(sock, IPC_MSG_SET_VIEWPORT, seq++, &vp800, (uint32_t)sizeof(vp800)) != 0) goto done;
    if (ipc_send(sock, IPC_MSG_LOAD_URL, seq++, target, (uint32_t)strlen(target)) != 0) goto done;

    int saw_dl = 0;
    for (;;) {
        if (ipc_recv(sock, &hdr, buf, IPC_MAX_CTRL_PAYLOAD, &mfd) <= 0) {
            fprintf(stderr, "HATA: IPC erken kapandi\n");
            goto done;
        }
        if (hdr.msg_type == IPC_MSG_TITLE_CHANGED) {
            printf("TITLE: %s\n", (char *)buf);
        } else if (hdr.msg_type == IPC_MSG_URL_CHANGED) {
            printf("URL: %s\n", (char *)buf);
        } else if (hdr.msg_type == IPC_MSG_DISPLAY_LIST_READY) {
            ipc_display_list_ready_t r;
            if (mfd < 0 || hdr.payload_len < sizeof(r)) {
                fprintf(stderr, "HATA: DISPLAY_LIST_READY eksik fd/payload\n");
                goto done;
            }
            memcpy(&r, buf, sizeof(r));
            if (validate_dl_memfd(mfd, &r, 0, 800u, 1) != 0) goto done;
            close(mfd);
            mfd = -1;
            saw_dl = 1;
        } else if (hdr.msg_type == IPC_MSG_LOAD_FINISHED) {
            break;
        } else if (hdr.msg_type == IPC_MSG_LOAD_ERROR || hdr.msg_type == IPC_MSG_CERT_ERROR) {
            fprintf(stderr, "HATA: Yukleme hatasi (%u): %s\n", hdr.msg_type, (char *)buf);
            goto done;
        }
        if (mfd >= 0) { close(mfd); mfd = -1; }
    }
    if (!saw_dl) {
        fprintf(stderr, "HATA: DISPLAY_LIST_READY gelmedi\n");
        goto done;
    }

    /* 3. SCROLL + SET_VISIBLE(0) + CAPTURE_REQUEST (Y1) */
    ipc_scroll_t sc = { 120u };
    ipc_set_visible_t vis = { 0u, { 0, 0, 0 } };
    if (ipc_send(sock, IPC_MSG_SCROLL, seq++, &sc, (uint32_t)sizeof(sc)) != 0 ||
        ipc_send(sock, IPC_MSG_SET_VISIBLE, seq++, &vis, (uint32_t)sizeof(vis)) != 0 ||
        ipc_send(sock, IPC_MSG_CAPTURE_REQUEST, seq++, NULL, 0u) != 0) {
        goto done;
    }
    if (ipc_recv(sock, &hdr, buf, IPC_MAX_CTRL_PAYLOAD, &mfd) <= 0 ||
        hdr.msg_type != IPC_MSG_DISPLAY_LIST_READY || mfd < 0) {
        fprintf(stderr, "HATA: CAPTURE_REQUEST yaniti gecersiz\n");
        goto done;
    }
    ipc_display_list_ready_t r_y1;
    memcpy(&r_y1, buf, sizeof(r_y1));
    if (validate_dl_memfd(mfd, &r_y1, 1, 800u, 0) != 0) goto done;
    close(mfd);
    mfd = -1;

    /* 4. Reflow testi: SET_VIEWPORT (480x600) */
    ipc_viewport_t vp480 = { 480u, 600u };
    if (ipc_send(sock, IPC_MSG_SET_VIEWPORT, seq++, &vp480, (uint32_t)sizeof(vp480)) != 0) goto done;
    if (ipc_recv(sock, &hdr, buf, IPC_MAX_CTRL_PAYLOAD, &mfd) <= 0 ||
        hdr.msg_type != IPC_MSG_DISPLAY_LIST_READY || mfd < 0) {
        fprintf(stderr, "HATA: reflow yaniti gecersiz\n");
        goto done;
    }
    ipc_display_list_ready_t r_ref;
    memcpy(&r_ref, buf, sizeof(r_ref));
    if (validate_dl_memfd(mfd, &r_ref, 0, 480u, 0) != 0) goto done;
    close(mfd);
    mfd = -1;

    rc = 0;

done:
    if (mfd >= 0) close(mfd);
    close(sock);
    int wstatus = 0;
    waitpid(pid, &wstatus, 0);
    if (rc == 0 && (!WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0)) {
        fprintf(stderr, "HATA: kirginc-reader beklenmeyen cikis (status=%d)\n", wstatus);
        rc = 1;
    }
    if (rc == 0) printf("IPC + KDL1 + memfd DOGRULAMA BASARILI.\n");
    return rc;
}
