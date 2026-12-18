/*
 * ipod-host-server.c - opt-in, loopback-only external host transport.
 *
 * See include/hw/usb/ipod-host-server.h for the layering statement. In one
 * sentence: this file moves bytes and enforces bounds; every USB-visible effect
 * goes through ipod_host_xfer_* into the real bridge/URA/controller path.
 *
 * Nothing here invents USB semantics. In particular:
 *   - no op writes a USBPacket field,
 *   - no op writes guest PC / IRQ / ready state,
 *   - the only guest memory this file touches is the two DECLARED synthetic
 *     source windows (the SETUP DMA target for read-back, and the IN staging
 *     source for arming), through the normal MemoryRegion dispatch path,
 *   - the only device MMIO this file performs is the ordinary model register
 *     programming a firmware stand-in would do to arm EP0 (see
 *     server_arm_setup_receiver / server_arm_synthetic_in).
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation; either version 2 of the License, or (at your option)
 * any later version.
 */

#include "qemu/osdep.h"
#include "hw/arm/ipod_classic/ipod_native_control.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "qemu/notify.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qom/object.h"
#include "exec/address-spaces.h"
#include "exec/memory.h"
#include "exec/memattrs.h"
#include "exec/memop.h"
#include "io/channel.h"
#include "io/channel-socket.h"
#include "io/net-listener.h"
#include "qemu/sockets.h"
#include "sysemu/sysemu.h"
#include "sysemu/cpu-timers.h"
#include "sysemu/runstate.h"
#include "sysemu/runstate-action.h"
#include "hw/usb.h"
#include "hw/usb/ipod-host-protocol.h"
#include "hw/usb/ipod-host-server.h"
#include "hw/usb/ipod-host-xfer.h"
#include "hw/arm/ipod_classic/ipod_classic_usb.h"
#include "hw/arm/ipod_classic/ipod_classic.h"

/* One live client, one session, one listener. Bounded by construction. */
#define SERVER_MAX_CLIENTS 1

#include "bulk_batch.h"
QEMU_BUILD_BUG_ON(C7_BATCH_LIMIT + 32 > IPOD_HOST_PROTO_MAX_PAYLOAD);
QEMU_BUILD_BUG_ON(C7_BATCH_LIMIT + C7_IN_HEADER > IPOD_HOST_PROTO_MAX_PAYLOAD);

/* Model register offsets used to arm EP0 (ordinary MMIO, not packet forcing). */
#define REG_GAHBCFG 0x008u
#define REG_DCTL 0x804u
#define REG_DIEPCTL0 0x900u
#define REG_DIEPTSIZ0 0x910u
#define REG_DIEPDMA0 0x914u
#define REG_DOEPCTL0 0xb00u
#define REG_DOEPTSIZ0 0xb10u
#define REG_DOEPDMA0 0xb14u
#define REG_DOEPINT0 0xb08u

#define EPCTL_EPENA (1u << 31)
#define EPCTL_CNAK (1u << 26)
#define EPCTL_SNAK (1u << 27)
#define EPCTL_EPDIS (1u << 30)
#define DOEPCTL_USBACTEP (1u << 15)
#define DIEPCTL_USBACTEP (1u << 15)
#define DOEPTSIZ_PKTCNT1 (1u << 29)
#define DOEPTSIZ_XFRSIZ8 (1u << 19)
#define DIEPTSIZ_PKTCNT1 (1u << 29)
#define DIEPTSIZ_XFRSIZ (1u << 19)
#define GAHBCFG_DMAEN (1u << 5)
#define DOEPINT_STUP (1u << 3)

struct IPodHostServer {
    USBDevice *bridge;
    IPodClassicUSBState *controller;
    IPodHostXfer *xfer;

    /*
     * Transport mode. This is not a runtime flag that can drift: it is fixed by
     * which constructor ran, and the synthetic-only handlers test it before
     * anything else so a native server can never program model MMIO.
     */
    ipod_host_mode_t mode;

    /* Synthetic mode only. Always NULL/0 in native mode by construction. */
    uint8_t *ram;
    uint64_t ram_base;
    uint32_t ram_size;

    uint64_t identity;
    uint16_t port;
    uint32_t deadline_ms;

    QIONetListener *listener;
    QIOChannel *client;
    guint client_watch;
    guint client_out_watch;

    /*
     * Incremental, non-blocking framing state. QEMU's *_all QIO helpers would
     * spin up their own GMainContext/GMainLoop and block this thread, so this
     * file uses readv_full/writev_full and keeps the partial progress itself.
     */
    uint8_t rx_buf[IPOD_HOST_PROTO_HEADER_SIZE + IPOD_HOST_PROTO_MAX_PAYLOAD];
    uint32_t rx_have;
    uint32_t rx_need;
    uint8_t tx_buf[IPOD_HOST_PROTO_MAX_FRAME];
    uint32_t tx_len;
    uint32_t tx_off;

    /*
     * loop is the SYNTHETIC bounded loop and is NULL in native mode: there the
     * normal QEMU main loop dispatches these sources on the DEFAULT
     * GMainContext, with the BQL held.
     */
    GMainLoop *loop;
    gint64 deadline;
    bool stop_requested;
    bool client_gone;

    /* Native mode lifecycle. Exactly one close, whatever triggers it. */
    bool attached;
    bool closing;
    QEMUTimer *watchdog;
    uint32_t lifetime_ms;
    Notifier exit_notifier;
    Notifier shutdown_notifier;

    /* Session state. A session exists only after a matching OPEN. */
    bool session_open;
    bool session_closed;
    bool desktop_service, trace_service, trace_packets;
    uint64_t session_serial;
    uint64_t session_identity;
    uint64_t host_bus_token; /* acquired by native OPEN; terminal on close */

    /* The single control request this session may own. */
    bool have_control;
    uint64_t control_handle;

