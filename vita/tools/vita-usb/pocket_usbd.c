/*
 * Pocket Vita USB — macOS / Linux Host Daemon (pocket-vita-usbd)
 *
 * Built directly on libusb-1.0 (no libusb-compat-0.1, zero usb_reset() calls):
 * - Drives stateless, short-packet-framed request/response transactions with
 *   pocket-usb.skprx (054c:0f01), recovering automatically across PS Vita
 *   suspend/resume, cable unplug/replug, app crashes to LiveArea, and daemon restarts.
 * - Bridges local <share>/pocket-vita/<TITLE_ID>/ command/status/capture files
 *   for VitaUsbClient and <share>/ proxy file access for guest asset caches.
 * - Supports kernel-level app kill, launch, and LiveArea SELF staging even when
 *   no user-space process is running on the PS Vita.
 */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <libusb.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "pocket_usb_wire.h"

#define HOST_DMA_CAP 16384u

static volatile sig_atomic_t g_quit = 0;
static uint32_t g_seq = 1;
static char g_share_dir[PATH_MAX];
static char g_title_id[16] = "P25BFE5E2";
static char g_dev_dir[PATH_MAX];

static uint8_t g_tx_buf[HOST_DMA_CAP];
static uint8_t g_rx_buf[HOST_DMA_CAP];

static char     g_sent_req_id[64];
static char     g_sent_session[64];
static uint64_t g_last_kernel_write_ms = 0;
static int      g_last_app_alive = -1;

static void on_signal(int sig) {
    (void)sig;
    g_quit = 1;
}

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void sleep_ms(uint32_t ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000u;
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    nanosleep(&ts, NULL);
}

static int mkdir_p(const char *dir) {
    char tmp[PATH_MAX];
    size_t len = strlen(dir);
    if (len == 0 || len >= sizeof(tmp)) return -1;
    memcpy(tmp, dir, len + 1);
    if (tmp[len - 1] == '/' && len > 1) tmp[len - 1] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
    return 0;
}

static int mkdir_parent_of(const char *filepath) {
    char tmp[PATH_MAX];
    size_t len = strlen(filepath);
    if (len == 0 || len >= sizeof(tmp)) return -1;
    memcpy(tmp, filepath, len + 1);
    char *slash = strrchr(tmp, '/');
    if (!slash || slash == tmp) return 0;
    *slash = '\0';
    return mkdir_p(tmp);
}

static int atomic_write_file(const char *dst_path, const void *data, size_t len) {
    char tmp_path[PATH_MAX];
    static unsigned int s_nonce = 1;
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp-usbd-%u-%u", dst_path, (unsigned)getpid(), s_nonce++);
    if (n <= 0 || n >= (int)sizeof(tmp_path)) return -1;
    mkdir_parent_of(dst_path);

    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;

    const uint8_t *ptr = (const uint8_t *)data;
    size_t left = len;
    while (left > 0) {
        ssize_t w = write(fd, ptr, left);
        if (w < 0) {
            if (errno == EINTR) continue;
            close(fd);
            unlink(tmp_path);
            return -1;
        }
        ptr += (size_t)w;
        left -= (size_t)w;
    }
    close(fd);
    if (rename(tmp_path, dst_path) != 0) {
        unlink(tmp_path);
        return -1;
    }
    return 0;
}

