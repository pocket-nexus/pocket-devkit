/*
 * Pocket Vita USB — Zero-Hook Packet-Framed Kernel Driver (pocket-usb.skprx)
 *
 * Replaces legacy 2006 PSP usbhostfs VFS kernel hooks with:
 * - Zero taiHEN SceIofilemgr hooks and zero firmware-private SceSysmem NIDs
 * - Dedicated single-owner SceUdcd Bulk endpoint thread with bounded timeouts
 *   and automatic ksceUdcdReqCancelAll self-healing (no infinite kernel waits)
 * - Short-packet-framed 32 KiB transfers (no 64B/512B ZLP stalls or stream desync)
 * - Kernel-resident app health tracking and remote launch/kill from LiveArea
 * - Direct user-space syscalls (PocketVitaUsbForUser) for status, commands,
 *   GXM framebuffer captures, and bidirectional host share proxy RPC.
 */

#include <psp2kern/types.h>
#include <psp2kern/udcd.h>
#include <psp2kern/appmgr.h>
#include <psp2kern/io/fcntl.h>
#include <psp2kern/io/stat.h>
#include <psp2kern/kernel/modulemgr.h>
#include <psp2kern/kernel/threadmgr.h>
#include <psp2kern/kernel/sysmem.h>
#include <psp2kern/kernel/sysmem/data_transfers.h>
#include <psp2kern/kernel/cpu.h>
#include <psp2kern/kernel/sysclib.h>

#include "pocket_usb_wire.h"

/* 16 KiB power-of-two DMA buffer (strictly within SceUdcd 0x8000 DMA limit and 64B/512B aligned) */
#define DMA_BUF_CAP 16384u
#define FIRST_PKT_CAP 512u

/* Event flag bits */
#define EV_BUS_ATTACH   (1u << 0)
#define EV_BUS_DETACH   (1u << 1)
#define EV_BUS_QUIT     (1u << 2)

#define EV_BULKIN_DONE  (1u << 0)
#define EV_BULKOUT_DONE (1u << 1)
#define EV_TRANS_ABORT  (1u << 2)

#define EV_CMD_READY    (1u << 0)
#define EV_PROXY_DONE   (1u << 0)

enum CmdSlotState {
    CMD_SLOT_NONE      = 0,
    CMD_SLOT_STREAMING = 1,
    CMD_SLOT_READY     = 2,
    CMD_SLOT_CLAIMED   = 3
};

static SceUID g_usb_thid   = -1;
static SceUID g_start_thid = -1;
static int    g_usb_running = 0;

static SceUID g_bus_ev     = -1;
static SceUID g_trans_ev   = -1;
static SceUID g_lock_sema  = -1;
static SceUID g_cmd_ev     = -1;
static SceUID g_proxy_sema = -1;
static SceUID g_proxy_ev   = -1;

static volatile int      g_attached     = 0;
static volatile uint32_t g_last_host_ms = 0;
static volatile uint32_t g_rx_packets   = 0;
static volatile uint32_t g_tx_packets   = 0;
static uint32_t          g_boot_ms      = 0;
static const char       *g_start_cb     = "not-entered";

/* Cacheline-aligned DMA buffers owned exclusively by PocketUsbThread */
static uint8_t g_rx_buf[DMA_BUF_CAP] __attribute__((aligned(64)));
static uint8_t g_tx_buf[DMA_BUF_CAP] __attribute__((aligned(64)));
static SceUdcdDeviceRequest g_bulkin_req;
static SceUdcdDeviceRequest g_bulkout_req;

/* Shared state guarded by g_lock_sema (held only for short memory copies) */
static char     g_host_session[36];
static char     g_app_title[16];
static SceUID   g_app_pid       = -1;
static uint32_t g_app_last_ms   = 0;
static uint32_t g_status_len    = 0;
static char     g_status_json[POCKET_USB_MAX_STATUS];

/* Incoming host->device command slot */
static int      g_cmd_state     = CMD_SLOT_NONE;
static uint32_t g_cmd_json_len  = 0;
static char     g_cmd_json[POCKET_USB_MAX_CONTROL];
static uint32_t g_cmd_expected  = 0;
static uint32_t g_cmd_written   = 0;
static uint64_t g_cmd_fnv       = 0;
static SceUID   g_payload_fd    = -1;

/* Outgoing device->host command reply + optional capture staging */
static int      g_reply_ready      = 0;
static uint32_t g_reply_json_len   = 0;
static uint32_t g_reply_pixels_len = 0;
static char     g_reply_json[POCKET_USB_MAX_CONTROL];

/* Outgoing device->host proxy slot (CHAN_PROXY) */
static int      g_proxy_req_ready  = 0;
static int      g_proxy_active     = 0;
static uint32_t g_proxy_next_id    = 1;
static uint32_t g_proxy_req_id     = 0;
static uint32_t g_proxy_op         = 0;
static uint32_t g_proxy_path_len   = 0;
static uint32_t g_proxy_write_len  = 0;
static char     g_proxy_path[256];
static uint8_t  g_proxy_inline[POCKET_USB_MAX_INLINE];
static int      g_proxy_use_file   = 0;
static char     g_proxy_dst_path[256];
static SceUID   g_proxy_dst_fd     = -1;
static uint16_t g_proxy_resp_code  = PUSB_OK;
static uint32_t g_proxy_resp_len   = 0;

/* Startup diagnostics written to ux0: */
static char g_startup_path[128] = "ux0:/data/pocketjs-dev/usb-driver.json";
static int  g_rec_attempted, g_rec_ctrl, g_rec_mtp, g_rec_act;

static uint32_t now_ms(void) {
    return (uint32_t)((uint64_t)ksceKernelGetSystemTimeWide() / 1000ULL);
}

static int lock_state(uint32_t timeout_ms) {
    if (g_lock_sema < 0) return -1;
    SceUInt wait_us = timeout_ms * 1000u;
    return ksceKernelWaitSema(g_lock_sema, 1, &wait_us);
}

static void unlock_state(void) {
    if (g_lock_sema >= 0) {
        ksceKernelSignalSema(g_lock_sema, 1);
    }
}

static void write_startup_status(const char *stage, int code) {
    char buf[384];
    int n = snprintf(
        buf, sizeof(buf),
        "{\"transport\":\"pocket-usb\",\"stage\":\"%s\",\"code\":%d,\"hex\":\"%08x\","
        "\"startCallback\":\"%s\","
        "\"recovery\":{\"attempted\":%s,\"controller\":%d,\"mtp\":%d,\"activate\":%d}}\n",
        stage, code, (unsigned int)code, g_start_cb,
        g_rec_attempted ? "true" : "false",
        g_rec_ctrl, g_rec_mtp, g_rec_act
    );
    if (n <= 0 || n >= (int)sizeof(buf)) return;
    ksceIoMkdir(POCKET_USB_DEV_DIR, 0777);
    SceUID fd = ksceIoOpen(g_startup_path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd >= 0) {
        ksceIoWrite(fd, buf, (SceSize)n);
        ksceIoClose(fd);
    }
}

/* -------------------------------------------------------------------------
 * SceUdcd Descriptors (054c:0f01, Bulk IN 0x81, Bulk OUT 0x02)
 * ------------------------------------------------------------------------- */

static SceUdcdDeviceDescriptor g_devdesc_hi = {
    .bLength = 18,
    .bDescriptorType = 0x01,
    .bcdUSB = 0x200,
    .bDeviceClass = 0,
    .bDeviceSubClass = 0,
    .bDeviceProtocol = 0,
    .bMaxPacketSize0 = 64,
    .idVendor = 0,
    .idProduct = 0,
    .bcdDevice = 0x200,
    .iManufacturer = 0,
    .iProduct = 0,
    .iSerialNumber = 0,
    .bNumConfigurations = 1
};