    IPodNativeControl peer;
    bool peer_mode;
    uint64_t next_peer_id;
    uint64_t bulk_out_sequence;
    QEMUTimer *pulse_timer;
    bool pulse_pending;
    uint64_t pulse_token, pulse_sequence;
    QEMUTimer *batch_timer, *batch_deadline;
    bool batch_pending, batch_timing, batch_waiting;
    unsigned batch_naks, batch_ticks, batch_logged;
    uint64_t batch_token, batch_serial;
    int64_t batch_started, batch_insns;
    unsigned batch_progress;
    C7BulkBatch batch;
    IPodHostServerStats stats;
};

/* ---------------------------------------------------------------- framing */

/*
 * Exactly IPOD_HOST_PROTO_HEADER_SIZE bytes, little endian:
 *   magic:4 version:2 op:2 status:2 flags:2 length:4
 * The size is asserted below; it is the only place the layout is defined.
 */
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t op;
    uint16_t status;
    uint16_t flags;
    uint32_t length;
} QEMU_PACKED HostFrameHeader;

QEMU_BUILD_BUG_ON(sizeof(HostFrameHeader) != IPOD_HOST_PROTO_HEADER_SIZE);

static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = v & 0xff;
    p[1] = (v >> 8) & 0xff;
}

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = v & 0xff;
    p[1] = (v >> 8) & 0xff;
    p[2] = (v >> 16) & 0xff;
    p[3] = (v >> 24) & 0xff;
}

static void put_u64(uint8_t *p, uint64_t v)
{
    put_u32(p, (uint32_t)(v & 0xffffffffu));
    put_u32(p + 4, (uint32_t)(v >> 32));
}

static uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t get_u64(const uint8_t *p)
{
    return (uint64_t)get_u32(p) | ((uint64_t)get_u32(p + 4) << 32);
}

static gboolean server_client_writable(QIOChannel *ioc, GIOCondition cond, gpointer opaque);

/*
 * Push whatever is buffered in tx_buf to the socket without blocking.
 *
 * Returns 1 when the buffer is fully drained, 0 when the socket is full (the
 * caller must wait for G_IO_OUT) and -1 on a hard error. The *_all QIO helper
 * is deliberately NOT used: with no coroutine it spins its own GMainLoop and
 * would stall this thread.
 */
static int server_tx_flush(IPodHostServer *srv)
{
    struct iovec iov;
    ssize_t rc;

    while (srv->tx_off < srv->tx_len) {
        iov.iov_base = srv->tx_buf + srv->tx_off;
        iov.iov_len = srv->tx_len - srv->tx_off;
        rc = qio_channel_writev_full(srv->client, &iov, 1, NULL, 0, 0, NULL);
        if (rc == QIO_CHANNEL_ERR_BLOCK) {
            return 0;
        }
        if (rc <= 0) {
            return -1;
        }
        srv->tx_off += (uint32_t)rc;
    }
    srv->tx_len = 0;
    srv->tx_off = 0;
    return 1;
}

/*
 * Queue one response frame and try to push it out.
 *
 * A response is always framed completely in tx_buf first, so a partial socket
 * write can never emit half a frame. While a frame is still pending no further
 * request is dispatched, which keeps request/response ordering strict and the
 * buffering bounded to one frame.
 */
static int server_send(IPodHostServer *srv, uint16_t op, uint16_t status, const uint8_t *payload,
                       uint32_t length)
{
    int flushed;

    if (length > IPOD_HOST_PROTO_MAX_PAYLOAD) {
        return -1;
    }
    if (!srv->client) {
        return -1;
    }
    if (srv->tx_len != 0) {
        /* Cannot happen: dispatch is gated on a drained tx buffer. */
        return -1;
    }
    memset(srv->tx_buf, 0, IPOD_HOST_PROTO_HEADER_SIZE);
    put_u32(srv->tx_buf + 0, IPOD_HOST_PROTO_MAGIC);
    put_u16(srv->tx_buf + 4, IPOD_HOST_PROTO_VERSION);
    put_u16(srv->tx_buf + 6, op);
    put_u16(srv->tx_buf + 8, status);
    put_u16(srv->tx_buf + 10, 0);
    put_u32(srv->tx_buf + 12, length);
    if (length) {
        memcpy(srv->tx_buf + IPOD_HOST_PROTO_HEADER_SIZE, payload, length);
    }
    srv->tx_len = IPOD_HOST_PROTO_HEADER_SIZE + length;
    srv->tx_off = 0;

    flushed = server_tx_flush(srv);
    if (flushed < 0) {
        return -1;
    }
    if (flushed == 0) {
        if (!srv->client_out_watch) {
            srv->client_out_watch =
                qio_channel_add_watch(srv->client, G_IO_OUT, server_client_writable, srv, NULL);
        }
    } else {
        srv->stats.frames_out++;
    }
    return 0;
}

static int server_reply_refused(IPodHostServer *srv, uint16_t op, uint16_t reason)
{
    uint8_t payload[2];
    put_u16(payload, reason);
    srv->stats.refusals++;
    return server_send(srv, op, IPOD_HOST_ST_REFUSED, payload, sizeof(payload));
}

static int server_reply_unsupported(IPodHostServer *srv, uint16_t op, uint16_t reason)
{
    uint8_t payload[2];
    put_u16(payload, reason);
    srv->stats.unsupported++;
    return server_send(srv, op, IPOD_HOST_ST_UNSUPPORTED, payload, sizeof(payload));
}

static int server_reply_negative(IPodHostServer *srv, uint16_t op, int32_t backend_rc,
                                 uint16_t reason)
{
    uint8_t payload[6];
    put_u16(payload, reason);
    put_u32(payload + 2, (uint32_t)backend_rc);
    srv->stats.negatives++;
    return server_send(srv, op, IPOD_HOST_ST_NEGATIVE, payload, sizeof(payload));
}

static int server_reply_ok(IPodHostServer *srv, uint16_t op, const uint8_t *payload,
                           uint32_t length)
{
    return server_send(srv, op, IPOD_HOST_ST_OK, payload, length);
}

/*
 * The structural refusal for every synthetic-only operation. In native mode the
 * request is answered BEFORE any session, handle or range check runs, so it
 * cannot touch model state even as a side effect of validation.
 */