static ssize_t read_small_file(const char *path, char *out, size_t cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    size_t total = 0;
    while (total < cap) {
        ssize_t r = read(fd, out + total, cap - total);
        if (r < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        if (r == 0) break;
        total += (size_t)r;
    }
    close(fd);
    return (ssize_t)total;
}

/* Minimal JSON string field reader for top-level `"key":"value"` */
static int json_get_str(const char *json, size_t json_len, const char *key, char *out, size_t out_cap) {
    char pat[96];
    int pn = snprintf(pat, sizeof(pat), "\"%s\"", key);
    if (pn <= 0 || pn >= (int)sizeof(pat) || out_cap == 0) return 0;
    out[0] = '\0';

    const char *end = json + json_len;
    const char *cur = json;
    while (cur + pn < end) {
        const char *hit = (const char *)memchr(cur, '"', (size_t)(end - cur));
        if (!hit || hit + pn >= end) break;
        if (memcmp(hit, pat, (size_t)pn) == 0) {
            const char *p = hit + pn;
            while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
            if (p < end && *p == ':') {
                p++;
                while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
                if (p < end && *p == '"') {
                    p++;
                    size_t idx = 0;
                    while (p < end && *p != '"' && idx + 1 < out_cap) {
                        if (*p == '\\' && p + 1 < end) p++;
                        out[idx++] = *p++;
                    }
                    if (p < end && *p == '"') {
                        out[idx] = '\0';
                        return 1;
                    }
                }
            }
        }
        cur = hit + 1;
    }
    return 0;
}

static int json_get_u32(const char *json, size_t json_len, const char *key, uint32_t *out_val) {
    char pat[96];
    int pn = snprintf(pat, sizeof(pat), "\"%s\"", key);
    if (pn <= 0 || pn >= (int)sizeof(pat)) return 0;

    const char *end = json + json_len;
    const char *cur = json;
    while (cur + pn < end) {
        const char *hit = (const char *)memchr(cur, '"', (size_t)(end - cur));
        if (!hit || hit + pn >= end) break;
        if (memcmp(hit, pat, (size_t)pn) == 0) {
            const char *p = hit + pn;
            while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
            if (p < end && *p == ':') {
                p++;
                while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
                if (p < end && isdigit((unsigned char)*p)) {
                    unsigned long v = 0;
                    while (p < end && isdigit((unsigned char)*p)) {
                        v = v * 10ul + (unsigned long)(*p - '0');
                        p++;
                    }
                    *out_val = (uint32_t)v;
                    return 1;
                }
            }
        }
        cur = hit + 1;
    }
    return 0;
}

static int resolve_safe_share_path(const char *rel, size_t rel_len, char *out_full, size_t cap) {
    if (rel_len == 0 || rel_len >= 255) return -1;
    while (rel_len > 0 && (rel[0] == '/' || rel[0] == '\\')) {
        rel++;
        rel_len--;
    }
    if (rel_len == 0) return -1;

    char clean[256];
    for (size_t i = 0; i < rel_len; i++) {
        char c = rel[i];
        if (c == '\0') return -1;
        clean[i] = (c == '\\') ? '/' : c;
    }
    clean[rel_len] = '\0';

    /* Reject any '..' path segment */
    const char *seg = clean;
    while (*seg) {
        const char *slash = strchr(seg, '/');
        size_t slen = slash ? (size_t)(slash - seg) : strlen(seg);
        if (slen == 2 && seg[0] == '.' && seg[1] == '.') return -1;
        if (!slash) break;
        seg = slash + 1;
    }

    int n = snprintf(out_full, cap, "%s/%s", g_share_dir, clean);
    if (n <= 0 || (size_t)n >= cap) return -1;
    return 0;
}

/* -------------------------------------------------------------------------
 * Framed USB Bulk Exchange over libusb-1.0 (zero usb_reset)
 * ------------------------------------------------------------------------- */

static int usb_exchange(
    libusb_device_handle *dev,
    uint8_t op,
    uint8_t flags,
    uint32_t arg0,
    uint32_t arg1,
    const void *payload,
    uint32_t payload_len,
    PocketUsbHdr *resp_hdr_out,
    uint8_t **resp_payload_out,
    unsigned int timeout_ms
) {
    if (payload_len > POCKET_USB_MAX_CHUNK) return LIBUSB_ERROR_INVALID_PARAM;

    uint32_t seq = g_seq++;
    if (g_seq == 0) g_seq = 1;

    PocketUsbHdr *hdr = (PocketUsbHdr *)g_tx_buf;
    hdr->magic = POCKET_USB_WIRE_MAGIC;
    hdr->seq = seq;
    hdr->op = op;
    hdr->flags = flags;
    hdr->status = 0;
    hdr->len = payload_len;
    hdr->arg0 = arg0;
    hdr->arg1 = arg1;

    if (payload_len > 0 && payload) {
        memcpy(g_tx_buf + sizeof(PocketUsbHdr), payload, payload_len);
    }
    uint32_t wire_len = pocket_usb_wire_size(payload_len);
    if (wire_len > sizeof(PocketUsbHdr) + payload_len) {
        memset(g_tx_buf + sizeof(PocketUsbHdr) + payload_len, 0, wire_len - (sizeof(PocketUsbHdr) + payload_len));
    }

    int transferred = 0;
    int r = libusb_bulk_transfer(dev, POCKET_USB_EP_OUT, g_tx_buf, (int)wire_len, &transferred, timeout_ms);
    if (r == LIBUSB_ERROR_PIPE) {
        libusb_clear_halt(dev, POCKET_USB_EP_OUT);
        r = libusb_bulk_transfer(dev, POCKET_USB_EP_OUT, g_tx_buf, (int)wire_len, &transferred, timeout_ms);
    }
    if (r != 0 || transferred != (int)wire_len) {
        return r != 0 ? r : LIBUSB_ERROR_IO;
    }

    /* Read matching reply (retry once if a stale packet with an older seq was in flight) */
    for (int attempt = 0; attempt < 2; attempt++) {
        int got = 0;
        r = libusb_bulk_transfer(dev, POCKET_USB_EP_IN, g_rx_buf, (int)HOST_DMA_CAP, &got, timeout_ms);
        if (r == LIBUSB_ERROR_PIPE) {
            libusb_clear_halt(dev, POCKET_USB_EP_IN);
            r = libusb_bulk_transfer(dev, POCKET_USB_EP_IN, g_rx_buf, (int)HOST_DMA_CAP, &got, timeout_ms);
        }
        if (r != 0) return r;
        if (got < (int)sizeof(PocketUsbHdr)) continue;

        PocketUsbHdr *rh = (PocketUsbHdr *)g_rx_buf;
        if (rh->magic != POCKET_USB_WIRE_MAGIC || rh->len > POCKET_USB_MAX_CHUNK ||
            (int)(sizeof(PocketUsbHdr) + rh->len) > got) {
            continue;
        }
        if (rh->seq != seq) {
            continue;
        }
        *resp_hdr_out = *rh;
        *resp_payload_out = g_rx_buf + sizeof(PocketUsbHdr);
        return 0;
    }
    return LIBUSB_ERROR_IO;
}

static int stream_payload_file_to_vita(
    libusb_device_handle *dev,
    const char *cmd_json,
    uint32_t cmd_json_len,
    const char *payload_path,
    uint32_t expected_size,
    uint8_t commit_flags
) {
    int fd = -1;
    if (expected_size > 0) {
        fd = open(payload_path, O_RDONLY);
        if (fd < 0) return -1;
    }

    PocketUsbHdr rh;
    uint8_t *rp = NULL;
    int r = usb_exchange(dev, PUSB_OP_CMD_BEGIN, 0, expected_size, 0, cmd_json, cmd_json_len, &rh, &rp, 2500);
    if (r != 0 || rh.status != PUSB_OK) {
        if (fd >= 0) close(fd);
        return -1;
    }

    uint64_t fnv = pocket_usb_fnv1a64_init();
    uint32_t offset = 0;
    static uint8_t chunk[POCKET_USB_MAX_CHUNK];

    while (offset < expected_size) {
        uint32_t want = expected_size - offset;
        if (want > POCKET_USB_MAX_CHUNK) want = POCKET_USB_MAX_CHUNK;
        ssize_t n = read(fd, chunk, want);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            close(fd);
            return -1;
        }
        r = usb_exchange(dev, PUSB_OP_CMD_DATA, 0, offset, 0, chunk, (uint32_t)n, &rh, &rp, 4000);
        if (r != 0 || rh.status != PUSB_OK) {
            close(fd);
            return -1;
        }
        fnv = pocket_usb_fnv1a64_step(fnv, chunk, (uint32_t)n);
        offset += (uint32_t)n;
    }
    if (fd >= 0) close(fd);

    r = usb_exchange(
        dev,
        PUSB_OP_CMD_COMMIT,
        commit_flags,
        (uint32_t)(fnv & 0xFFFFFFFFULL),
        (uint32_t)(fnv >> 32),
        NULL,
        0,
        &rh,
        &rp,
        4000
    );
    if (r != 0 || rh.status != PUSB_OK) {
        return -1;
    }
    return 0;
}