static SceUdcdConfigDescriptor g_confdesc_hi = {
    .bLength = 9,
    .bDescriptorType = 2,
    .wTotalLength = (9 + 9 + (2 * 7)),
    .bNumInterfaces = 1,
    .bConfigurationValue = 1,
    .iConfiguration = 0,
    .bmAttributes = 0xC0,
    .bMaxPower = 0
};

static SceUdcdInterfaceDescriptor g_interdesc_hi[2] = {{
    .bLength = 9,
    .bDescriptorType = 4,
    .bInterfaceNumber = 0,
    .bAlternateSetting = 0,
    .bNumEndpoints = 2,
    .bInterfaceClass = 0xFF,
    .bInterfaceSubClass = 0x01,
    .bInterfaceProtocol = 0xFF,
    .iInterface = 1
}, {0}};

static SceUdcdEndpointDescriptor g_endpdesc_hi[3] = {
    {
        .bLength = 7,
        .bDescriptorType = 5,
        .bEndpointAddress = POCKET_USB_EP_IN,
        .bmAttributes = 2,
        .wMaxPacketSize = 512,
        .bInterval = 0
    },
    {
        .bLength = 7,
        .bDescriptorType = 5,
        .bEndpointAddress = POCKET_USB_EP_OUT,
        .bmAttributes = 2,
        .wMaxPacketSize = 512,
        .bInterval = 0
    },
    {0}
};

static SceUdcdDeviceDescriptor g_devdesc_full = {
    .bLength = 18,
    .bDescriptorType = 0x01,
    .bcdUSB = 0x200,
    .bDeviceClass = 0,
    .bDeviceSubClass = 0,
    .bDeviceProtocol = 0,
    .bMaxPacketSize0 = 64,
    .idVendor = 0,
    .idProduct = 0,
    .bcdDevice = 0x200,
    .iManufacturer = 0,
    .iProduct = 0,
    .iSerialNumber = 0,
    .bNumConfigurations = 1
};

static SceUdcdConfigDescriptor g_confdesc_full = {
    .bLength = 9,
    .bDescriptorType = 2,
    .wTotalLength = (9 + 9 + (2 * 7)),
    .bNumInterfaces = 1,
    .bConfigurationValue = 1,
    .iConfiguration = 0,
    .bmAttributes = 0xC0,
    .bMaxPower = 0
};

static SceUdcdInterfaceDescriptor g_interdesc_full[2] = {{
    .bLength = 9,
    .bDescriptorType = 4,
    .bInterfaceNumber = 0,
    .bAlternateSetting = 0,
    .bNumEndpoints = 2,
    .bInterfaceClass = 0xFF,
    .bInterfaceSubClass = 0x01,
    .bInterfaceProtocol = 0xFF,
    .iInterface = 1
}, {0}};

static SceUdcdEndpointDescriptor g_endpdesc_full[3] = {
    {
        .bLength = 7,
        .bDescriptorType = 5,
        .bEndpointAddress = POCKET_USB_EP_IN,
        .bmAttributes = 2,
        .wMaxPacketSize = 64,
        .bInterval = 0
    },
    {
        .bLength = 7,
        .bDescriptorType = 5,
        .bEndpointAddress = POCKET_USB_EP_OUT,
        .bmAttributes = 2,
        .wMaxPacketSize = 64,
        .bInterval = 0
    },
    {0}
};

static SceUdcdStringDescriptor g_strdesc[2] = {
    {
        .bLength = 8,
        .bDescriptorType = 3,
        .bString = { 'P', 'K', 'T' }
    },
    {0}
};

static SceUdcdEndpoint g_endp[3] = {
    { 0x00, 0, 0, 0 },
    { 0x80, 1, 0, 0 },
    { 0x00, 2, 0, 0 }
};

static SceUdcdInterface g_intp = {
    .expectNumber = -1,
    .interfaceNumber = 0,
    .numInterfaces = 1
};

static SceUdcdInterfaceSettings g_settings_hi, g_settings_full;
static SceUdcdConfiguration g_config_hi, g_config_full;
static SceUdcdDriver g_driver;

static void on_bulkin_done(SceUdcdDeviceRequest *req) {
    if (g_trans_ev >= 0) {
        ksceKernelSetEventFlag(g_trans_ev, EV_BULKIN_DONE);
    }
}

static void on_bulkout_done(SceUdcdDeviceRequest *req) {
    if (g_trans_ev >= 0) {
        ksceKernelSetEventFlag(g_trans_ev, EV_BULKOUT_DONE);
    }
}

static int udcd_recv_ctl(int arg1, int arg2, SceUdcdEP0DeviceRequest *req, void *user_data) {
    return 0;
}

static int udcd_change_setting(int interfaceNumber, int alternateSetting, int bus) {
    return 0;
}

static int udcd_attach(int usb_version, void *user_data) {
    g_attached = 1;
    if (g_bus_ev >= 0) {
        ksceKernelSetEventFlag(g_bus_ev, EV_BUS_ATTACH);
    }
    return 0;
}

static void udcd_detach(void *user_data) {
    g_attached = 0;
    ksceUdcdReqCancelAll(&g_endp[1]);
    ksceUdcdReqCancelAll(&g_endp[2]);
    if (g_trans_ev >= 0) {
        ksceKernelSetEventFlag(g_trans_ev, EV_TRANS_ABORT);
    }
    if (g_bus_ev >= 0) {
        ksceKernelSetEventFlag(g_bus_ev, EV_BUS_DETACH);
    }
}

/* -------------------------------------------------------------------------
 * Bounded USB Bulk Frame I/O (exclusively called on PocketUsbThread)
 * ------------------------------------------------------------------------- */

static void cancel_and_drain_ep(SceUdcdEndpoint *ep, unsigned int done_bit) {
    ksceUdcdReqCancelAll(ep);
    if (g_trans_ev >= 0) {
        unsigned int out_bits = 0;
        SceUInt drain_us = 25 * 1000u;
        ksceKernelWaitEventFlag(
            g_trans_ev,
            done_bit,
            SCE_EVENT_WAITOR | SCE_EVENT_WAITCLEAR,
            &out_bits,
            &drain_us
        );
    }
}

static int wait_bulkout_bounded(void) {
    unsigned int bits = 0;
    while (g_attached) {
        unsigned int qbits = 0;
        SceUInt zero_us = 0;
        if (ksceKernelWaitEventFlag(g_bus_ev, EV_BUS_QUIT, SCE_EVENT_WAITOR, &qbits, &zero_us) == 0 &&
            (qbits & EV_BUS_QUIT)) {
            return -107;
        }
        SceUInt slice_us = 250 * 1000u;
        int r = ksceKernelWaitEventFlag(
            g_trans_ev,
            EV_BULKOUT_DONE | EV_TRANS_ABORT,
            SCE_EVENT_WAITOR | SCE_EVENT_WAITCLEAR,
            &bits,
            &slice_us
        );
        if (r == 0 && (bits & EV_TRANS_ABORT)) {
            return -107;
        }
        if (r == 0 && (bits & EV_BULKOUT_DONE)) {
            return 0;
        }
    }
    return -107;
}

