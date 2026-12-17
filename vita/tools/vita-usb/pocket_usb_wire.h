/*
 * Pocket Vita USB — Packet-Framed, Zero-Hook USB 2.0 Bulk Transport
 * Shared wire contract between PS Vita kernel module (pocket_usb.c)
 * and macOS/Linux libusb-1.0 host daemon (pocket_usbd.c).
 */
#ifndef POCKET_USB_WIRE_H
#define POCKET_USB_WIRE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define POCKET_USB_VID          0x054Cu
#define POCKET_USB_PID          0x0F01u
#define POCKET_USB_EP_IN        0x81u   /* Vita -> Host (endp[1]) */
#define POCKET_USB_EP_OUT       0x02u   /* Host -> Vita (endp[2]) */

#define POCKET_USB_DRIVER_NAME  "PocketVitaUsbDriver"
#define POCKET_USB_MODULE_NAME  "PocketVitaUsb"

#define POCKET_USB_WIRE_MAGIC   0x31554B50u /* "PKU1" little-endian */
#define POCKET_USB_API_VERSION  0x00010000u /* v1.0 */

#define POCKET_USB_MAX_CHUNK    15360u
#define POCKET_USB_MAX_STATUS   8192u
#define POCKET_USB_MAX_CONTROL  4096u
#define POCKET_USB_MAX_INLINE   14336u

/* Staging paths on Vita ux0: owned by PocketUsbThread / user worker */
#define POCKET_USB_DEV_DIR      "ux0:/data/pocketjs-dev"
#define POCKET_USB_PAYLOAD_PATH "ux0:/data/pocketjs-dev/usb-payload.bin"
#define POCKET_USB_CAPTURE_PATH "ux0:/data/pocketjs-dev/usb-capture.rgba"

/* Wire opcodes (Host -> Vita request, echoed in Vita -> Host reply) */
enum PocketUsbWireOp {
    PUSB_OP_PING        = 1, /* Heartbeat + live status + pending flags */
    PUSB_OP_CMD_BEGIN   = 2, /* Start command JSON + open payload staging if arg0 > 0 */
    PUSB_OP_CMD_DATA    = 3, /* Stream 32 KiB payload chunk + incremental FNV-1a */
    PUSB_OP_CMD_COMMIT  = 4, /* Verify FNV-1a + size, publish command to user worker */
    PUSB_OP_PULL_REPLY  = 5, /* Pull completed command receipt JSON or capture RGBA chunks */
    PUSB_OP_ACK_REPLY   = 6, /* Retire completed reply + unlink capture staging */
    PUSB_OP_PROXY_PULL  = 7, /* Pull pending device->host proxy request */
    PUSB_OP_PROXY_DATA  = 8, /* Stream host->device proxy response chunk */
    PUSB_OP_PROXY_END   = 9, /* Complete host->device proxy response & wake caller */
    PUSB_OP_APP_CTRL    = 10 /* Kernel-direct kill / launch / emergency slot stage */
};

/* PONG state_flags bits */
#define PUSB_FLAG_APP_ALIVE     (1u << 0)
#define PUSB_FLAG_CMD_BUSY      (1u << 1)
#define PUSB_FLAG_REPLY_READY   (1u << 2)
#define PUSB_FLAG_PROXY_REQ     (1u << 3)

/* Proxy operations (device user thread -> host share directory) */
enum PocketUsbProxyOp {
    PUSB_PROXY_READ   = 1,
    PUSB_PROXY_WRITE  = 2,
    PUSB_PROXY_STAT   = 3,
    PUSB_PROXY_REMOVE = 4
};

/* Kernel-level remote app control sub-operations (PUSB_OP_APP_CTRL) */
enum PocketUsbAppCtrlOp {
    PUSB_APP_KILL = 1
};

/* Wire status codes */
#define PUSB_OK                 0u
#define PUSB_ERR_BAD_MAGIC      0xE001u
#define PUSB_ERR_CHECKSUM       0xE002u
#define PUSB_ERR_IO             0xE003u
#define PUSB_ERR_BUSY           0xE004u
#define PUSB_ERR_STATE          0xE005u
#define PUSB_ERR_NOT_FOUND      0xE006u
#define PUSB_ERR_INVAL          0xE007u