/* -------------------------------------------------------------------------
 * Pull Completed Command Reply & Capture Pixels from Vita
 * ------------------------------------------------------------------------- */

static int pull_device_reply(libusb_device_handle *dev, uint32_t pixels_len) {
    PocketUsbHdr rh;
    uint8_t *rp = NULL;

    /* 1. Pull receipt JSON first so we know the request id */
    int r = usb_exchange(dev, PUSB_OP_PULL_REPLY, 0, 0, 0, NULL, 0, &rh, &rp, 2500);
    if (r != 0 || rh.status != PUSB_OK || rh.len == 0 || rh.len > POCKET_USB_MAX_CONTROL) {
        return -1;
    }

    char receipt_json[POCKET_USB_MAX_CONTROL + 1];
    uint32_t json_len = rh.len;
    memcpy(receipt_json, rp, json_len);
    receipt_json[json_len] = '\0';

    char req_id[64];
    if (!json_get_str(receipt_json, json_len, "id", req_id, sizeof(req_id)) || req_id[0] == '\0') {
        strcpy(req_id, "menu-capture");
    }

    /* 2. If capture pixels exist, pull all chunks and publish <id>.rgba BEFORE <id>.json */
    uint32_t total_px = rh.arg1 > 0 ? rh.arg1 : pixels_len;
    if (total_px > 0 && total_px <= 16u * 1024u * 1024u) {
        uint8_t *px_buf = (uint8_t *)malloc(total_px);
        if (!px_buf) return -1;
        uint32_t off = 0;
        while (off < total_px) {
            r = usb_exchange(dev, PUSB_OP_PULL_REPLY, 0, 1, off, NULL, 0, &rh, &rp, 3000);
            if (r != 0 || rh.status != PUSB_OK || rh.len == 0) {
                free(px_buf);
                return -1;
            }
            uint32_t clen = rh.len;
            if (off + clen > total_px) clen = total_px - off;
            memcpy(px_buf + off, rp, clen);
            off += clen;
        }
        char rgba_path[PATH_MAX];
        snprintf(rgba_path, sizeof(rgba_path), "%s/%s.rgba", g_dev_dir, req_id);
        if (atomic_write_file(rgba_path, px_buf, total_px) != 0) {
            free(px_buf);
            return -1;
        }
        free(px_buf);
    }

    /* 3. Publish <id>.json atomically, then ACK reply on Vita */
    char json_path[PATH_MAX];
    snprintf(json_path, sizeof(json_path), "%s/%s.json", g_dev_dir, req_id);
    if (atomic_write_file(json_path, receipt_json, json_len) != 0) {
        return -1;
    }

    usb_exchange(dev, PUSB_OP_ACK_REPLY, 0, 0, 0, NULL, 0, &rh, &rp, 2000);
    return 0;
}