static int usb_recv_frame(uint32_t *out_len) {
    *out_len = 0;
    if (!g_attached) return -1;

    /* Step 1: Arm a single 512B Hi-Speed packet receive without cancelling on idle */
    ksceKernelDcacheInvalidateRange(g_rx_buf, FIRST_PKT_CAP);
    memset(&g_bulkout_req, 0, sizeof(g_bulkout_req));
    g_bulkout_req.endpoint = &g_endp[2];
    g_bulkout_req.data = g_rx_buf;
    g_bulkout_req.size = (int)FIRST_PKT_CAP;
    g_bulkout_req.onComplete = on_bulkout_done;

    ksceKernelClearEventFlag(g_trans_ev, ~(EV_BULKOUT_DONE | EV_TRANS_ABORT));
    int r = ksceUdcdReqRecv(&g_bulkout_req);
    if (r < 0) {
        write_startup_status("req-recv-err", r);
        ksceKernelDelayThread(50 * 1000u);
        return r;
    }

    if (wait_bulkout_bounded() != 0) {
        cancel_and_drain_ep(&g_endp[2], EV_BULKOUT_DONE);
        return -107;
    }
    if (g_bulkout_req.returnCode != 0 || g_bulkout_req.transmitted < (int)sizeof(PocketUsbHdr)) {
        return -5;
    }
    ksceKernelDcacheInvalidateRange(g_rx_buf, FIRST_PKT_CAP);

    uint32_t got = (uint32_t)g_bulkout_req.transmitted;
    const PocketUsbHdr *hdr = (const PocketUsbHdr *)g_rx_buf;
    if (hdr->magic != POCKET_USB_WIRE_MAGIC || hdr->len > POCKET_USB_MAX_CHUNK) {
        return -5;
    }

    uint32_t wire_total = pocket_usb_wire_size(hdr->len);
    if (wire_total > DMA_BUF_CAP) {
        return -5;
    }

    /* Step 2: If frame spans multiple 512B packets, read the exact remaining byte count */
    if (wire_total > got) {
        uint32_t rem = wire_total - got;
        if (got != FIRST_PKT_CAP || FIRST_PKT_CAP + rem > DMA_BUF_CAP) {
            return -5;
        }
        uint32_t inv_rem = (rem + 63u) & ~63u;
        ksceKernelDcacheInvalidateRange(g_rx_buf + FIRST_PKT_CAP, inv_rem);
        memset(&g_bulkout_req, 0, sizeof(g_bulkout_req));
        g_bulkout_req.endpoint = &g_endp[2];
        g_bulkout_req.data = g_rx_buf + FIRST_PKT_CAP;
        g_bulkout_req.size = (int)rem;
        g_bulkout_req.onComplete = on_bulkout_done;

        ksceKernelClearEventFlag(g_trans_ev, ~(EV_BULKOUT_DONE | EV_TRANS_ABORT));
        r = ksceUdcdReqRecv(&g_bulkout_req);
        if (r < 0) {
            write_startup_status("req-recv2-err", r);
            return r;
        }
        SceUInt body_us = 1500 * 1000u;
        unsigned int bits = 0;
        r = ksceKernelWaitEventFlag(
            g_trans_ev,
            EV_BULKOUT_DONE | EV_TRANS_ABORT,
            SCE_EVENT_WAITOR | SCE_EVENT_WAITCLEAR,
            &bits,
            &body_us
        );
        if (r < 0 || (bits & EV_TRANS_ABORT) || !(bits & EV_BULKOUT_DONE)) {
            cancel_and_drain_ep(&g_endp[2], EV_BULKOUT_DONE);
            return -110;
        }
        if (g_bulkout_req.returnCode != 0 || (uint32_t)g_bulkout_req.transmitted != rem) {
            return -5;
        }
        ksceKernelDcacheInvalidateRange(g_rx_buf + FIRST_PKT_CAP, inv_rem);
        got += rem;
    }

    *out_len = got;
    g_rx_packets++;
    return 0;
}

static int usb_send_reply(
    uint32_t seq,
    uint8_t op,
    uint16_t status,
    uint32_t arg0,
    uint32_t arg1,
    uint32_t payload_len,
    uint32_t timeout_us
) {
    if (!g_attached) return -1;
    if (payload_len > POCKET_USB_MAX_CHUNK) payload_len = POCKET_USB_MAX_CHUNK;

    PocketUsbHdr *hdr = (PocketUsbHdr *)g_tx_buf;
    hdr->magic = POCKET_USB_WIRE_MAGIC;
    hdr->seq = seq;
    hdr->op = op;
    hdr->flags = 0;
    hdr->status = status;
    hdr->len = payload_len;
    hdr->arg0 = arg0;
    hdr->arg1 = arg1;

    uint32_t wire_len = pocket_usb_wire_size(payload_len);
    if (wire_len > sizeof(PocketUsbHdr) + payload_len) {
        memset(g_tx_buf + sizeof(PocketUsbHdr) + payload_len, 0, wire_len - (sizeof(PocketUsbHdr) + payload_len));
    }
    uint32_t clean_len = (wire_len + 63u) & ~63u;
    ksceKernelDcacheCleanRange(g_tx_buf, clean_len);

    memset(&g_bulkin_req, 0, sizeof(g_bulkin_req));
    g_bulkin_req.endpoint = &g_endp[1];
    g_bulkin_req.data = g_tx_buf;
    g_bulkin_req.size = (int)wire_len;
    g_bulkin_req.onComplete = on_bulkin_done;

    ksceKernelClearEventFlag(g_trans_ev, ~(EV_BULKIN_DONE | EV_TRANS_ABORT));
    int r = ksceUdcdReqSend(&g_bulkin_req);
    if (r < 0) {
        write_startup_status("req-send-err", r);
        return r;
    }

    unsigned int bits = 0;
    SceUInt wait_us = timeout_us;
    r = ksceKernelWaitEventFlag(
        g_trans_ev,
        EV_BULKIN_DONE | EV_TRANS_ABORT,
        SCE_EVENT_WAITOR | SCE_EVENT_WAITCLEAR,
        &bits,
        &wait_us
    );
    if (r < 0 || (bits & EV_TRANS_ABORT) || !(bits & EV_BULKIN_DONE)) {
        cancel_and_drain_ep(&g_endp[1], EV_BULKIN_DONE);
        return -110;
    }
    if (g_bulkin_req.returnCode != 0) {
        return -5;
    }
    g_tx_packets++;
    return 0;
}

static void close_payload_fd(void) {
    if (g_payload_fd >= 0) {
        ksceIoClose(g_payload_fd);
        g_payload_fd = -1;
    }
}

static void close_proxy_dst_fd(void) {
    if (g_proxy_dst_fd >= 0) {
        ksceIoClose(g_proxy_dst_fd);
        g_proxy_dst_fd = -1;
    }
}

/* -------------------------------------------------------------------------
 * Wire Command Handlers (executed exclusively on PocketUsbThread)
 * ------------------------------------------------------------------------- */