/* 24-byte packet header */
typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t seq;
    uint8_t  op;
    uint8_t  flags;
    uint16_t status;
    uint32_t len;
    uint32_t arg0;
    uint32_t arg1;
} PocketUsbHdr;

/* PUSB_OP_PING request payload (48 bytes) */
typedef struct __attribute__((packed)) {
    char title_id[12];
    char session[36];
} PocketUsbPingReq;

/* PUSB_OP_PING response metadata prefix (32 bytes, followed by status JSON) */
typedef struct __attribute__((packed)) {
    uint32_t uptime_ms;
    uint32_t app_age_ms;
    uint32_t app_pid;
    uint32_t state_flags;
    uint32_t reply_json_len;
    uint32_t reply_pixels_len;
    uint32_t proxy_req_id;
    uint32_t proxy_req_len;
} PocketUsbPongMeta;

/* PUSB_OP_PROXY_PULL response prefix (16 bytes, followed by path + optional write data) */
typedef struct __attribute__((packed)) {
    uint32_t req_id;
    uint32_t proxy_op;
    uint32_t path_len;
    uint32_t data_len;
} PocketUsbProxyWireReq;

/* User-space state struct for pocketUsbGetState (24 bytes) */
typedef struct {
    uint32_t connected;
    uint32_t last_host_ms;
    uint32_t uptime_ms;
    uint32_t rx_packets;
    uint32_t tx_packets;
    char     session[36];
} PocketUsbState;

/* User-space proxy call descriptor (<= 4 syscall args invariant) */
typedef struct {
    uint32_t    proxy_op;
    const char *rel_path;
    uint32_t    rel_path_len;
    const void *write_ptr;
    uint32_t    write_len;
    void       *read_ptr;
    uint32_t    read_cap;
    const char *dst_ux0_path;
    uint32_t    dst_ux0_path_len;
    uint32_t    timeout_ms;
} PocketUsbProxyCall;

/*
 * Short-packet DMA framing invariant:
 * Aligns (24 + payload_len) to 4 bytes, and if the result lands on a 64-byte
 * boundary (covering both USB Full-Speed 64B and USB Hi-Speed 512B max packet sizes),
 * appends 4 pad bytes so every Bulk URB terminates immediately on a short packet
 * without Zero-Length Packet (ZLP) ambiguity.
 */
static inline uint32_t pocket_usb_wire_size(uint32_t payload_len) {
    uint32_t raw = (uint32_t)sizeof(PocketUsbHdr) + payload_len;
    uint32_t aligned = (raw + 3u) & ~3u;
    if ((aligned & 63u) == 0u) {
        aligned += 4u;
    }
    return aligned;
}

static inline uint64_t pocket_usb_fnv1a64_init(void) {
    return 0xcbf29ce484222325ULL;
}

static inline uint64_t pocket_usb_fnv1a64_step(uint64_t h, const uint8_t *data, uint32_t len) {
    uint32_t i;
    for (i = 0; i < len; i++) {
        h ^= (uint64_t)data[i];
        h *= 0x00000100000001b3ULL;
    }
    return h;
}

/* User-space syscalls exported by PocketVitaUsbForUser */
int pocketUsbVersion(void);
int pocketUsbGetState(PocketUsbState *user_out);
int pocketUsbPublishStatus(const char *user_title, const void *user_json, uint32_t json_len);
int pocketUsbPollCommand(void *user_json_out, uint32_t cap, uint32_t *user_payload_len_out, uint32_t timeout_ms);
int pocketUsbPublishReply(const void *user_json, uint32_t json_len, uint32_t pixels_len);
int pocketUsbProxyExchange(const PocketUsbProxyCall *user_call, uint32_t *user_out_len);

#ifdef __cplusplus
}
#endif

#endif /* POCKET_USB_WIRE_H */