/* -------------------------------------------------------------------------
 * Serve Device->Host Proxy Request (CHAN_PROXY)
 * ------------------------------------------------------------------------- */

static int serve_device_proxy(libusb_device_handle *dev) {
    PocketUsbHdr rh;
    uint8_t *rp = NULL;
    int r = usb_exchange(dev, PUSB_OP_PROXY_PULL, 0, 0, 0, NULL, 0, &rh, &rp, 2000);
    if (r != 0 || rh.status != PUSB_OK || rh.len < sizeof(PocketUsbProxyWireReq)) {
        return -1;
    }

    PocketUsbProxyWireReq wreq;
    memcpy(&wreq, rp, sizeof(wreq));
    if (sizeof(PocketUsbProxyWireReq) + wreq.path_len + wreq.data_len > rh.len) {
        return -1;
    }

    const char *rel_path = (const char *)(rp + sizeof(PocketUsbProxyWireReq));
    const uint8_t *wdata = rp + sizeof(PocketUsbProxyWireReq) + wreq.path_len;

    char full_path[PATH_MAX];
    if (resolve_safe_share_path(rel_path, wreq.path_len, full_path, sizeof(full_path)) != 0) {
        usb_exchange(dev, PUSB_OP_PROXY_END, 0, wreq.req_id, 0, NULL, 0, &rh, &rp, 2000);
        return 0;
    }

    uint16_t end_status = PUSB_OK;
    uint32_t end_arg1 = 0;

    if (wreq.proxy_op == PUSB_PROXY_READ) {
        int fd = open(full_path, O_RDONLY);
        if (fd < 0) {
            end_status = (errno == ENOENT) ? PUSB_ERR_NOT_FOUND : PUSB_ERR_IO;
        } else {
            static uint8_t chunk[POCKET_USB_MAX_CHUNK];
            for (;;) {
                ssize_t n = read(fd, chunk, sizeof(chunk));
                if (n < 0) {
                    if (errno == EINTR) continue;
                    end_status = PUSB_ERR_IO;
                    break;
                }
                if (n == 0) break;
                r = usb_exchange(dev, PUSB_OP_PROXY_DATA, 0, wreq.req_id, 0, chunk, (uint32_t)n, &rh, &rp, 3000);
                if (r != 0 || rh.status != PUSB_OK) {
                    close(fd);
                    return -1;
                }
                end_arg1 += (uint32_t)n;
            }
            close(fd);
        }
    } else if (wreq.proxy_op == PUSB_PROXY_WRITE) {
        if (atomic_write_file(full_path, wdata, wreq.data_len) != 0) {
            end_status = PUSB_ERR_IO;
        } else {
            end_arg1 = wreq.data_len;
        }
    } else if (wreq.proxy_op == PUSB_PROXY_STAT) {
        struct stat st;
        if (stat(full_path, &st) != 0) {
            end_status = PUSB_ERR_NOT_FOUND;
        } else {
            end_arg1 = (uint32_t)st.st_size;
        }
    } else if (wreq.proxy_op == PUSB_PROXY_REMOVE) {
        if (unlink(full_path) != 0 && errno != ENOENT) {
            end_status = PUSB_ERR_IO;
        }
    } else {
        end_status = PUSB_ERR_INVAL;
    }

    /* Send final PROXY_END with status in hdr.status! */
    uint32_t seq = g_seq++;
    if (g_seq == 0) g_seq = 1;
    PocketUsbHdr *hdr = (PocketUsbHdr *)g_tx_buf;
    hdr->magic = POCKET_USB_WIRE_MAGIC;
    hdr->seq = seq;
    hdr->op = PUSB_OP_PROXY_END;
    hdr->flags = 0;
    hdr->status = end_status;
    hdr->len = 0;
    hdr->arg0 = wreq.req_id;
    hdr->arg1 = end_arg1;
    uint32_t wire_len = pocket_usb_wire_size(0);
    memset(g_tx_buf + sizeof(PocketUsbHdr), 0, wire_len - sizeof(PocketUsbHdr));

    int transferred = 0;
    r = libusb_bulk_transfer(dev, POCKET_USB_EP_OUT, g_tx_buf, (int)wire_len, &transferred, 2000);
    if (r == 0) {
        int got = 0;
        libusb_bulk_transfer(dev, POCKET_USB_EP_IN, g_rx_buf, (int)HOST_DMA_CAP, &got, 2000);
    }
    return 0;
}