static int server_reply_synthetic_only(IPodHostServer *srv, uint16_t op)
{
    srv->stats.synthetic_refusals++;
    return server_reply_unsupported(srv, op, IPOD_HOST_REASON_SYNTHETIC_ONLY);
}

/* ------------------------------------------------------------ stop/teardown */

/*
 * Ask the server to stop. In synthetic mode that means leaving the bounded
 * fixture loop; in native mode there is no loop to leave, so the transport is
 * torn down in place and normal QEMU execution continues untouched.
 */
static void server_request_stop(IPodHostServer *srv);
static void server_end_session(IPodHostServer *srv);
static void server_pulse_cancel(IPodHostServer *srv);
static void server_batch_cancel(IPodHostServer *srv);
static void server_close_client(IPodHostServer *srv);

/* ---------------------------------------------------------------- handlers */

static int server_op_hello(IPodHostServer *srv, const uint8_t *req, uint32_t req_len)
{
    uint8_t out[32];
    uint32_t caps;

    if (req_len != 0) {
        return server_reply_refused(srv, IPOD_HOST_OP_HELLO, IPOD_HOST_REASON_MALFORMED);
    }
    /*
     * A closed session is terminal for this bounded server: report it instead
     * of answering the handshake as if the session were still usable.
     */
    if (srv->session_closed && !srv->desktop_service) {
        return server_reply_refused(srv, IPOD_HOST_OP_HELLO, IPOD_HOST_REASON_SESSION_CLOSED);
    }
    /*
     * The capability word IS the mode statement, and it is derived from the
     * mode field, not from what happens to be configured. SYNTHETIC_RAM is
     * never set in native mode; NATIVE_CONTROLLER is never set in synthetic
     * mode. A client cannot ask for the other one.
     */
    if (srv->mode == IPOD_HOST_MODE_NATIVE) {
        caps = IPOD_HOST_CAP_OBSERVATION_ONLY | IPOD_HOST_CAP_NATIVE_CONTROLLER |
               IPOD_HOST_CAP_BUS_RESET_EVENTS | IPOD_HOST_CAP_NATIVE_PEER |
               IPOD_HOST_CAP_BULK_OUT_BATCH | IPOD_HOST_CAP_BULK_IN_BATCH | IPOD_HOST_CAP_BATCH_64K;
    } else {
        caps = IPOD_HOST_CAP_OBSERVATION_ONLY | IPOD_HOST_CAP_SYNTHETIC_RAM;
    }
    /*
     * Registration proof is the owner object itself: ipod_host_xfer_create()
     * only returns non-NULL after the bridge accepted the owner notification
     * registration, so a live xfer IS a registered owner. binding_open is a
     * per-control-transfer state and is false before the first bind, so it must
     * not be used as the registration test here.
     */
    if (srv->xfer) {
        caps |= IPOD_HOST_CAP_OWNER_REGISTERED;
    }
    /* STATUS_COMMIT / HCD / ENUMERATION are deliberately absent. */
    memset(out, 0, sizeof(out));
    put_u32(out + 0, IPOD_HOST_PROTO_VERSION);
    put_u32(out + 4, caps);
    put_u64(out + 8, srv->identity);
    /*
     * The synthetic RAM description is reported only in synthetic mode. Native
     * mode has no synthetic window, so it reports zeros rather than inventing a
     * layout a client could then try to use.
     */
    put_u32(out + 16, srv->mode == IPOD_HOST_MODE_NATIVE ? 0 : srv->ram_size);
    put_u32(out + 20, srv->mode == IPOD_HOST_MODE_NATIVE ? 0 : IPOD_HOST_RAM_SETUP_OFFSET);
    put_u32(out + 24, srv->mode == IPOD_HOST_MODE_NATIVE ? 0 : IPOD_HOST_RAM_IN_OFFSET);
    put_u32(out + 28, srv->mode == IPOD_HOST_MODE_NATIVE ? 0 : IPOD_HOST_RAM_IN_MAX);
    return server_reply_ok(srv, IPOD_HOST_OP_HELLO, out, sizeof(out));
}

static int server_op_open(IPodHostServer *srv, const uint8_t *req, uint32_t req_len)
{
    uint8_t out[32];
    uint64_t identity;

    if (req_len != 8) {
        return server_reply_refused(srv, IPOD_HOST_OP_OPEN, IPOD_HOST_REASON_MALFORMED);
    }
    identity = get_u64(req);
    if (srv->desktop_service && srv->session_closed && identity == srv->identity) {
        srv->session_closed = false;
        srv->bulk_out_sequence = 0;
        memset(&srv->peer, 0, sizeof(srv->peer));
        srv->peer_mode = false;
    }
    if (srv->session_closed) {
        return server_reply_refused(srv, IPOD_HOST_OP_OPEN, IPOD_HOST_REASON_SESSION_CLOSED);
    }
    if (srv->session_open) {
        return server_reply_refused(srv, IPOD_HOST_OP_OPEN, IPOD_HOST_REASON_SESSION_BUSY);
    }
    if (identity != srv->identity) {
        return server_reply_refused(srv, IPOD_HOST_OP_OPEN, IPOD_HOST_REASON_IDENTITY);
    }
    if (!srv->xfer) {
        /* The real owner must exist (registered on the bridge) before a session. */
        return server_reply_refused(srv, IPOD_HOST_OP_OPEN, IPOD_HOST_REASON_NO_SESSION);
    }

    if (srv->mode == IPOD_HOST_MODE_NATIVE &&
        !ipod_classic_usb_host_bus_acquire(srv->controller, srv, &srv->host_bus_token)) {
        return server_reply_refused(srv, IPOD_HOST_OP_OPEN, IPOD_HOST_REASON_BUS_EVENT);
    }
    srv->session_open = true;
    srv->session_serial = (uint64_t)(srv->stats.session_opens + 1);
    srv->session_identity = identity;
    srv->stats.session_opens++;

    memset(out, 0, sizeof(out));
    put_u64(out + 0, srv->session_serial);
    put_u64(out + 8, identity);
    put_u64(out + 16, srv->host_bus_token);
    put_u64(out + 24, IPOD_HOST_BUS_MIN_RESET_NS);
    return server_reply_ok(srv, IPOD_HOST_OP_OPEN, out,
                           srv->mode == IPOD_HOST_MODE_NATIVE ? 32 : 16);
}