static void handle_ping(const PocketUsbHdr *req, const uint8_t *payload) {
    uint32_t t_now = now_ms();
    g_last_host_ms = t_now;

    PocketUsbPingReq ping;
    memset(&ping, 0, sizeof(ping));
    if (req->len >= sizeof(PocketUsbPingReq)) {
        memcpy(&ping, payload, sizeof(PocketUsbPingReq));
        ping.title_id[sizeof(ping.title_id) - 1] = '\0';
        ping.session[sizeof(ping.session) - 1] = '\0';
    }

    uint8_t *out_payload = g_tx_buf + sizeof(PocketUsbHdr);
    PocketUsbPongMeta *meta = (PocketUsbPongMeta *)out_payload;
    memset(meta, 0, sizeof(*meta));
    meta->uptime_ms = t_now - g_boot_ms;

    uint32_t status_copy_len = 0;

    if (lock_state(50) == 0) {
        if (ping.session[0] != '\0' && strcmp(g_host_session, ping.session) != 0) {
            strncpy(g_host_session, ping.session, sizeof(g_host_session) - 1);
            g_host_session[sizeof(g_host_session) - 1] = '\0';
            /* New host session: drop any unpulled reply or half-streamed upload */
            close_payload_fd();
            g_cmd_state = CMD_SLOT_NONE;
            g_reply_ready = 0;
        }

        uint32_t age = (g_app_last_ms != 0 && t_now >= g_app_last_ms) ? (t_now - g_app_last_ms) : 0xFFFFFFFFu;
        int alive = (g_app_last_ms != 0 && age <= 3500u) ? 1 : 0;
        meta->app_age_ms = age;
        meta->app_pid = (g_app_pid > 0) ? (uint32_t)g_app_pid : 0u;

        uint32_t flags = 0;
        if (alive) flags |= PUSB_FLAG_APP_ALIVE;
        if (g_cmd_state != CMD_SLOT_NONE) flags |= PUSB_FLAG_CMD_BUSY;
        if (g_reply_ready) {
            flags |= PUSB_FLAG_REPLY_READY;
            meta->reply_json_len = g_reply_json_len;
            meta->reply_pixels_len = g_reply_pixels_len;
        }
        if (g_proxy_req_ready) {
            flags |= PUSB_FLAG_PROXY_REQ;
            meta->proxy_req_id = g_proxy_req_id;
            meta->proxy_req_len = (uint32_t)sizeof(PocketUsbProxyWireReq) + g_proxy_path_len + g_proxy_write_len;
        }
        meta->state_flags = flags;

        if (alive && g_status_len > 0 &&
            (ping.title_id[0] == '\0' || g_app_title[0] == '\0' || strcmp(ping.title_id, g_app_title) == 0)) {
            status_copy_len = g_status_len;
            if (status_copy_len > POCKET_USB_MAX_STATUS) status_copy_len = POCKET_USB_MAX_STATUS;
            memcpy(out_payload + sizeof(PocketUsbPongMeta), g_status_json, status_copy_len);
        }
        unlock_state();
    }

    usb_send_reply(
        req->seq,
        PUSB_OP_PING,
        PUSB_OK,
        meta->state_flags,
        meta->app_pid,
        (uint32_t)sizeof(PocketUsbPongMeta) + status_copy_len,
        500 * 1000u
    );
}