/* -------------------------------------------------------------------------
 * Kernel-Level App Control Bridge (kernel-req.json -> kernel-resp.json)
 * ------------------------------------------------------------------------- */

static int check_kernel_ctrl_request(libusb_device_handle *dev) {
    char req_path[PATH_MAX];
    snprintf(req_path, sizeof(req_path), "%s/kernel-req.json", g_dev_dir);
    char buf[2048];
    ssize_t n = read_small_file(req_path, buf, sizeof(buf) - 1);
    if (n <= 0) return 0;
    buf[n] = '\0';

    char id[64], op[32];
    json_get_str(buf, (size_t)n, "id", id, sizeof(id));
    json_get_str(buf, (size_t)n, "op", op, sizeof(op));

    uint32_t sub = (strcmp(op, "kill") == 0) ? PUSB_APP_KILL : 0;

    PocketUsbHdr rh;
    uint8_t *rp = NULL;
    int r = usb_exchange(dev, PUSB_OP_APP_CTRL, 0, sub, 0, NULL, 0, &rh, &rp, 5000);
    unlink(req_path);

    char resp[256];
    int ok = (r == 0 && rh.status == PUSB_OK) ? 1 : 0;
    int rn = snprintf(
        resp, sizeof(resp),
        "{\"id\":\"%s\",\"ok\":%s,\"status\":%u,\"result\":%d}\n",
        id, ok ? "true" : "false", r == 0 ? (unsigned)rh.status : 0xFFFFu, r == 0 ? (int)rh.arg0 : r
    );
    char resp_path[PATH_MAX];
    snprintf(resp_path, sizeof(resp_path), "%s/kernel-resp.json", g_dev_dir);
    atomic_write_file(resp_path, resp, (size_t)rn);
    return 1;
}