/* Real line consumer is the existing machine controller, never the bridge.
 * OPEN is not attach; bridge reset below only drains metadata after an actual
 * accepted ASSERT input. The partial core derives USBRST at that rising edge. */
static int server_op_bus_reset(IPodHostServer *srv, uint16_t op, const uint8_t *req,
                               uint32_t req_len)
{
    IPodHostBusResult result;
    uint8_t out[32] = {0};
    bool asserted = op == IPOD_HOST_OP_BUS_RESET_ASSERT;
    if (srv->pulse_pending) {
        return server_reply_refused(srv, op, IPOD_HOST_REASON_SESSION_BUSY);
    }
    if (srv->mode != IPOD_HOST_MODE_NATIVE) {
        return server_reply_unsupported(srv, op, IPOD_HOST_REASON_WRONG_MODE);
    }
    if (req_len != 24) {
        return server_reply_refused(srv, op, IPOD_HOST_REASON_MALFORMED);
    }
    if (!srv->session_open || srv->session_closed || srv->closing || !srv->xfer) {
        return server_reply_refused(srv, op, IPOD_HOST_REASON_NO_SESSION);
    }
    if (get_u64(req) != srv->session_serial || get_u64(req + 8) != srv->host_bus_token) {
        return server_reply_refused(srv, op, IPOD_HOST_REASON_IDENTITY);
    }
    result = ipod_classic_usb_host_bus_event(srv->controller, srv, srv->host_bus_token,
                                             get_u64(req + 16), asserted);
    if (asserted && result == IPOD_HOST_BUS_OK) {
        usb_device_reset(srv->bridge); /* metadata, not a second electrical edge */
        (void)ipod_host_xfer_cancel(srv->xfer);
        srv->have_control = false;
        srv->control_handle = 0;
        memset(&srv->peer, 0, sizeof(srv->peer));
    }
    put_u32(out, result);
    put_u32(out + 4, asserted);
    put_u64(out + 8, get_u64(req + 16));
    put_u64(out + 16, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    put_u64(out + 24, IPOD_HOST_BUS_RECOVERY_NS);
    /* SHORT is negative even though its physical line withdrawal took place.
     * Other rejections do not consume seq. No response claims enumeration. */
    return server_send(srv, op,
                       result == IPOD_HOST_BUS_OK ? IPOD_HOST_ST_OK : IPOD_HOST_ST_NEGATIVE, out,
                       sizeof(out));
}

static bool server_bus_tokens_ready(IPodHostServer *srv)
{
    return srv->mode != IPOD_HOST_MODE_NATIVE ||
           ipod_classic_usb_host_bus_ready(srv->controller, srv, srv->host_bus_token);
}

/* Keep the lease, protocol dispatch and connection lifetime together.
 * These handlers share the private IPodHostServer state and reply helpers. */
#include "server_control.inc"
#include "server_queries.inc"
#include "server_native.inc"

static int server_op_close(IPodHostServer *srv, const uint8_t *req, uint32_t req_len)
{
    uint8_t out[8];
    int rc;

    if (req_len != 0) {
        return server_reply_refused(srv, IPOD_HOST_OP_CLOSE, IPOD_HOST_REASON_MALFORMED);
    }
    if (!srv->session_open) {
        return server_reply_refused(srv, IPOD_HOST_OP_CLOSE, IPOD_HOST_REASON_NO_SESSION);
    }
    server_pulse_cancel(srv);
    if (srv->host_bus_token) {
        ipod_classic_usb_host_bus_release(srv->controller, srv, srv->host_bus_token,
                                          "protocol-close-abort");
        srv->host_bus_token = 0;
    }
    /* Drain the real owner first so no packet outlives the session. */
    rc = ipod_host_xfer_cancel(srv->xfer);
    srv->have_control = false;
    srv->control_handle = 0;
    srv->session_open = false;
    srv->session_closed = true;
    srv->stats.session_closes++;
    memset(out, 0, sizeof(out));
    put_u64(out + 0, srv->session_serial);
    if (rc != 0) {
        return server_reply_negative(srv, IPOD_HOST_OP_CLOSE, rc, IPOD_HOST_REASON_BACKEND);
    }
    /*
     * The session is over but the CONNECTION is not: the client may still ask
     * questions that must be refused honestly (a reopen, a submit after close).
     * The bounded run therefore ends on client EOF or on the deadline, never
     * because a CLOSE was merely accepted.
     */
    return server_reply_ok(srv, IPOD_HOST_OP_CLOSE, out, sizeof(out));
}

static int server_dispatch(IPodHostServer *srv, uint16_t op, const uint8_t *req, uint32_t req_len)
{
    /* The native wire permits exactly one outstanding RPC. */
    if (srv->batch_pending) {
        return -1;
    }
    if (op == IPOD_HOST_OP_BATCH_IN || op == IPOD_HOST_OP_BATCH_OUT) {
        return server_op_batch(srv, op, req, req_len);
    }
    if (op == IPOD_HOST_OP_EP_SNAPSHOT) {
        return server_op_endpoint_snapshot(srv, req, req_len);
    }
    if (op == IPOD_HOST_OP_RESET_PULSE) {
        return server_op_pulse(srv, req, req_len);
    }
    if (op >= IPOD_HOST_OP_BULK_OUT && op <= IPOD_HOST_OP_BULK_ACK) {
        return server_op_bulk(srv, op, req, req_len);
    }
    if (op == IPOD_HOST_OP_LINK_SNAPSHOT) {
        return server_op_link_snapshot(srv, req_len);
    }
    if (op >= IPOD_HOST_OP_PEER_SETUP && op <= IPOD_HOST_OP_PEER_STATUS) {
        return server_op_peer(srv, op, req, req_len);
    }
    if (srv->peer_mode && ((op >= 3 && op <= 9) || op == 15)) {
        return server_reply_refused(srv, op, IPOD_HOST_REASON_WRONG_MODE);
    }
    switch (op) {
    case IPOD_HOST_OP_BUS_RESET_ASSERT:
    case IPOD_HOST_OP_BUS_RESET_DEASSERT:
        return server_op_bus_reset(srv, op, req, req_len);
    case IPOD_HOST_OP_HELLO:
        return server_op_hello(srv, req, req_len);
    case IPOD_HOST_OP_OPEN:
        return server_op_open(srv, req, req_len);
    case IPOD_HOST_OP_SUBMIT_SETUP:
        return server_op_submit_setup(srv, req, req_len);
    case IPOD_HOST_OP_STAGE_IN:
        return server_op_stage_in(srv, req, req_len);
    case IPOD_HOST_OP_OBSERVE:
        return server_op_observe(srv, req, req_len);
    case IPOD_HOST_OP_QUERY_CONTROL:
        return server_op_query_control(srv, req, req_len);
    case IPOD_HOST_OP_QUERY_PACKET:
        return server_op_query_packet(srv, req, req_len);
    case IPOD_HOST_OP_PUMP:
        return server_op_pump(srv, req, req_len);
    case IPOD_HOST_OP_CANCEL:
        return server_op_cancel(srv, req, req_len);
    case IPOD_HOST_OP_ARM_SYNTHETIC_IN:
        return server_op_arm_synthetic_in(srv, req, req_len);
    case IPOD_HOST_OP_ARM_SETUP_RECEIVER:
        return server_op_arm_setup_receiver(srv, req, req_len);
    case IPOD_HOST_OP_READ_SETUP_DMA:
        return server_op_read_setup_dma(srv, req, req_len);
    case IPOD_HOST_OP_STATS:
        return server_op_stats(srv, req, req_len);
    case IPOD_HOST_OP_CLOSE:
        return server_op_close(srv, req, req_len);
    case IPOD_HOST_OP_RETRY_SETUP:
        return server_op_retry_setup(srv, req, req_len);
    /*
     * Native observation ops. Each one refuses WRONG_MODE in synthetic mode, so
     * the two transports cannot be driven through each other's interface.
     */
    case IPOD_HOST_OP_NATIVE_INFO:
        return server_op_native_info(srv, req, req_len);
    case IPOD_HOST_OP_READ_NATIVE_SETUP:
        return server_op_read_native_setup(srv, req, req_len);
    case IPOD_HOST_OP_QUERY_EP0:
        return server_op_query_ep0(srv, req, req_len);
    case IPOD_HOST_OP_TRANSPORT_STATS:
        return server_op_transport_stats(srv, req, req_len);
    case IPOD_HOST_OP_SUBMIT_BULK_OUT:
        /* No bulk data path exists in this slice: honest refusal, no guess. */
        return server_reply_unsupported(srv, op, IPOD_HOST_REASON_UNKNOWN_OP);
    case IPOD_HOST_OP_REQUEST_STATUS_COMMIT:
        /* There is no status/commit producer. Never fabricate one. */
        return server_reply_unsupported(srv, op, IPOD_HOST_REASON_UNKNOWN_OP);
    default:
        srv->stats.refusals++;
        return server_send(srv, op, IPOD_HOST_ST_REFUSED, NULL, 0);
    }
}

/* ------------------------------------------------------------ client loop */

static void server_close_client(IPodHostServer *srv)
{
    server_batch_cancel(srv);
    if (srv->client_out_watch) {
        g_source_remove(srv->client_out_watch);
        srv->client_out_watch = 0;
    }
    if (srv->client_watch) {
        g_source_remove(srv->client_watch);
        srv->client_watch = 0;
    }
    srv->rx_have = 0;
    srv->rx_need = 0;
    srv->tx_len = 0;
    srv->tx_off = 0;
    if (srv->client) {
        qio_channel_shutdown(srv->client, QIO_CHANNEL_SHUTDOWN_BOTH, NULL);
        qio_channel_close(srv->client, NULL);
        object_unref(OBJECT(srv->client));
        srv->client = NULL;
    }
}

static gboolean server_client_writable(QIOChannel *ioc, GIOCondition cond, gpointer opaque)
{
    IPodHostServer *srv = opaque;
    int flushed;

    if (cond & (G_IO_HUP | G_IO_ERR | G_IO_NVAL)) {
        server_close_client(srv);
        server_request_stop(srv);

        return G_SOURCE_REMOVE;
    }
    flushed = server_tx_flush(srv);
    if (flushed < 0) {
        server_close_client(srv);
        server_request_stop(srv);

        return G_SOURCE_REMOVE;
    }
    if (flushed == 1) {
        srv->stats.frames_out++;
        if (srv->client_out_watch) {
            g_source_remove(srv->client_out_watch);
            srv->client_out_watch = 0;
        }
        if (srv->stop_requested) {
            /* The stop reply is fully on the wire: the bounded run is done. */
            server_request_stop(srv);
        }
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

/*
 * Read whatever is available into rx_buf and dispatch every complete frame.
 *
 * Framing is driven by rx_have/rx_need so a short read never loses bytes and
 * never blocks: rx_need is 16 until the header is complete, then 16 + length.
 */
static bool server_header_valid(const uint8_t *header)
{
    return get_u32(header) == IPOD_HOST_PROTO_MAGIC &&
           get_u16(header + 4) == IPOD_HOST_PROTO_VERSION && get_u16(header + 8) == 0 &&
           get_u16(header + 10) == 0;
}

static gboolean server_client_readable(QIOChannel *ioc, GIOCondition cond, gpointer opaque)
{
    IPodHostServer *srv = opaque;
    uint16_t op;
    uint32_t length;
    struct iovec iov;
    ssize_t rc;

    if (cond & (G_IO_HUP | G_IO_ERR | G_IO_NVAL)) {
        server_close_client(srv);
        server_request_stop(srv);

        return G_SOURCE_REMOVE;
    }

    for (;;) {
        if (srv->rx_need == 0) {
            srv->rx_need = IPOD_HOST_PROTO_HEADER_SIZE;
        }
        if (srv->rx_have < srv->rx_need) {
            iov.iov_base = srv->rx_buf + srv->rx_have;
            iov.iov_len = srv->rx_need - srv->rx_have;
            rc = qio_channel_readv_full(ioc, &iov, 1, NULL, NULL, 0, NULL);
            if (rc == QIO_CHANNEL_ERR_BLOCK) {
                return G_SOURCE_CONTINUE;
            }
            if (srv->trace_service) {
                fprintf(stderr, "DESKTOP-RX rc=%zd have=%u need=%u\n", rc, srv->rx_have,
                        srv->rx_need);
            }
            if (rc <= 0) {
                /*
                 * The external client is gone. That is the normal end of a
                 * bounded run, not an error, so close the session honestly and
                 * stop instead of idling until the deadline.
                 */
                srv->client_gone = true;
                server_close_client(srv);
                server_request_stop(srv);

                return G_SOURCE_REMOVE;
            }
            srv->rx_have += (uint32_t)rc;
            if (srv->rx_have < srv->rx_need) {
                return G_SOURCE_CONTINUE;
            }
        }

        if (srv->rx_need == IPOD_HOST_PROTO_HEADER_SIZE) {
            if (!server_header_valid(srv->rx_buf)) {
                srv->stats.protocol_errors++;
                server_close_client(srv);
                server_request_stop(srv);

                return G_SOURCE_REMOVE;
            }
            length = get_u32(srv->rx_buf + 12);
            if (length > IPOD_HOST_PROTO_MAX_PAYLOAD) {
                srv->stats.oversize_frames++;
                srv->stats.protocol_errors++;
                server_close_client(srv);
                server_request_stop(srv);

                return G_SOURCE_REMOVE;
            }
            srv->rx_need = IPOD_HOST_PROTO_HEADER_SIZE + length;
            if (srv->rx_have < srv->rx_need) {
                continue;
            }
        }

        op = get_u16(srv->rx_buf + 6);
        length = get_u32(srv->rx_buf + 12);
        srv->stats.frames_in++;
        /*
         * Consume the frame BEFORE dispatching. A response that does not fit in
         * the socket leaves tx_len != 0 and we return early; if rx_have/rx_need
         * were still pointing at the consumed frame the next readable event
         * would dispatch that same frame a second time.
         */
        srv->rx_have = 0;
        srv->rx_need = IPOD_HOST_PROTO_HEADER_SIZE;
        if (server_dispatch(srv, op, srv->rx_buf + IPOD_HOST_PROTO_HEADER_SIZE, length) < 0) {
            server_close_client(srv);
            server_request_stop(srv);

            return G_SOURCE_REMOVE;
        }

        /* A partially written response keeps the rest for the G_IO_OUT watch. */
        if (srv->tx_len != 0) {
            return G_SOURCE_CONTINUE;
        }
        if (srv->stop_requested) {
            /* In native mode the transport is already closed at this point. */
            return G_SOURCE_REMOVE;
        }
    }
}

static void server_accept(QIONetListener *listener, QIOChannelSocket *sioc, gpointer opaque)
{
    IPodHostServer *srv = opaque;
    Error *err = NULL;

    if (srv->client) {
        /* Bounded: exactly one live client. Refuse extras by dropping them. */
        return;
    }
    srv->client = QIO_CHANNEL(sioc);
    object_ref(OBJECT(sioc));
    /* Small synchronous native transactions must not wait for TCP coalescing. */
    qio_channel_set_delay(srv->client, false);
    if (qio_channel_set_blocking(srv->client, false, &err) < 0) {
        error_free(err);
        server_close_client(srv);
        return;
    }
    if (srv->trace_service) {
        fprintf(stderr, "DESKTOP-ACCEPT have=%u need=%u\n", srv->rx_have, srv->rx_need);
    }
    srv->stats.client_connections++;
    srv->client_watch =
        qio_channel_add_watch(srv->client, G_IO_IN, server_client_readable, srv, NULL);
}

/* ------------------------------------------------------------------- API */

/*
 * End the current session without touching the listener. Used when a client
 * disappears: the transport stays usable, the session does not. In native mode
 * this is the honest answer to "the client went away" -- the firmware keeps
 * running, the owner is drained, and nothing pretends a transfer completed.
 */
static void server_end_session(IPodHostServer *srv)
{
    server_batch_cancel(srv);
    server_pulse_cancel(srv);
    if (srv->host_bus_token) {
        ipod_classic_usb_host_bus_release(srv->controller, srv, srv->host_bus_token,
                                          "transport-close-abort");
        srv->host_bus_token = 0;
    }
    if (srv->xfer) {
        (void)ipod_host_xfer_cancel(srv->xfer);
    }
    srv->have_control = false;
    srv->control_handle = 0;
    if (srv->session_open) {
        srv->session_open = false;
        srv->session_closed = true;
        srv->stats.session_closes++;
    }
}

/*
 * Native lifecycle teardown of the TRANSPORT. Exactly once, whatever the
 * trigger: client EOF, a protocol error, the lifetime watchdog, or the QEMU
 * shutdown or exit notifier. Idempotent.
 *
 * The lifetime watchdog is deliberately NOT cancelled here. The declared total
 * bound belongs to the run, not to the transport: a client that connects and
 * disconnects early must not be able to leave the process with no remaining
 * deadline. Cancelling it here would do exactly that and the run would hang
 * until an outer wall clock killed it.
 */
void ipod_host_server_close(IPodHostServer *srv)
{
    if (!srv || srv->closing) {
        return;
    }
    srv->closing = true;
    srv->stop_requested = true;

    if (srv->attached) {
        if (srv->desktop_service) {
            notifier_remove(&srv->shutdown_notifier);
        }
        qemu_remove_exit_notifier(&srv->exit_notifier);
        srv->attached = false;
    }

    server_end_session(srv);
    server_close_client(srv);

    if (srv->listener) {
        qio_net_listener_disconnect(srv->listener);
        object_unref(OBJECT(srv->listener));
        srv->listener = NULL;
    }
    if (srv->xfer) {
        /* Drain, unregister, fence, release remaining packet storage. */
        srv->stats.unregister_rc = (uint64_t)(int64_t)ipod_host_xfer_destroy(srv->xfer, NULL);
        srv->xfer = NULL;
    }
    srv->stats.lifecycle_closed = true;
}

static void server_request_stop(IPodHostServer *srv)
{
    if (srv->desktop_service && !srv->closing) {
        server_end_session(srv);
        memset(&srv->peer, 0, sizeof(srv->peer));
        srv->peer_mode = false;
        srv->client_gone = false;
        srv->stop_requested = false;
        return; /* listener/owner remain; every new session gets a fresh token */
    }
    srv->stop_requested = true;
    if (srv->mode == IPOD_HOST_MODE_NATIVE) {
        ipod_host_server_close(srv);
    } else if (srv->loop) {
        g_main_loop_quit(srv->loop);
    }
}

static void server_watchdog_cb(void *opaque)
{
    IPodHostServer *srv = opaque;

    srv->stats.native_watchdog_fired = true;
    /*
     * Tear the transport down first, then ask QEMU to leave its own main loop.
     *
     * Closing the transport is not enough to end the run: the normal main loop
     * only exits from main_loop_should_exit(), which needs a shutdown request.
     * Without this call a no-guest smoke would sit in the loop until the outer
     * wall clock killed it, and a bounded native run would never terminate on
     * its own lifetime. This is the single place where the declared total
     * bound becomes an actual process exit.
     */
    ipod_host_server_close(srv);
    qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_UI);
}

/*
 * Windows runs socket_cleanup() before QEMU's atexit notifiers. Disconnect
 * the desktop listener at shutdown while Winsock and the main loop are live.
 * A paused VM may resume, so keep its transport intact. The exit notifier
 * remains a fallback for termination outside the main loop.
 */
static void server_shutdown_notify(Notifier *notifier, void *data)
{
    IPodHostServer *srv = container_of(notifier, IPodHostServer, shutdown_notifier);

    if (shutdown_action != SHUTDOWN_ACTION_PAUSE) {
        ipod_host_server_close(srv);
    }
}

static void server_exit_notify(Notifier *notifier, void *data)
{
    IPodHostServer *srv = container_of(notifier, IPodHostServer, exit_notifier);

    ipod_host_server_close(srv);
}

IPodHostServer *ipod_host_server_new(USBDevice *bridge, struct IPodClassicUSBState *controller,
                                     uint8_t *ram, uint64_t ram_base, uint32_t ram_size,
                                     uint64_t identity, uint16_t port, uint32_t deadline_ms,
                                     Error **errp)
{
    IPodHostServer *srv;
    IPodHostXfer *xfer;

    if (!bridge || !controller || !ram || !ram_size) {
        error_setg(errp, "host server requires bridge, controller and RAM");
        return NULL;
    }
    if (ram_size < IPOD_HOST_RAM_SIZE) {
        error_setg(errp, "synthetic RAM window must be at least %u bytes",
                   (unsigned)IPOD_HOST_RAM_SIZE);
        return NULL;
    }
    if (!port) {
        error_setg(errp, "host server requires an explicit loopback port");
        return NULL;
    }
    if (!deadline_ms) {
        error_setg(errp, "host server requires a bounded deadline");
        return NULL;
    }

    xfer = ipod_host_xfer_create(bridge, controller, errp);
    if (!xfer) {
        return NULL;
    }

    srv = g_new0(IPodHostServer, 1);
    srv->mode = IPOD_HOST_MODE_SYNTHETIC;
    srv->bridge = bridge;
    srv->controller = controller;
    srv->xfer = xfer;
    srv->ram = ram;
    srv->ram_base = ram_base;
    srv->ram_size = ram_size;
    srv->identity = identity;
    srv->port = port;
    srv->deadline_ms = deadline_ms;
    return srv;
}

/*
 * Native constructor. There is deliberately no RAM argument: native mode has no
 * synthetic window, so it cannot be handed one by mistake. There is no loop
 * either; lifetime_ms arms a one-shot watchdog.
 */
IPodHostServer *ipod_host_server_new_native(USBDevice *bridge,
                                            struct IPodClassicUSBState *controller,
                                            uint64_t identity, uint16_t port, uint32_t lifetime_ms,
                                            Error **errp)
{
    IPodHostServer *srv;
    IPodHostXfer *xfer;

    if (!bridge || !controller) {
        error_setg(errp, "native host server requires the machine bridge and "
                         "the machine controller");
        return NULL;
    }
    if (!port) {
        error_setg(errp, "native host server requires an explicit loopback port");
        return NULL;
    }
    if (!lifetime_ms) {
        error_setg(errp, "native host server requires a bounded lifetime");
        return NULL;
    }

    xfer = ipod_host_xfer_create(bridge, controller, errp);
    if (!xfer) {
        return NULL;
    }

    srv = g_new0(IPodHostServer, 1);
    srv->mode = IPOD_HOST_MODE_NATIVE;
    srv->trace_service = g_strcmp0(getenv("CLASSIC7_SERVICE_TRACE"), "1") == 0;
    srv->trace_packets = g_strcmp0(getenv("CLASSIC7_DIAGNOSTICS"), "1") == 0;
    srv->bridge = bridge;
    srv->controller = controller;
    srv->xfer = xfer;
    srv->identity = identity;
    srv->port = port;
    srv->lifetime_ms = lifetime_ms;
    srv->desktop_service = g_strcmp0(getenv("IPOD_USB_DESKTOP_SERVICE"), "1") == 0;
    srv->exit_notifier.notify = server_exit_notify;
    return srv;
}

int ipod_host_server_attach(IPodHostServer *srv, Error **errp)
{
    if (!srv) {
        return URA_ERR_ARG;
    }
    if (srv->mode != IPOD_HOST_MODE_NATIVE) {
        error_setg(errp, "attach is native-only: the synthetic server owns its "
                         "own bounded loop");
        return URA_ERR_STATE;
    }
    if (srv->attached) {
        error_setg(errp, "native host server is already attached");
        return URA_ERR_STATE;
    }
    /*
     * One-shot watchdog, not a poll: it fires once and closes the transport.
     * The normal QEMU main loop keeps running either way.
     */
    if (srv->desktop_service) {
        srv->shutdown_notifier.notify = server_shutdown_notify;
        qemu_register_shutdown_notifier(&srv->shutdown_notifier);
    } else {
        srv->watchdog = timer_new_ms(QEMU_CLOCK_REALTIME, server_watchdog_cb, srv);
        timer_mod(srv->watchdog, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + srv->lifetime_ms);
    }
    qemu_add_exit_notifier(&srv->exit_notifier);
    srv->attached = true;
    return URA_OK;
}

int ipod_host_server_start(IPodHostServer *srv, Error **errp)
{
    /*
     * Heap-allocated on purpose: qapi_free_SocketAddress() runs the dealloc
     * visitor, whose end_struct() g_free()s the struct itself, so handing it the
     * address of a stack object would free stack memory and corrupt the heap.
     */
    SocketAddress *addr = g_new0(SocketAddress, 1);
    int rc;

    addr->type = SOCKET_ADDRESS_TYPE_INET;
    addr->u.inet.host = g_strdup("127.0.0.1");
    addr->u.inet.port = g_strdup_printf("%u", (unsigned)srv->port);
    addr->u.inet.has_numeric = true;
    addr->u.inet.numeric = true;

    srv->listener = qio_net_listener_new();
    qio_net_listener_set_name(srv->listener, "ipod-host-external");
    rc = qio_net_listener_open_sync(srv->listener, addr, SERVER_MAX_CLIENTS, errp);
    qapi_free_SocketAddress(addr);
    if (rc < 0) {
        return -1;
    }
    qio_net_listener_set_client_func(srv->listener, server_accept, srv, NULL);
    return 0;
}

int ipod_host_server_run(IPodHostServer *srv)
{
    guint timeout_id;

    if (!srv || !srv->listener) {
        return URA_ERR_ARG;
    }
    if (srv->mode != IPOD_HOST_MODE_SYNTHETIC) {
        /*
         * Native mode must never own a nested loop: the normal QEMU main loop
         * dispatches the same sources. Refuse instead of quietly blocking the
         * machine thread for the whole lifetime window.
         */
        return URA_ERR_STATE;
    }

    /*
     * Run on the DEFAULT GMainContext: qio_net_listener_set_client_func() and
     * qio_channel_add_watch() both attach their sources there, so a private
     * context would silently never dispatch them.
     */
    srv->loop = g_main_loop_new(NULL, FALSE);
    srv->deadline = g_get_monotonic_time() + (int64_t)srv->deadline_ms * 1000;

    /* Hard wall-clock bound for the whole listen/accept/serve phase. */
    timeout_id = g_timeout_add((guint)srv->deadline_ms, (GSourceFunc)g_main_loop_quit, srv->loop);

    g_main_loop_run(srv->loop);

    if (g_main_loop_is_running(srv->loop)) {
        g_main_loop_quit(srv->loop);
    }
    g_source_remove(timeout_id);

    if (!srv->stop_requested && !srv->client_gone) {
        srv->stats.deadline_hit = true;
    }
    srv->stats.loop_exited = true;

    g_main_loop_unref(srv->loop);
    srv->loop = NULL;
    return 0;
}

int ipod_host_server_destroy(IPodHostServer *srv, IPodHostServerStats *out_stats)
{
    int rc = URA_OK;

    if (!srv) {
        return URA_ERR_ARG;
    }
    if (srv->mode == IPOD_HOST_MODE_NATIVE) {
        /* One teardown path: close() already did the drain + fence + unref. */
        ipod_host_server_close(srv);
        /*
         * The watchdog deliberately outlives close(): the declared bound
         * belongs to the run, not to the transport. It is released here, at
         * the single place where the server itself is freed.
         */
        if (srv->watchdog) {
            timer_del(srv->watchdog);
            timer_free(srv->watchdog);
            srv->watchdog = NULL;
        }
        rc = (int)(int64_t)srv->stats.unregister_rc;
        if (out_stats) {
            *out_stats = srv->stats;
        }
        if (srv->pulse_timer) {
            timer_free(srv->pulse_timer);
        }
        if (srv->batch_timer) {
            timer_free(srv->batch_timer);
        }
        if (srv->batch_deadline) {
            timer_free(srv->batch_deadline);
        }
        g_free(srv);
        return rc;
    }
    server_close_client(srv);
    if (srv->listener) {
        qio_net_listener_disconnect(srv->listener);
        object_unref(OBJECT(srv->listener));
        srv->listener = NULL;
    }
    if (srv->loop) {
        g_main_loop_unref(srv->loop);
        srv->loop = NULL;
    }
    if (srv->xfer) {
        /* Drain, unregister, fence, release remaining storage. */
        rc = ipod_host_xfer_destroy(srv->xfer, NULL);
        srv->xfer = NULL;
    }
    if (out_stats) {
        *out_stats = srv->stats;
    }
    if (srv->pulse_timer) {
        timer_free(srv->pulse_timer);
    }
    if (srv->batch_timer) {
        timer_free(srv->batch_timer);
    }
    if (srv->batch_deadline) {
        timer_free(srv->batch_deadline);
    }
    g_free(srv);
    return rc;
}

void ipod_host_server_get_stats(const IPodHostServer *srv, IPodHostServerStats *out)
{
    if (srv && out) {
        *out = srv->stats;
    }
}

bool ipod_host_server_session_open(const IPodHostServer *srv)
{
    return srv && srv->session_open;
}

bool ipod_host_server_session_closed(const IPodHostServer *srv)
{
    return srv && srv->session_closed;
}

ipod_host_mode_t ipod_host_server_mode(const IPodHostServer *srv)
{
    return srv ? srv->mode : IPOD_HOST_MODE_SYNTHETIC;
}