static void handle_cmd_begin(const PocketUsbHdr *req, const uint8_t *payload) {
    if (req->len == 0 || req->len > POCKET_USB_MAX_CONTROL) {
        usb_send_reply(req->seq, PUSB_OP_CMD_BEGIN, PUSB_ERR_INVAL, 0, 0, 0, 500 * 1000u);
        return;
    }
    close_payload_fd();

    SceUID new_fd = -1;
    if (req->arg0 > 0) {
        ksceIoMkdir(POCKET_USB_DEV_DIR, 0777);
        new_fd = ksceIoOpen(POCKET_USB_PAYLOAD_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
        if (new_fd < 0) {
            usb_send_reply(req->seq, PUSB_OP_CMD_BEGIN, PUSB_ERR_IO, (uint32_t)new_fd, 0, 0, 500 * 1000u);
            return;
        }
    }

    if (lock_state(100) != 0) {
        if (new_fd >= 0) ksceIoClose(new_fd);
        usb_send_reply(req->seq, PUSB_OP_CMD_BEGIN, PUSB_ERR_BUSY, 0, 0, 0, 500 * 1000u);
        return;
    }

    memcpy(g_cmd_json, payload, req->len);
    g_cmd_json_len = req->len;
    g_cmd_expected = req->arg0;
    g_cmd_written = 0;
    g_cmd_fnv = pocket_usb_fnv1a64_init();
    g_payload_fd = new_fd;
    g_cmd_state = CMD_SLOT_STREAMING;
    g_reply_ready = 0;
    unlock_state();

    usb_send_reply(req->seq, PUSB_OP_CMD_BEGIN, PUSB_OK, req->arg0, 0, 0, 500 * 1000u);
}

static void handle_cmd_data(const PocketUsbHdr *req, const uint8_t *payload) {
    if (g_cmd_state != CMD_SLOT_STREAMING || g_payload_fd < 0 || req->arg0 != g_cmd_written ||
        req->len == 0 || g_cmd_written + req->len > g_cmd_expected) {
        usb_send_reply(req->seq, PUSB_OP_CMD_DATA, PUSB_ERR_STATE, g_cmd_written, 0, 0, 500 * 1000u);
        return;
    }
    int w = ksceIoWrite(g_payload_fd, payload, req->len);
    if (w != (int)req->len) {
        close_payload_fd();
        g_cmd_state = CMD_SLOT_NONE;
        usb_send_reply(req->seq, PUSB_OP_CMD_DATA, PUSB_ERR_IO, (uint32_t)w, 0, 0, 500 * 1000u);
        return;
    }
    g_cmd_fnv = pocket_usb_fnv1a64_step(g_cmd_fnv, payload, req->len);
    g_cmd_written += req->len;
    usb_send_reply(req->seq, PUSB_OP_CMD_DATA, PUSB_OK, g_cmd_written, 0, 0, 500 * 1000u);
}

static void handle_cmd_commit(const PocketUsbHdr *req) {
    close_payload_fd();
    if (g_cmd_state != CMD_SLOT_STREAMING || g_cmd_written != g_cmd_expected) {
        g_cmd_state = CMD_SLOT_NONE;
        usb_send_reply(req->seq, PUSB_OP_CMD_COMMIT, PUSB_ERR_STATE, g_cmd_written, g_cmd_expected, 0, 500 * 1000u);
        return;
    }
    if (g_cmd_expected > 0) {
        uint64_t expected_fnv = ((uint64_t)req->arg0) | (((uint64_t)req->arg1) << 32);
        if (g_cmd_fnv != expected_fnv) {
            ksceIoRemove(POCKET_USB_PAYLOAD_PATH);
            g_cmd_state = CMD_SLOT_NONE;
            usb_send_reply(req->seq, PUSB_OP_CMD_COMMIT, PUSB_ERR_CHECKSUM, (uint32_t)g_cmd_fnv, (uint32_t)(g_cmd_fnv >> 32), 0, 500 * 1000u);
            return;
        }
    }
    /* arg0 == 1 in flags means kernel-only staging (do not queue for user worker) */
    if (req->flags & 1u) {
        if (lock_state(100) == 0) {
            g_cmd_state = CMD_SLOT_NONE;
            unlock_state();
        }
        usb_send_reply(req->seq, PUSB_OP_CMD_COMMIT, PUSB_OK, g_cmd_written, 0, 0, 500 * 1000u);
        return;
    }

    if (lock_state(100) == 0) {
        g_cmd_state = CMD_SLOT_READY;
        unlock_state();
    }
    if (g_cmd_ev >= 0) {
        ksceKernelSetEventFlag(g_cmd_ev, EV_CMD_READY);
    }
    usb_send_reply(req->seq, PUSB_OP_CMD_COMMIT, PUSB_OK, g_cmd_written, 0, 0, 500 * 1000u);
}

static void handle_pull_reply(const PocketUsbHdr *req) {
    uint8_t *out = g_tx_buf + sizeof(PocketUsbHdr);
    if (!g_reply_ready) {
        usb_send_reply(req->seq, PUSB_OP_PULL_REPLY, PUSB_ERR_STATE, 0, 0, 0, 500 * 1000u);
        return;
    }
    if (req->arg0 == 0) {
        /* Part 0: receipt JSON */
        uint32_t len = 0;
        if (lock_state(50) == 0) {
            len = g_reply_json_len;
            if (len > POCKET_USB_MAX_CONTROL) len = POCKET_USB_MAX_CONTROL;
            memcpy(out, g_reply_json, len);
            unlock_state();
        }
        usb_send_reply(req->seq, PUSB_OP_PULL_REPLY, PUSB_OK, 0, g_reply_pixels_len, len, 500 * 1000u);
    } else {
        /* Part 1: capture RGBA chunk at offset arg1 */
        uint32_t offset = req->arg1;
        if (offset >= g_reply_pixels_len) {
            usb_send_reply(req->seq, PUSB_OP_PULL_REPLY, PUSB_OK, 1, offset, 0, 500 * 1000u);
            return;
        }
        uint32_t want = g_reply_pixels_len - offset;
        if (want > POCKET_USB_MAX_CHUNK) want = POCKET_USB_MAX_CHUNK;
        SceUID fd = ksceIoOpen(POCKET_USB_CAPTURE_PATH, SCE_O_RDONLY, 0);
        if (fd < 0) {
            usb_send_reply(req->seq, PUSB_OP_PULL_REPLY, PUSB_ERR_IO, (uint32_t)fd, offset, 0, 500 * 1000u);
            return;
        }
        ksceIoLseek(fd, (SceOff)offset, SCE_SEEK_SET);
        int n = ksceIoRead(fd, out, want);
        ksceIoClose(fd);
        if (n < 0) {
            usb_send_reply(req->seq, PUSB_OP_PULL_REPLY, PUSB_ERR_IO, (uint32_t)n, offset, 0, 500 * 1000u);
            return;
        }
        usb_send_reply(req->seq, PUSB_OP_PULL_REPLY, PUSB_OK, 1, offset, (uint32_t)n, 500 * 1000u);
    }
}

static void handle_ack_reply(const PocketUsbHdr *req) {
    if (lock_state(50) == 0) {
        g_reply_ready = 0;
        g_reply_json_len = 0;
        g_reply_pixels_len = 0;
        if (g_cmd_state == CMD_SLOT_CLAIMED) {
            g_cmd_state = CMD_SLOT_NONE;
        }
        unlock_state();
    }
    ksceIoRemove(POCKET_USB_CAPTURE_PATH);
    usb_send_reply(req->seq, PUSB_OP_ACK_REPLY, PUSB_OK, 0, 0, 0, 500 * 1000u);
}

static void handle_proxy_pull(const PocketUsbHdr *req) {
    uint8_t *out = g_tx_buf + sizeof(PocketUsbHdr);
    uint32_t total = 0;
    uint16_t code = PUSB_ERR_STATE;

    if (lock_state(50) == 0) {
        if (g_proxy_req_ready && g_proxy_active) {
            PocketUsbProxyWireReq *w = (PocketUsbProxyWireReq *)out;
            w->req_id = g_proxy_req_id;
            w->proxy_op = g_proxy_op;
            w->path_len = g_proxy_path_len;
            w->data_len = g_proxy_write_len;
            uint32_t off = (uint32_t)sizeof(PocketUsbProxyWireReq);
            memcpy(out + off, g_proxy_path, g_proxy_path_len);
            off += g_proxy_path_len;
            if (g_proxy_write_len > 0 && off + g_proxy_write_len <= POCKET_USB_MAX_CHUNK) {
                memcpy(out + off, g_proxy_inline, g_proxy_write_len);
                off += g_proxy_write_len;
            }
            total = off;
            g_proxy_req_ready = 0;
            g_proxy_resp_len = 0;
            g_proxy_resp_code = PUSB_OK;
            code = PUSB_OK;
        }
        unlock_state();
    }
    usb_send_reply(req->seq, PUSB_OP_PROXY_PULL, code, g_proxy_req_id, 0, total, 500 * 1000u);
}

static void handle_proxy_data(const PocketUsbHdr *req, const uint8_t *payload) {
    if (!g_proxy_active || req->arg0 != g_proxy_req_id) {
        usb_send_reply(req->seq, PUSB_OP_PROXY_DATA, PUSB_ERR_STATE, 0, 0, 0, 500 * 1000u);
        return;
    }
    if (g_proxy_use_file) {
        if (g_proxy_dst_fd < 0) {
            g_proxy_dst_fd = ksceIoOpen(g_proxy_dst_path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
            if (g_proxy_dst_fd < 0) {
                g_proxy_resp_code = PUSB_ERR_IO;
                usb_send_reply(req->seq, PUSB_OP_PROXY_DATA, PUSB_ERR_IO, (uint32_t)g_proxy_dst_fd, 0, 0, 500 * 1000u);
                return;
            }
        }
        if (req->len > 0) {
            int w = ksceIoWrite(g_proxy_dst_fd, payload, req->len);
            if (w != (int)req->len) {
                g_proxy_resp_code = PUSB_ERR_IO;
                close_proxy_dst_fd();
                usb_send_reply(req->seq, PUSB_OP_PROXY_DATA, PUSB_ERR_IO, (uint32_t)w, 0, 0, 500 * 1000u);
                return;
            }
            g_proxy_resp_len += req->len;
        }
    } else {
        if (g_proxy_resp_len + req->len <= POCKET_USB_MAX_INLINE) {
            memcpy(g_proxy_inline + g_proxy_resp_len, payload, req->len);
            g_proxy_resp_len += req->len;
        } else {
            g_proxy_resp_code = PUSB_ERR_INVAL;
        }
    }
    usb_send_reply(req->seq, PUSB_OP_PROXY_DATA, PUSB_OK, g_proxy_resp_len, 0, 0, 500 * 1000u);
}

static void handle_proxy_end(const PocketUsbHdr *req) {
    close_proxy_dst_fd();
    if (lock_state(50) == 0) {
        if (g_proxy_active && req->arg0 == g_proxy_req_id) {
            if (req->status != PUSB_OK) {
                g_proxy_resp_code = req->status;
            } else if (g_proxy_op == PUSB_PROXY_STAT) {
                g_proxy_resp_len = req->arg1;
            } else if (g_proxy_use_file && g_proxy_resp_len == 0 && g_proxy_resp_code == PUSB_OK) {
                /* Zero-byte file read */
                SceUID fd = ksceIoOpen(g_proxy_dst_path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
                if (fd >= 0) ksceIoClose(fd);
            }
            if (g_proxy_ev >= 0) {
                ksceKernelSetEventFlag(g_proxy_ev, EV_PROXY_DONE);
            }
        }
        unlock_state();
    }
    usb_send_reply(req->seq, PUSB_OP_PROXY_END, PUSB_OK, g_proxy_resp_len, 0, 0, 500 * 1000u);
}

static void handle_app_ctrl(const PocketUsbHdr *req) {
    if (req->arg0 != PUSB_APP_KILL) {
        usb_send_reply(req->seq, PUSB_OP_APP_CTRL, PUSB_ERR_INVAL, 0, 0, 0, 500 * 1000u);
        return;
    }
    int rc = 0;
    SceUID pid = g_app_pid;
    if (pid > 0) {
        rc = ksceAppMgrKillProcess(pid);
        g_app_last_ms = 0;
        g_app_pid = -1;
    }
    uint16_t st = (rc >= 0) ? PUSB_OK : PUSB_ERR_IO;
    usb_send_reply(req->seq, PUSB_OP_APP_CTRL, st, (uint32_t)rc, 0, 0, 500 * 1000u);
}

/* -------------------------------------------------------------------------
 * PocketUsbThread + SceUdcd Lifecycle
 * ------------------------------------------------------------------------- */

static int pocket_usb_thread(SceSize args, void *argp) {
    while (1) {
        unsigned int bus_bits = 0;
        if (!g_attached) {
            SceUInt idle_us = 250 * 1000u;
            ksceKernelWaitEventFlag(
                g_bus_ev,
                EV_BUS_ATTACH | EV_BUS_QUIT,
                SCE_EVENT_WAITOR | SCE_EVENT_WAITCLEAR,
                &bus_bits,
                &idle_us
            );
            if (bus_bits & EV_BUS_QUIT) break;
            if (!g_attached) continue;
        } else {
            SceUInt zero_us = 0;
            if (ksceKernelWaitEventFlag(g_bus_ev, EV_BUS_QUIT, SCE_EVENT_WAITOR | SCE_EVENT_WAITCLEAR, &bus_bits, &zero_us) == 0 &&
                (bus_bits & EV_BUS_QUIT)) {
                break;
            }
        }

        uint32_t got = 0;
        int r = usb_recv_frame(&got);
        if (r < 0 || got < sizeof(PocketUsbHdr)) {
            continue;
        }

        const PocketUsbHdr *hdr = (const PocketUsbHdr *)g_rx_buf;
        if (hdr->magic != POCKET_USB_WIRE_MAGIC || hdr->len > POCKET_USB_MAX_CHUNK ||
            sizeof(PocketUsbHdr) + hdr->len > got) {
            continue;
        }
        const uint8_t *payload = g_rx_buf + sizeof(PocketUsbHdr);

        switch (hdr->op) {
            case PUSB_OP_PING:
                handle_ping(hdr, payload);
                break;
            case PUSB_OP_CMD_BEGIN:
                handle_cmd_begin(hdr, payload);
                break;
            case PUSB_OP_CMD_DATA:
                handle_cmd_data(hdr, payload);
                break;
            case PUSB_OP_CMD_COMMIT:
                handle_cmd_commit(hdr);
                break;
            case PUSB_OP_PULL_REPLY:
                handle_pull_reply(hdr);
                break;
            case PUSB_OP_ACK_REPLY:
                handle_ack_reply(hdr);
                break;
            case PUSB_OP_PROXY_PULL:
                handle_proxy_pull(hdr);
                break;
            case PUSB_OP_PROXY_DATA:
                handle_proxy_data(hdr, payload);
                break;
            case PUSB_OP_PROXY_END:
                handle_proxy_end(hdr);
                break;
            case PUSB_OP_APP_CTRL:
                handle_app_ctrl(hdr);
                break;
            default:
                usb_send_reply(hdr->seq, hdr->op, PUSB_ERR_INVAL, 0, 0, 0, 300 * 1000u);
                break;
        }
    }
    return 0;
}

static int drv_stop(int size, void *p, void *user_data);

static int drv_start(int size, void *p, void *user_data) {
    int ret;
    g_start_cb = "events";

    g_bus_ev = ksceKernelCreateEventFlag("PocketUsbBusEv", 0x1000, 0, NULL);
    if (g_bus_ev < 0) { ret = g_bus_ev; goto fail; }

    g_trans_ev = ksceKernelCreateEventFlag("PocketUsbTransEv", 0x1000, 0, NULL);
    if (g_trans_ev < 0) { ret = g_trans_ev; goto fail; }

    g_cmd_ev = ksceKernelCreateEventFlag("PocketUsbCmdEv", 0x1000, 0, NULL);
    if (g_cmd_ev < 0) { ret = g_cmd_ev; goto fail; }

    g_proxy_ev = ksceKernelCreateEventFlag("PocketUsbProxyEv", 0x1000, 0, NULL);
    if (g_proxy_ev < 0) { ret = g_proxy_ev; goto fail; }

    g_lock_sema = ksceKernelCreateSema("PocketUsbLock", 0, 1, 1, NULL);
    if (g_lock_sema < 0) { ret = g_lock_sema; goto fail; }

    g_proxy_sema = ksceKernelCreateSema("PocketUsbProxyLock", 0, 1, 1, NULL);
    if (g_proxy_sema < 0) { ret = g_proxy_sema; goto fail; }

    g_start_cb = "thread-create";
    g_usb_thid = ksceKernelCreateThread("PocketUsbThread", pocket_usb_thread, 0x64, 0x10000, 0, 0, NULL);
    if (g_usb_thid < 0) { ret = g_usb_thid; goto fail; }

    g_start_cb = "thread-start";
    ret = ksceKernelStartThread(g_usb_thid, 0, NULL);
    if (ret < 0) goto fail;

    g_usb_running = 1;
    g_start_cb = "ready";
    return 0;

fail:
    drv_stop(0, NULL, NULL);
    return ret;
}

static int drv_stop(int size, void *p, void *user_data) {
    close_payload_fd();
    close_proxy_dst_fd();

    if (g_usb_thid >= 0) {
        if (g_usb_running) {
            g_attached = 0;
            if (g_bus_ev >= 0) ksceKernelSetEventFlag(g_bus_ev, EV_BUS_QUIT);
            if (g_trans_ev >= 0) ksceKernelSetEventFlag(g_trans_ev, EV_TRANS_ABORT);
            ksceUdcdReqCancelAll(&g_endp[1]);
            ksceUdcdReqCancelAll(&g_endp[2]);
            SceUInt wait_us = 500 * 1000u;
            ksceKernelWaitThreadEnd(g_usb_thid, NULL, &wait_us);
        }
        ksceKernelDeleteThread(g_usb_thid);
        g_usb_thid = -1;
        g_usb_running = 0;
    }
    if (g_proxy_sema >= 0) { ksceKernelDeleteSema(g_proxy_sema); g_proxy_sema = -1; }
    if (g_lock_sema >= 0)  { ksceKernelDeleteSema(g_lock_sema);  g_lock_sema = -1; }
    if (g_proxy_ev >= 0)   { ksceKernelDeleteEventFlag(g_proxy_ev); g_proxy_ev = -1; }
    if (g_cmd_ev >= 0)     { ksceKernelDeleteEventFlag(g_cmd_ev);   g_cmd_ev = -1; }
    if (g_trans_ev >= 0)   { ksceKernelDeleteEventFlag(g_trans_ev); g_trans_ev = -1; }
    if (g_bus_ev >= 0)     { ksceKernelDeleteEventFlag(g_bus_ev);   g_bus_ev = -1; }
    return 0;
}

static void init_udcd_driver(void) {
    g_interdesc_hi[0].endpoints = g_endpdesc_hi;
    g_interdesc_full[0].endpoints = g_endpdesc_full;
    g_settings_hi = (SceUdcdInterfaceSettings){ g_interdesc_hi, 0, 1 };
    g_settings_full = (SceUdcdInterfaceSettings){ g_interdesc_full, 0, 1 };
    g_confdesc_hi.settings = &g_settings_hi;
    g_confdesc_full.settings = &g_settings_full;
    g_config_hi = (SceUdcdConfiguration){ &g_confdesc_hi, &g_settings_hi, g_interdesc_hi, g_endpdesc_hi };
    g_config_full = (SceUdcdConfiguration){ &g_confdesc_full, &g_settings_full, g_interdesc_full, g_endpdesc_full };

    memset(&g_driver, 0, sizeof(g_driver));
    g_driver.driverName = POCKET_USB_DRIVER_NAME;
    g_driver.numEndpoints = 3;
    g_driver.endpoints = g_endp;
    g_driver.interface = &g_intp;
    g_driver.descriptor_hi = &g_devdesc_hi;
    g_driver.configuration_hi = &g_config_hi;
    g_driver.descriptor = &g_devdesc_full;
    g_driver.configuration = &g_config_full;
    g_driver.stringDescriptors = g_strdesc;
    g_driver.stringDescriptorProduct = &g_strdesc[0];
    g_driver.stringDescriptorSerial = &g_strdesc[0];
    g_driver.processRequest = udcd_recv_ctl;
    g_driver.changeSetting = udcd_change_setting;
    g_driver.attach = udcd_attach;
    g_driver.detach = udcd_detach;
    g_driver.configure = NULL;
    g_driver.start = drv_start;
    g_driver.stop = drv_stop;
}

static int startup_failed(const char *stage, int code) {
    ksceUdcdDeactivate();
    ksceUdcdStop(POCKET_USB_DRIVER_NAME, 0, NULL);
    ksceUdcdStop("USBDeviceControllerDriver", 0, NULL);
    ksceUdcdUnregister(&g_driver);
    g_rec_attempted = 1;
    g_rec_ctrl = ksceUdcdStart("USBDeviceControllerDriver", 0, NULL);
    g_rec_mtp = ksceUdcdStart("USB_MTP_Driver", 0, NULL);
    g_rec_act = ksceUdcdActivate(0x4E4);
    write_startup_status(stage, code);
    return code;
}

static int activate_pocket_usb(void) {
    init_udcd_driver();

    int ret = ksceUdcdRegister(&g_driver);
    write_startup_status("register", ret);
    if (ret < 0) return ret;

    ret = ksceUdcdDeactivate();
    write_startup_status("deactivate", ret);
    if (ret < 0 && ret != (int)SCE_UDCD_ERROR_INVALID_ARGUMENT) {
        ksceUdcdUnregister(&g_driver);
        return ret;
    }

    ksceUdcdStop("USB_MTP_Driver", 0, NULL);
    ksceUdcdStop("USBPSPCommunicationDriver", 0, NULL);
    ksceUdcdStop("USBSerDriver", 0, NULL);
    ksceUdcdStop("USBHostFSDriver", 0, NULL);
    ksceUdcdStop("USBDeviceControllerDriver", 0, NULL);

    /* Hold D+ low for 300ms so Apple Silicon XHCI debounces a clean USB2 disconnect */
    ksceKernelDelayThread(300 * 1000u);

    ret = ksceUdcdStart("USBDeviceControllerDriver", 0, NULL);
    write_startup_status("controller-start", ret);
    if (ret < 0) return startup_failed("controller-start", ret);

    ret = ksceUdcdStart(POCKET_USB_DRIVER_NAME, 0, NULL);
    write_startup_status("driver-start", ret);
    if (ret < 0) return startup_failed("driver-start", ret);

    ret = ksceUdcdActivate(POCKET_USB_PID);
    write_startup_status("activate", ret);
    if (ret < 0) return startup_failed("activate", ret);

    /* Non-blocking ready: PocketUsbThread is active and answers Host PINGs across any cable/sleep state */
    write_startup_status("ready", 0);
    return 0;
}

static int start_thread(SceSize args, void *argp) {
    ksceKernelDelayThread(100 * 1000u);
    int res = activate_pocket_usb();
    return ksceKernelExitDeleteThread(res);
}

/* -------------------------------------------------------------------------
 * Exported User-Space Syscalls (PocketVitaUsbForUser, <= 4 args each)
 * ------------------------------------------------------------------------- */

int pocketUsbVersion(void) {
    return (int)POCKET_USB_API_VERSION;
}

int pocketUsbGetState(PocketUsbState *user_out) {
    if (!user_out) return -22;
    uint32_t state;
    ENTER_SYSCALL(state);

    PocketUsbState snap;
    memset(&snap, 0, sizeof(snap));
    uint32_t t_now = now_ms();
    uint32_t last = g_last_host_ms;
    snap.connected = (g_attached && last != 0 && (t_now - last) <= 3000u) ? 1u : 0u;
    snap.last_host_ms = last;
    snap.uptime_ms = t_now - g_boot_ms;
    snap.rx_packets = g_rx_packets;
    snap.tx_packets = g_tx_packets;
    if (lock_state(20) == 0) {
        memcpy(snap.session, g_host_session, sizeof(snap.session));
        unlock_state();
    }

    int rc = ksceKernelCopyToUser(user_out, &snap, sizeof(snap));
    EXIT_SYSCALL(state);
    return rc;
}

int pocketUsbPublishStatus(const char *user_title, const void *user_json, uint32_t json_len) {
    if (!user_json || json_len == 0 || json_len > POCKET_USB_MAX_STATUS) return -22;
    SceUID caller_pid = ksceKernelGetProcessId();
    uint32_t state;
    ENTER_SYSCALL(state);

    char title_buf[16];
    memset(title_buf, 0, sizeof(title_buf));
    if (user_title) {
        ksceKernelCopyFromUser(title_buf, user_title, 15);
        title_buf[15] = '\0';
    }

    int rc = lock_state(50);
    if (rc == 0) {
        rc = ksceKernelCopyFromUser(g_status_json, user_json, json_len);
        if (rc == 0) {
            if (g_app_pid != -1 && g_app_pid != caller_pid && g_cmd_state == CMD_SLOT_CLAIMED) {
                /* Previous user process exited via sceAppMgrLoadExec after claiming
                   a command without publishing a final reply. */
                close_payload_fd();
                g_cmd_state = CMD_SLOT_NONE;
                g_reply_ready = 0;
            }
            g_status_len = json_len;
            g_app_pid = caller_pid;
            g_app_last_ms = now_ms();
            if (title_buf[0] != '\0') {
                memcpy(g_app_title, title_buf, sizeof(g_app_title));
            }
        }
        unlock_state();
    }

    EXIT_SYSCALL(state);
    return rc;
}

int pocketUsbPollCommand(void *user_json_out, uint32_t cap, uint32_t *user_payload_len_out, uint32_t timeout_ms) {
    if (!user_json_out || cap == 0) return -22;
    uint32_t state;
    ENTER_SYSCALL(state);

    if (g_cmd_state != CMD_SLOT_READY && timeout_ms > 0 && g_cmd_ev >= 0) {
        unsigned int bits = 0;
        uint32_t clamped_ms = timeout_ms > 250u ? 250u : timeout_ms;
        SceUInt wait_us = clamped_ms * 1000u;
        ksceKernelWaitEventFlag(g_cmd_ev, EV_CMD_READY, SCE_EVENT_WAITOR | SCE_EVENT_WAITCLEAR, &bits, &wait_us);
    }

    int out_len = 0;
    uint32_t payload_len = 0;

    if (lock_state(50) == 0) {
        if (g_cmd_state == CMD_SLOT_READY) {
            if (g_cmd_json_len <= cap) {
                if (ksceKernelCopyToUser(user_json_out, g_cmd_json, g_cmd_json_len) == 0) {
                    out_len = (int)g_cmd_json_len;
                    payload_len = g_cmd_expected;
                    g_cmd_state = CMD_SLOT_CLAIMED;
                } else {
                    out_len = -14;
                }
            } else {
                out_len = -28;
            }
        }
        unlock_state();
    }

    if (out_len > 0 && user_payload_len_out) {
        ksceKernelCopyToUser(user_payload_len_out, &payload_len, sizeof(payload_len));
    }

    EXIT_SYSCALL(state);
    return out_len;
}

int pocketUsbPublishReply(const void *user_json, uint32_t json_len, uint32_t pixels_len) {
    if (!user_json || json_len == 0 || json_len > POCKET_USB_MAX_CONTROL) return -22;
    uint32_t state;
    ENTER_SYSCALL(state);

    int rc = lock_state(100);
    if (rc == 0) {
        rc = ksceKernelCopyFromUser(g_reply_json, user_json, json_len);
        if (rc == 0) {
            g_reply_json_len = json_len;
            g_reply_pixels_len = pixels_len;
            g_reply_ready = 1;
            if (g_cmd_state == CMD_SLOT_CLAIMED) {
                g_cmd_state = CMD_SLOT_NONE;
            }
        }
        unlock_state();
    }

    EXIT_SYSCALL(state);
    return rc;
}

int pocketUsbProxyExchange(const PocketUsbProxyCall *user_call, uint32_t *user_out_len) {
    if (!user_call) return -22;
    uint32_t state;
    ENTER_SYSCALL(state);

    PocketUsbProxyCall call;
    if (ksceKernelCopyFromUser(&call, user_call, sizeof(call)) != 0) {
        EXIT_SYSCALL(state);
        return -14;
    }
    if (!call.rel_path || call.rel_path_len == 0 || call.rel_path_len >= sizeof(g_proxy_path) ||
        call.write_len > POCKET_USB_MAX_INLINE || call.dst_ux0_path_len >= sizeof(g_proxy_dst_path)) {
        EXIT_SYSCALL(state);
        return -22;
    }

    uint32_t t_now = now_ms();
    if (!g_attached || g_last_host_ms == 0 || (t_now - g_last_host_ms) > 3500u) {
        EXIT_SYSCALL(state);
        return -107; /* ENOTCONN */
    }

    uint32_t wait_ms = call.timeout_ms;
    if (wait_ms < 100u) wait_ms = 100u;
    if (wait_ms > 45000u) wait_ms = 45000u;

    SceUInt sema_us = wait_ms * 1000u;
    if (ksceKernelWaitSema(g_proxy_sema, 1, &sema_us) < 0) {
        EXIT_SYSCALL(state);
        return -110;
    }

    int rc = 0;
    if (lock_state(100) != 0) {
        ksceKernelSignalSema(g_proxy_sema, 1);
        EXIT_SYSCALL(state);
        return -16;
    }

    memset(g_proxy_path, 0, sizeof(g_proxy_path));
    if (ksceKernelCopyFromUser(g_proxy_path, call.rel_path, call.rel_path_len) != 0) {
        unlock_state();
        ksceKernelSignalSema(g_proxy_sema, 1);
        EXIT_SYSCALL(state);
        return -14;
    }
    g_proxy_path[call.rel_path_len] = '\0';

    if (call.write_len > 0 && call.write_ptr) {
        if (ksceKernelCopyFromUser(g_proxy_inline, call.write_ptr, call.write_len) != 0) {
            unlock_state();
            ksceKernelSignalSema(g_proxy_sema, 1);
            EXIT_SYSCALL(state);
            return -14;
        }
    }

    memset(g_proxy_dst_path, 0, sizeof(g_proxy_dst_path));
    g_proxy_use_file = 0;
    if (call.dst_ux0_path && call.dst_ux0_path_len > 0) {
        if (ksceKernelCopyFromUser(g_proxy_dst_path, call.dst_ux0_path, call.dst_ux0_path_len) != 0) {
            unlock_state();
            ksceKernelSignalSema(g_proxy_sema, 1);
            EXIT_SYSCALL(state);
            return -14;
        }
        g_proxy_dst_path[call.dst_ux0_path_len] = '\0';
        g_proxy_use_file = 1;
    }

    ksceKernelClearEventFlag(g_proxy_ev, ~EV_PROXY_DONE);
    g_proxy_req_id = g_proxy_next_id++;
    if (g_proxy_next_id == 0) g_proxy_next_id = 1;
    g_proxy_op = call.proxy_op;
    g_proxy_path_len = call.rel_path_len;
    g_proxy_write_len = call.write_len;
    g_proxy_resp_len = 0;
    g_proxy_resp_code = PUSB_OK;
    g_proxy_active = 1;
    g_proxy_req_ready = 1;
    unlock_state();

    unsigned int ev_bits = 0;
    SceUInt rpc_us = wait_ms * 1000u;
    int wres = ksceKernelWaitEventFlag(g_proxy_ev, EV_PROXY_DONE, SCE_EVENT_WAITOR | SCE_EVENT_WAITCLEAR, &ev_bits, &rpc_us);

    uint32_t final_len = 0;
    uint16_t final_code = PUSB_ERR_STATE;

    if (lock_state(100) == 0) {
        g_proxy_req_ready = 0;
        g_proxy_active = 0;
        final_len = g_proxy_resp_len;
        final_code = g_proxy_resp_code;
        unlock_state();
    }
    close_proxy_dst_fd();

    if (wres < 0 || !(ev_bits & EV_PROXY_DONE)) {
        if (g_proxy_use_file && g_proxy_dst_path[0]) ksceIoRemove(g_proxy_dst_path);
        rc = -110; /* ETIMEDOUT */
    } else if (final_code == PUSB_ERR_NOT_FOUND) {
        rc = -2; /* ENOENT */
    } else if (final_code != PUSB_OK) {
        rc = -5; /* EIO */
    } else {
        if (!g_proxy_use_file && call.read_ptr && final_len > 0) {
            uint32_t clen = final_len < call.read_cap ? final_len : call.read_cap;
            if (ksceKernelCopyToUser(call.read_ptr, g_proxy_inline, clen) != 0) {
                rc = -14;
            }
        }
        if (rc == 0 && user_out_len) {
            ksceKernelCopyToUser(user_out_len, &final_len, sizeof(final_len));
        }
    }

    ksceKernelSignalSema(g_proxy_sema, 1);
    EXIT_SYSCALL(state);
    return rc;
}

int _start(SceSize argc, const void *args) __attribute__((weak, alias("module_start")));

int module_start(SceSize argc, const void *args) {
    g_boot_ms = now_ms();
    if (args && argc > 1 && argc < sizeof(g_startup_path) &&
        ((const char *)args)[argc - 1] == '\0' &&
        strncmp((const char *)args, "ux0:/data/pocketjs-dev/", sizeof("ux0:/data/pocketjs-dev/") - 1) == 0) {
        memcpy(g_startup_path, args, argc);
    }
    write_startup_status("module-start", 0);

    g_start_thid = ksceKernelCreateThread("PocketUsbInit", start_thread, 64, 0x2000, 0, 0x10000, 0);
    if (g_start_thid < 0) {
        write_startup_status("thread-create", g_start_thid);
        return SCE_KERNEL_START_FAILED;
    }
    int r = ksceKernelStartThread(g_start_thid, 0, NULL);
    if (r < 0) {
        write_startup_status("thread-start", r);
        return SCE_KERNEL_START_FAILED;
    }
    return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize argc, const void *args) {
    ksceUdcdDeactivate();
    ksceUdcdStop(POCKET_USB_DRIVER_NAME, 0, NULL);
    ksceUdcdStop("USBDeviceControllerDriver", 0, NULL);
    ksceUdcdUnregister(&g_driver);
    return SCE_KERNEL_STOP_SUCCESS;
}