/* -------------------------------------------------------------------------
 * Main Poll Loop
 * ------------------------------------------------------------------------- */

static int poll_once(libusb_device_handle *dev, int *out_did_work) {
    *out_did_work = 0;

    /* 1. Read local session.json */
    PocketUsbPingReq ping;
    memset(&ping, 0, sizeof(ping));
    strncpy(ping.title_id, g_title_id, sizeof(ping.title_id) - 1);

    char session_path[PATH_MAX];
    snprintf(session_path, sizeof(session_path), "%s/session.json", g_dev_dir);
    char sbuf[512];
    ssize_t sn = read_small_file(session_path, sbuf, sizeof(sbuf) - 1);
    if (sn > 0) {
        sbuf[sn] = '\0';
        json_get_str(sbuf, (size_t)sn, "session", ping.session, sizeof(ping.session));
    }
    if (strcmp(ping.session, g_sent_session) != 0) {
        strncpy(g_sent_session, ping.session, sizeof(g_sent_session) - 1);
        g_sent_req_id[0] = '\0';
    }

    /* 2. Check kernel-direct control requests (kill / launch / LiveArea stage-and-launch) */
    int kr = check_kernel_ctrl_request(dev);
    if (kr < 0) return -1;
    if (kr > 0) *out_did_work = 1;

    /* 3. PING Vita kernel */
    PocketUsbHdr rh;
    uint8_t *rp = NULL;
    int r = usb_exchange(dev, PUSB_OP_PING, 0, 0, 0, &ping, sizeof(ping), &rh, &rp, 900);
    if (r != 0 || rh.status != PUSB_OK || rh.len < sizeof(PocketUsbPongMeta)) {
        return r != 0 ? r : LIBUSB_ERROR_IO;
    }

    PocketUsbPongMeta meta;
    memcpy(&meta, rp, sizeof(meta));
    int app_alive = (meta.state_flags & PUSB_FLAG_APP_ALIVE) ? 1 : 0;

    /* Publish kernel.json health snapshot */
    uint64_t t_ms = monotonic_ms();
    if (app_alive != g_last_app_alive || t_ms - g_last_kernel_write_ms >= 500ULL) {
        g_last_app_alive = app_alive;
        g_last_kernel_write_ms = t_ms;
        char kjson[384];
        int kn = snprintf(
            kjson, sizeof(kjson),
            "{\"version\":1,\"transport\":\"pocket-usb\",\"connected\":true,\"titleId\":\"%s\","
            "\"uptimeMs\":%u,\"appAlive\":%s,\"appAgeMs\":%u,\"appPid\":%u,\"stateFlags\":%u}\n",
            g_title_id, meta.uptime_ms, app_alive ? "true" : "false",
            meta.app_age_ms, meta.app_pid, meta.state_flags
        );
        char kpath[PATH_MAX];
        snprintf(kpath, sizeof(kpath), "%s/kernel.json", g_dev_dir);
        atomic_write_file(kpath, kjson, (size_t)kn);
    }

    /* Publish status.json when user app is alive */
    uint32_t status_len = rh.len - (uint32_t)sizeof(PocketUsbPongMeta);
    if (app_alive && status_len > 0) {
        char st_path[PATH_MAX];
        snprintf(st_path, sizeof(st_path), "%s/status.json", g_dev_dir);
        atomic_write_file(st_path, rp + sizeof(PocketUsbPongMeta), status_len);
    }

    /* 4. Pull any completed command reply / capture first */
    if (meta.state_flags & PUSB_FLAG_REPLY_READY) {
        if (pull_device_reply(dev, meta.reply_pixels_len) == 0) {
            *out_did_work = 1;
        }
    }

    /* 5. Serve any pending device->host proxy request immediately */
    if (meta.state_flags & PUSB_FLAG_PROXY_REQ) {
        if (serve_device_proxy(dev) == 0) {
            *out_did_work = 1;
        }
    }

    /* 6. Push new request.json (+ <id>.payload) if app is alive and command slot is free */
    if (app_alive && !(meta.state_flags & (PUSB_FLAG_CMD_BUSY | PUSB_FLAG_REPLY_READY))) {
        char req_path[PATH_MAX];
        snprintf(req_path, sizeof(req_path), "%s/request.json", g_dev_dir);
        char rbuf[POCKET_USB_MAX_CONTROL + 1];
        ssize_t rn = read_small_file(req_path, rbuf, POCKET_USB_MAX_CONTROL);
        if (rn > 0) {
            rbuf[rn] = '\0';
            char req_id[64], req_sess[64];
            if (json_get_str(rbuf, (size_t)rn, "id", req_id, sizeof(req_id)) &&
                json_get_str(rbuf, (size_t)rn, "session", req_sess, sizeof(req_sess)) &&
                req_id[0] != '\0' && strcmp(req_sess, ping.session) == 0 &&
                strcmp(req_id, g_sent_req_id) != 0) {

                /* Skip if <id>.json receipt already exists on disk */
                char done_path[PATH_MAX];
                snprintf(done_path, sizeof(done_path), "%s/%s.json", g_dev_dir, req_id);
                struct stat dst;
                if (stat(done_path, &dst) != 0) {
                    uint32_t payload_sz = 0;
                    json_get_u32(rbuf, (size_t)rn, "size", &payload_sz);
                    char pay_path[PATH_MAX];
                    snprintf(pay_path, sizeof(pay_path), "%s/%s.payload", g_dev_dir, req_id);

                    int ready = 1;
                    if (payload_sz > 0) {
                        struct stat pst;
                        if (stat(pay_path, &pst) != 0 || (uint32_t)pst.st_size != payload_sz) {
                            ready = 0;
                        }
                    }
                    if (ready) {
                        if (stream_payload_file_to_vita(dev, rbuf, (uint32_t)rn, pay_path, payload_sz, 0) == 0) {
                            strncpy(g_sent_req_id, req_id, sizeof(g_sent_req_id) - 1);
                            *out_did_work = 1;
                        }
                    }
                }
            }
        }
    }

    return 0;
}

static libusb_device_handle *open_live_vita(libusb_context *ctx) {
    libusb_device **list = NULL;
    ssize_t cnt = libusb_get_device_list(ctx, &list);
    if (cnt <= 0 || !list) return NULL;

    libusb_device_handle *chosen = NULL;
    for (ssize_t i = 0; i < cnt; i++) {
        struct libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(list[i], &desc) != 0) continue;
        if (desc.idVendor != POCKET_USB_VID || desc.idProduct != POCKET_USB_PID) continue;

        libusb_device_handle *cand = NULL;
        if (libusb_open(list[i], &cand) != 0 || !cand) continue;

        libusb_set_auto_detach_kernel_driver(cand, 1);
        int active_cfg = 0;
        if (libusb_get_configuration(cand, &active_cfg) != 0 || active_cfg != 1) {
            libusb_set_configuration(cand, 1);
        }
        if (libusb_claim_interface(cand, 0) != 0) {
            libusb_close(cand);
            continue;
        }

        g_last_app_alive = -1;
        g_sent_req_id[0] = '\0';
        int did_work = 0;
        int ok = (poll_once(cand, &did_work) == 0);
        if (!ok) {
            /* Resync endpoint state if a previous host process terminated mid-frame */
            libusb_release_interface(cand, 0);
            if (libusb_set_configuration(cand, 1) == 0) {
                sleep_ms(40);
                if (libusb_claim_interface(cand, 0) == 0) {
                    ok = (poll_once(cand, &did_work) == 0);
                    if (!ok) libusb_release_interface(cand, 0);
                }
            }
        }
        if (ok) {
            uint8_t bus = libusb_get_bus_number(list[i]);
            uint8_t addr = libusb_get_device_address(list[i]);
            fprintf(stderr, "[pocket-vita-usb] Connected to PS Vita (054c:0f01, bus=%u, addr=%u)\n", bus, addr);
            chosen = cand;
            break;
        }
        libusb_close(cand);
    }

    libusb_free_device_list(list, 1);
    return chosen;
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--share") == 0 && i + 1 < argc) {
            strncpy(g_share_dir, argv[++i], sizeof(g_share_dir) - 1);
        } else if (strncmp(argv[i], "--share=", 8) == 0) {
            strncpy(g_share_dir, argv[i] + 8, sizeof(g_share_dir) - 1);
        } else if (strcmp(argv[i], "--title") == 0 && i + 1 < argc) {
            strncpy(g_title_id, argv[++i], sizeof(g_title_id) - 1);
        } else if (strncmp(argv[i], "--title=", 8) == 0) {
            strncpy(g_title_id, argv[i] + 8, sizeof(g_title_id) - 1);
        } else if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
            i++; /* ignore legacy timeout flag */
        } else if (argv[i][0] != '-' && g_share_dir[0] == '\0') {
            strncpy(g_share_dir, argv[i], sizeof(g_share_dir) - 1);
        }
    }

    if (g_share_dir[0] == '\0') {
        fprintf(stderr, "usage: pocket-vita-usbd --share <dir> [--title <TITLE_ID>]\n");
        return 1;
    }

    snprintf(g_dev_dir, sizeof(g_dev_dir), "%s/pocket-vita/%s", g_share_dir, g_title_id);
    mkdir_p(g_dev_dir);

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    libusb_context *ctx = NULL;
    if (libusb_init(&ctx) != 0) {
        fprintf(stderr, "[pocket-vita-usb] libusb_init failed\n");
        return 1;
    }

    libusb_device_handle *dev = NULL;
    int consecutive_timeouts = 0;

    fprintf(stderr, "[pocket-vita-usb] Waiting for PS Vita (054c:0f01), title=%s...\n", g_title_id);

    while (!g_quit) {
        if (!dev) {
            dev = open_live_vita(ctx);
            if (!dev) {
                sleep_ms(250);
                continue;
            }
            consecutive_timeouts = 0;
        }

        int did_work = 0;
        int r = poll_once(dev, &did_work);
        if (r == 0) {
            consecutive_timeouts = 0;
            if (!did_work) {
                sleep_ms(10);
            }
        } else if (r == LIBUSB_ERROR_TIMEOUT) {
            consecutive_timeouts++;
            /* During Vita sleep or temporary busy burst, probe gently without usb_reset! */
            sleep_ms(consecutive_timeouts > 10 ? 250 : 100);
            if (consecutive_timeouts >= 25) {
                libusb_release_interface(dev, 0);
                libusb_close(dev);
                dev = NULL;
                consecutive_timeouts = 0;
            }
        } else if (r == LIBUSB_ERROR_NO_DEVICE || r == LIBUSB_ERROR_IO || r == LIBUSB_ERROR_OTHER) {
            fprintf(stderr, "[pocket-vita-usb] USB link disconnected (%s); awaiting reconnect...\n", libusb_error_name(r));
            libusb_release_interface(dev, 0);
            libusb_close(dev);
            dev = NULL;
            sleep_ms(250);
        } else {
            sleep_ms(100);
        }
    }

    if (dev) {
        libusb_release_interface(dev, 0);
        libusb_close(dev);
    }
    libusb_exit(ctx);
    return 0;
}
