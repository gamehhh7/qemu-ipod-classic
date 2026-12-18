/* Task 16: external host-side transport owner over the task-12 bridge.
 *
 * This is the caller that 12-OWNER-FENCE-CONTRACT/HANDOFF.md recorded as
 * missing: "controller-side usb-caller glue not converted to this callback" and
 * "real external transport owner caller" absent. It does NOT touch the
 * controller's ingress/epoch API - it drives the already-audited path
 *
 *   bind_request -> submit_packet(SETUP) -> ura_deliver_setup_token
 *     -> ops->setup_event -> ipod_classic_usb_setup_event
 *     -> ipod_usb_receive_setup -> usb_setup_dma (the ONE 8-byte DMA)
 *
 * so the original eight SETUP bytes are submitted exactly once and reach the
 * receiver exactly once. There is no second setup_event and no direct write of
 * controller/guest state.
 *
 * WHAT IS REAL HERE: the controller's register/DMA receiver, the URA ledger, the
 * bridge slot/cookie/notification machinery, and the controller's own
 * single-buffer IN staging (bytes read from real guest DMA memory by
 * ipod_usb_dma_read_plain).
 *
 * WHAT IS NOT HERE: no USB descriptors, no ACK/XFRC/IRQ producer, no USB/IP or
 * socket listener, no HCD, no Windows enumeration, no URB success. A TERMINAL
 * notification only retires the packet; it never means the transfer completed.
 */
#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "qom/object.h"
#include "hw/usb.h"
#include "hw/usb/ipod-raw-packet-bridge.h"
#include "hw/usb/ipod-host-xfer.h"
#include "hw/arm/ipod_classic/ipod_classic_usb.h"

#define HOST_XFER_MAX_CONTROL IPOD_HOST_XFER_MAX_PACKETS

typedef struct {
    USBPacket *pkt;      /* owner-held storage, freed only after retirement */
    uint8_t *buf;        /* iov backing store, freed with pkt */
    uint64_t cookie;     /* bridge transport cookie */
    uint32_t seq;        /* URA request this packet belongs to */
    bool live;           /* submitted and not yet retired */
    bool freed;
    bool deferred;       /* TERMINAL outside submit: freed on next reap */
    int reason;
    int status;
    bool was_async;
    bool in_submit;
    bool attached;
    uint64_t epoch;
    uint64_t order;
} HostPacket;

typedef struct {
    bool open;           /* binding still owns the URA request */
    bool setup_retired;
    uint32_t seq;
    uint8_t setup[8];
    uint8_t direction;
    uint32_t declared;
    uint64_t handle;       /* stable owner handle; survives a NAK re-submit */
    uint64_t setup_cookie; /* bridge transport cookie of the latest SETUP pkt */
    uint64_t setup_epoch;
    int setup_status;
    /* Provenance of the stage THIS handle caused, captured when the stage was
     * observed as active. observation correlates against these, never against
     * whatever the controller happens to hold right now. */
    bool stage_recorded;
    uint64_t stage_owner;
    uint64_t stage_generation;
    uint64_t stage_id;
    uint64_t stage_epoch;
} HostControl;

struct IPodHostXfer {
    USBDevice *bridge;              /* strong ref */
    IPodClassicUSBState *controller; /* borrowed, held by the bridge */
    uint64_t generation;
    uint64_t order;
    uint32_t next_seq;
    uint64_t next_packet_id;
    uint64_t next_handle;
    bool registered;
    bool fence_seen;
    bool binding_open;
    uint64_t fence_generation;
    HostPacket packets[IPOD_HOST_XFER_MAX_PACKETS];
    HostControl controls[HOST_XFER_MAX_CONTROL];
    unsigned deferred;               /* count of packets awaiting reap */
    /* The controller's IN stage is a device singleton, so exactly one handle may
     * be credited with a given staged id. stage_claim_id is the LAST stage id
     * this owner attributed (0 = none yet); stage_claim_handle is the handle it
     * was attributed to, and 0 once that handle's request ended - a tombstone
     * that stops a later handle from re-crediting the same bytes. */
    uint64_t stage_claim_id;
    uint64_t stage_claim_handle;
    uint64_t stage_claim_owner;
    uint64_t stage_claim_generation;
    uint64_t stage_claim_epoch;
    ipod_host_xfer_stats_t stats;
};

/* Defined below the packet-record helpers, called from submit_control(). */
static int host_send_setup(IPodHostXfer *xfer, HostControl *ctl,
                           const uint8_t setup[8], uint64_t *cookie_out);

static void host_reap_deferred(IPodHostXfer *xfer)
{
    unsigned i;
    assert(qemu_mutex_iothread_locked());
    for (i = 0; i < IPOD_HOST_XFER_MAX_PACKETS; i++) {
        HostPacket *r = &xfer->packets[i];
        if (!r->deferred) {
            continue;
        }
        r->deferred = false;
        if (xfer->deferred) {
            xfer->deferred--;
        }
        if (!r->freed) {
            usb_packet_cleanup(r->pkt);
            g_free(r->pkt);
            g_free(r->buf);
            r->pkt = NULL;
            r->buf = NULL;
            r->freed = true;
            xfer->stats.packets_freed++;
        }
    }
}

/* A synchronous retirement fires INSIDE submit_packet, before the bridge has
 * returned the cookie to us, so identity is matched on the exact packet pointer
 * first and on the cookie afterwards (contract: the notification always carries
 * both). */
static HostPacket *host_packet_find(IPodHostXfer *xfer,
                                    const ipod_raw_owner_notify_t *n)
{
    unsigned i;
    for (i = 0; i < IPOD_HOST_XFER_MAX_PACKETS; i++) {
        HostPacket *r = &xfer->packets[i];
        if (!r->live) {
            continue;
        }
        if (n->packet && r->pkt == n->packet) {
            return r;
        }
        if (!n->packet && n->cookie && r->cookie && r->cookie == n->cookie) {
            return r;
        }
    }
    return NULL;
}

static HostPacket *host_packet_alloc(IPodHostXfer *xfer)
{
    unsigned i;
    for (i = 0; i < IPOD_HOST_XFER_MAX_PACKETS; i++) {
        if (!xfer->packets[i].live && !xfer->packets[i].deferred) {
            memset(&xfer->packets[i], 0, sizeof(xfer->packets[i]));
            xfer->packets[i].live = true;
            return &xfer->packets[i];
        }
    }
    return NULL;
}

/* Callers address a control request by its stable handle, never by a transport
 * cookie: a NAK keeps the same URA request open and gives the next SETUP packet
 * a NEW bridge cookie. A closed record keeps its handle until the slot is
 * reused, and reuse assigns a fresh handle, so a handle never aliases two
 * requests. Callers that require a LIVE request must check ctl->open. */
static HostControl *host_control_find(IPodHostXfer *xfer, uint64_t handle)
{
    unsigned i;
    if (!handle) {
        return NULL;
    }
    for (i = 0; i < HOST_XFER_MAX_CONTROL; i++) {
        if (xfer->controls[i].handle == handle) {
            return &xfer->controls[i];
        }
    }
    return NULL;
}

static HostControl *host_control_alloc(IPodHostXfer *xfer)
{
    unsigned i;
    for (i = 0; i < HOST_XFER_MAX_CONTROL; i++) {
        if (!xfer->controls[i].open) {
            memset(&xfer->controls[i], 0, sizeof(xfer->controls[i]));
            xfer->controls[i].open = true;
            xfer->controls[i].handle = ++xfer->next_handle;
            return &xfer->controls[i];
        }
    }
    return NULL;
}

/* A control record stops owning the URA request when the request itself ends.
 * Without this the ledger would fill up after IPOD_HOST_XFER_MAX_PACKETS
 * transfers and every later submit would fail URA_ERR_TABLE_FULL forever.
 *
 * Closing also drops the record's stale SETUP outcome: an accepted SETUP of a
 * request that no longer exists must not be reportable, and must not satisfy
 * the submit_stage_in() precondition. */
static void host_control_close(IPodHostXfer *xfer, HostControl *ctl)
{
    if (!ctl->open) {
        return;
    }
    if (xfer->stage_claim_handle == ctl->handle) {
        /* This record was credited with the staged bytes: tombstone the id so a
         * later handle cannot re-credit them. */
        xfer->stage_claim_handle = 0;
    }
    ctl->open = false;
    ctl->setup_retired = false;
    ctl->setup_status = 0;
    ctl->setup_epoch = 0;
    ctl->stage_recorded = false;
    xfer->stats.control_closes++;
}

static void host_control_close_seq(IPodHostXfer *xfer, uint32_t seq)
{
    unsigned i;
    for (i = 0; i < HOST_XFER_MAX_CONTROL; i++) {
        HostControl *ctl = &xfer->controls[i];
        if (ctl->open && ctl->seq == seq) {
            host_control_close(xfer, ctl);
            return;
        }
    }
}

static void host_control_close_all(IPodHostXfer *xfer)
{
    unsigned i;
    for (i = 0; i < HOST_XFER_MAX_CONTROL; i++) {
        host_control_close(xfer, &xfer->controls[i]);
    }
}

/* Bridge owner callback. Runs with BQL held, inside the bridge, which holds its
 * own strong reference across this call (contract section 9). */
static void host_owner_notify(USBDevice *bridge, const ipod_raw_owner_notify_t *n,
                              void *opaque)
{
    IPodHostXfer *xfer = opaque;
    HostPacket *r;
    (void)bridge;
    assert(qemu_mutex_iothread_locked());
    if (!xfer) {
        return;
    }
    xfer->stats.notifications++;
    if (xfer->fence_seen) {
        /* The fence is the last callback of a registration: anything after it
         * would be a lifetime bug, so keep a hard counter for the audit. */
        xfer->stats.post_fence_notifications++;
        return;
    }
    switch (n->reason) {
    case IPOD_RAW_OWNER_UNREGISTER_DONE:
        xfer->stats.fences++;
        xfer->stats.fence_seen = true;
        xfer->fence_seen = true;
        xfer->fence_generation = n->owner_generation;
        return;
    case IPOD_RAW_OWNER_BIND_CLOSED:
        xfer->stats.bind_closes++;
        xfer->binding_open = false;
        /* The bound request is gone: no handle may claim to own it any more. */
        host_control_close_all(xfer);
        return;
    case IPOD_RAW_OWNER_CANCEL:
        xfer->stats.cancels++;
        break;
    case IPOD_RAW_OWNER_TERMINAL:
        xfer->stats.terminals++;
        break;
    case IPOD_RAW_OWNER_NAK:
        xfer->stats.naks++;
        break;
    default:
        return;
    }
    /* A NAK leaves the URA request open for a same-seq retry; a CANCEL or a
     * non-success TERMINAL finalized it, so the control record stops owning it.
     * A success TERMINAL for a SETUP only moves the request to its data/status
     * stage and must keep the record open. */
    if (n->reason == IPOD_RAW_OWNER_CANCEL ||
        (n->reason == IPOD_RAW_OWNER_TERMINAL &&
         n->packet_status != USB_RET_SUCCESS)) {
        host_control_close_seq(xfer, n->seq);
    }
    r = host_packet_find(xfer, n);
    if (!r || !r->live) {
        return;
    }
    r->cookie = n->cookie;
    r->reason = n->reason;
    r->status = n->packet_status;
    r->was_async = n->was_async;
    r->in_submit = n->in_owner_submit;
    r->attached = n->session_attached;
    r->epoch = n->setup_epoch;
    r->order = ++xfer->order;
    r->live = false;
    /* Section 9: TERMINAL outside submit_packet may still be touched by the
     * port-complete path, so its storage is released on the next explicit reap
     * instead of inside this callback. */
    if (n->reason == IPOD_RAW_OWNER_TERMINAL && !n->in_owner_submit) {
        r->deferred = true;
        xfer->deferred++;
        xfer->stats.deferred_releases++;
        return;
    }
    usb_packet_cleanup(r->pkt);
    g_free(r->pkt);
    g_free(r->buf);
    r->pkt = NULL;
    r->buf = NULL;
    r->freed = true;
    xfer->stats.packets_freed++;
}

IPodHostXfer *ipod_host_xfer_create(USBDevice *bridge,
                                    struct IPodClassicUSBState *controller,
                                    Error **errp)
{
    IPodHostXfer *xfer;
    int rc;
    uint64_t generation = 0;
    assert(qemu_mutex_iothread_locked());
    if (!bridge || !object_dynamic_cast(OBJECT(bridge), TYPE_IPOD_RAW_PACKET_BRIDGE)) {
        error_setg(errp, "host xfer owner requires an ipod-raw-packet-bridge");
        return NULL;
    }
    if (!controller) {
        error_setg(errp, "host xfer owner requires the bridge's controller");
        return NULL;
    }
    xfer = g_new0(IPodHostXfer, 1);
    xfer->bridge = bridge;
    object_ref(OBJECT(bridge));
    xfer->controller = controller;
    xfer->next_packet_id = 0x2000;
    rc = ipod_raw_bridge_set_owner_notify(bridge, host_owner_notify, xfer, &generation);
    if (rc != URA_OK) {
        error_setg(errp, "bridge refused owner registration: rc=%d", rc);
        object_unref(OBJECT(bridge));
        g_free(xfer);
        return NULL;
    }
    xfer->generation = generation;
    xfer->registered = true;
    xfer->stats.registered = true;
    return xfer;
}

int ipod_host_xfer_destroy(IPodHostXfer *xfer, ipod_host_xfer_stats_t *out_stats)
{
    int rc = URA_OK;
    uint64_t generation = 0;
    assert(qemu_mutex_iothread_locked());
    if (!xfer) {
        return URA_ERR_ARG;
    }
    if (xfer->registered) {
        /* Drain everything first so the unregister is normally not deferred, then
         * take the fence. */
        ipod_raw_bridge_cancel_request(xfer->bridge);
        host_control_close_all(xfer);
        rc = ipod_raw_bridge_set_owner_notify(xfer->bridge, NULL, NULL, &generation);
        xfer->stats.unregister_rc = (uint64_t)rc;
        if (!xfer->fence_seen) {
            /* No UNREGISTER_DONE fence was observed, so the bridge may still hold
             * owner_arg (a deferred unregister, or an already-dead session). The
             * ONLY safe action is to leave this object allocated: freeing it would
             * turn a recoverable leak into a dangling callback pointer. Report it
             * instead of hiding it. */
            xfer->stats.destroy_refused_no_fence++;
            if (out_stats) {
                *out_stats = xfer->stats;
            }
            return IPOD_HOST_XFER_REJECTED;
        }
        xfer->registered = false;
        xfer->stats.registered = false;
    }
    /* After the fence returns no notification can reach this object any more. */
    host_reap_deferred(xfer);
    if (xfer->deferred) {
        /* Should be unreachable: the fence is the last callback. Leaking here
         * would be a lifetime bug, so report it instead of hiding it. */
        xfer->stats.deferred_releases += xfer->deferred;
        xfer->deferred = 0;
    }
    if (out_stats) {
        *out_stats = xfer->stats;
    }
    object_unref(OBJECT(xfer->bridge));
    g_free(xfer);
    return rc;
}

int ipod_host_xfer_submit_control(IPodHostXfer *xfer, const uint8_t setup[8],
                                  uint64_t *req_handle_out,
                                  int *final_status_out)
{
    ura_wire_submit_t sub;
    ura_final_t final;
    HostControl *ctl;
    uint64_t handle = 0;
    int rc;
    assert(qemu_mutex_iothread_locked());
    if (!xfer || !setup) {
        return URA_ERR_ARG;
    }
    if (req_handle_out) {
        *req_handle_out = 0;
    }
    if (final_status_out) {
        *final_status_out = 0;
    }
    if (xfer->fence_seen) {
        return URA_ERR_SESSION_GONE;
    }
    /* Reserve the ledger slot BEFORE any local packet allocation, so a
     * structural reject costs the owner nothing and leaves no packet behind. */
    ctl = host_control_alloc(xfer);
    if (!ctl) {
        return URA_ERR_TABLE_FULL;
    }
    handle = ctl->handle;
    memset(&sub, 0, sizeof(sub));
    sub.seq = ++xfer->next_seq;
    sub.devid = 1;
    sub.endpoint = 0;
    sub.flags = 0;
    sub.direction = (setup[0] >> 7) & 1;
    sub.length = (uint32_t)setup[6] | ((uint32_t)setup[7] << 8);
    memcpy(sub.setup, setup, 8);
    memset(&final, 0, sizeof(final));
    rc = ipod_raw_bridge_bind_request(xfer->bridge, &sub, &final);
    if (rc != URA_OK) {
        memset(ctl, 0, sizeof(*ctl));
        return rc;
    }
    if (final.has_final) {
        /* Structural reject: the ledger refused the request before anything
         * reached the receiver. The accepted-SETUP epoch cannot have moved. */
        xfer->stats.rejects++;
        memset(ctl, 0, sizeof(*ctl));
        if (final_status_out) {
            *final_status_out = final.status;
        }
        return IPOD_HOST_XFER_REJECTED;
    }
    ctl->seq = sub.seq;
    ctl->direction = sub.direction;
    ctl->declared = sub.length;
    memcpy(ctl->setup, setup, 8);
    xfer->binding_open = true;

    /* Exactly one USBPacket carrying the original eight SETUP bytes. */
    rc = host_send_setup(xfer, ctl, setup, NULL);
    if (rc != URA_OK) {
        /* The ledger is bound but no packet reached the receiver: drain the
         * binding so the owner never leaves an orphan request behind. */
        ipod_raw_bridge_cancel_request(xfer->bridge);
        xfer->binding_open = false;
        memset(ctl, 0, sizeof(*ctl));
        return rc;
    }
    if (req_handle_out) {
        *req_handle_out = handle;
    }
    return URA_OK;
}

int ipod_host_xfer_submit_stage_in(IPodHostXfer *xfer, uint64_t req_handle,
                                   uint8_t *buf, size_t len, uint64_t *cookie_out)
{
    HostControl *ctl;
    HostPacket *r;
    USBPacket *pkt;
    uint8_t *store;
    uint64_t cookie = 0;
    int rc;
    assert(qemu_mutex_iothread_locked());
    if (!xfer) {
        return URA_ERR_ARG;
    }
    if (cookie_out) {
        *cookie_out = 0;
    }
    if (xfer->fence_seen) {
        return URA_ERR_SESSION_GONE;
    }
    ctl = host_control_find(xfer, req_handle);
    if (!ctl || !ctl->open) {
        /* The record exists but its request ended (cancel / failed terminal /
         * bind closed): a staged IN can no longer belong to it. */
        return URA_ERR_SEQ_UNKNOWN;
    }
    if (!ctl->setup_retired || ctl->setup_status != USB_RET_SUCCESS) {
        /* Without an accepted SETUP there is no arm epoch to consume. */
        return URA_ERR_STATE;
    }
    /* Real USB control-transfer rule (USB 2.0 8.5.3): the status stage direction
     * is opposite to the data stage, and a transfer with NO data stage always
     * ends with an IN status transaction (device returns a ZLP). So a
     * zero-length IN token is the status stage of any wLength == 0 request -
     * including a bmRequestType direction bit of 0, which is what
     * SET_CONFIGURATION carries. A non-zero IN token is only ever the data stage
     * of a control-IN request. */
    if (len > URA_IN_STAGE_MAX) {
        return URA_ERR_ARG;
    }
    if (len == 0) {
        /* Status stage: only for a request that has no data stage at all. */
        if (ctl->declared != 0 || buf) {
            return URA_ERR_ARG;
        }
    } else {
        /* Data stage: only a control-IN request has one in this slice. */
        if (ctl->direction != 1 || ctl->declared == 0 || !buf) {
            return URA_ERR_ARG;
        }
    }
    pkt = g_new0(USBPacket, 1);
    store = len ? g_malloc(len) : NULL;
    r = host_packet_alloc(xfer);
    if (!r) {
        g_free(pkt);
        g_free(store);
        return URA_ERR_TABLE_FULL;
    }
    if (len) {
        if (buf) {
            memcpy(store, buf, len);
        } else {
            memset(store, 0, len);
        }
    }
    usb_packet_init(pkt);
    usb_packet_setup(pkt, USB_TOKEN_IN, &xfer->bridge->ep_ctl, 0,
                     ++xfer->next_packet_id, false, false);
    if (len) {
        usb_packet_addbuf(pkt, store, len);
    }
    r->pkt = pkt;
    r->buf = store;
    r->seq = ctl->seq;
    rc = ipod_raw_bridge_submit_packet(xfer->bridge, ctl->seq, pkt, &cookie);
    if (rc != URA_OK) {
        usb_packet_cleanup(pkt);
        g_free(pkt);
        g_free(store);
        memset(r, 0, sizeof(*r));
        return rc;
    }
    r->cookie = cookie;
    xfer->stats.stage_in_submits++;
    if (cookie_out) {
        *cookie_out = cookie;
    }
    return URA_OK;
}

/* Send the original eight SETUP bytes of an already bound control request as
 * exactly one USBPacket through the bridge's mandatory ingress wrapper. */
static int host_send_setup(IPodHostXfer *xfer, HostControl *ctl,
                           const uint8_t setup[8], uint64_t *cookie_out)
{
    HostPacket *r;
    USBPacket *pkt;
    uint8_t *buf;
    uint64_t cookie = 0;
    int rc;
    r = host_packet_alloc(xfer);
    pkt = g_new0(USBPacket, 1);
    buf = g_malloc(8);
    if (!r) {
        g_free(pkt);
        g_free(buf);
        return URA_ERR_TABLE_FULL;
    }
    memcpy(buf, setup, 8);
    usb_packet_init(pkt);
    usb_packet_setup(pkt, USB_TOKEN_SETUP, &xfer->bridge->ep_ctl, 0,
                     ++xfer->next_packet_id, false, false);
    usb_packet_addbuf(pkt, buf, 8);
    r->pkt = pkt;
    r->buf = buf;
    r->seq = ctl->seq;
    rc = ipod_raw_bridge_submit_packet(xfer->bridge, ctl->seq, pkt, &cookie);
    if (rc != URA_OK) {
        usb_packet_cleanup(pkt);
        g_free(pkt);
        g_free(buf);
        memset(r, 0, sizeof(*r));
        return rc;
    }
    r->cookie = cookie;
    ctl->setup_cookie = cookie;
    xfer->stats.submits++;
    if (cookie_out) {
        *cookie_out = cookie;
    }
    if (!r->live) {
        /* Retired synchronously (TERMINAL or NAK) inside submit_packet. */
        ctl->setup_retired = true;
        ctl->setup_status = r->status;
        ctl->setup_epoch = r->epoch;
    } else {
        ctl->setup_retired = false;
    }
    return URA_OK;
}

int ipod_host_xfer_retry_setup(IPodHostXfer *xfer, uint64_t req_handle,
                               uint64_t *cookie_out)
{
    HostControl *ctl;
    assert(qemu_mutex_iothread_locked());
    if (!xfer) {
        return URA_ERR_ARG;
    }
    if (cookie_out) {
        *cookie_out = 0;
    }
    if (xfer->fence_seen) {
        return URA_ERR_SESSION_GONE;
    }
    ctl = host_control_find(xfer, req_handle);
    if (!ctl) {
        return URA_ERR_SEQ_UNKNOWN;
    }
    if (!ctl->open) {
        return URA_ERR_STATE;
    }
    if (!ctl->setup_retired || ctl->setup_status != USB_RET_NAK) {
        /* Only a NAK keeps the request open for a fresh same-seq attempt. */
        return URA_ERR_STATE;
    }
    return host_send_setup(xfer, ctl, ctl->setup, cookie_out);
}

bool ipod_host_xfer_control_info(IPodHostXfer *xfer, uint64_t req_handle,
                                 ipod_host_control_info_t *out)
{
    HostControl *ctl;
    if (!xfer || !out || !req_handle) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    ctl = host_control_find(xfer, req_handle);
    if (!ctl) {
        return false;
    }
    out->req_handle = ctl->handle;
    out->packet_cookie = ctl->setup_cookie;
    out->seq = ctl->seq;
    out->direction = ctl->direction;
    out->declared_length = ctl->declared;
    out->open = ctl->open;
    out->setup_retired = ctl->setup_retired;
    out->setup_status = ctl->setup_status;
    out->setup_epoch = ctl->setup_epoch;
    return true;
}

int ipod_host_xfer_observe(IPodHostXfer *xfer, uint64_t req_handle,
                           ipod_host_observation_t *out)
{
    HostControl *ctl;
    const IPodUSBInStage *st;
    IPodUSBInResult corr;
    size_t len;
    assert(qemu_mutex_iothread_locked());
    if (!xfer || !out) {
        return URA_ERR_ARG;
    }
    memset(out, 0, sizeof(*out));
    ctl = host_control_find(xfer, req_handle);
    if (!ctl) {
        xfer->stats.observation_refusals++;
        return URA_ERR_SEQ_UNKNOWN;
    }
    if (!ctl->open) {
        /* Its request already ended; staged bytes cannot belong to it. */
        xfer->stats.observation_refusals++;
        return URA_ERR_STATE;
    }
    out->seq = ctl->seq;
    out->declared_length = ctl->declared;
    out->direction = ctl->direction;
    out->observation_only = true;
    st = xfer->controller ? &xfer->controller->in_stage : NULL;
    if (!st || !st->valid) {
        xfer->stats.observation_refusals++;
        return URA_ERR_SESSION_GONE;
    }
    if (!st->active) {
        /* Nothing staged: refuse rather than invent bytes. */
        xfer->stats.observation_refusals++;
        return URA_ERR_STATE;
    }
    /* The stage is a device singleton, so a staged id may be credited to exactly
     * one handle. The owner keeps the LAST attributed id as a tombstone: once a
     * handle's request ends, the same id can never be re-credited to a later
     * handle (that would report an earlier transfer's bytes as a new one). */
    corr = ipod_usb_in_stage_correlate(st, st->owner, st->generation, st->id);
    if (corr != IPOD_USB_IN_STAGED) {
        xfer->stats.observation_uncorrelated++;
        xfer->stats.observation_refusals++;
        return URA_ERR_STATE;
    }
    if (ctl->stage_recorded && ctl->stage_id == st->id) {
        /* Same handle, same stage: a repeat observation of one claim. */
    } else if (xfer->stage_claim_id == st->id) {
        /* This stage was already attributed - to another handle, or to a handle
         * whose request has since ended. Refuse instead of re-crediting it. */
        xfer->stats.observation_uncorrelated++;
        xfer->stats.observation_refusals++;
        return URA_ERR_STATE;
    } else {
        /* First attribution of this stage to this handle. The provenance is
         * captured NOW, not re-read later, so the report describes the stage as
         * it was when it was made. */
        xfer->stage_claim_id = st->id;
        xfer->stage_claim_handle = ctl->handle;
        xfer->stage_claim_owner = st->owner;
        xfer->stage_claim_generation = st->generation;
        xfer->stage_claim_epoch = xfer->controller
            ? ipod_classic_usb_setup_epoch(xfer->controller) : 0;
        ctl->stage_recorded = true;
        ctl->stage_owner = xfer->stage_claim_owner;
        ctl->stage_generation = xfer->stage_claim_generation;
        ctl->stage_id = xfer->stage_claim_id;
        ctl->stage_epoch = xfer->stage_claim_epoch;
    }
    /* Correlate against what this handle was credited with, so a stage that
     * moved under us is refused rather than misreported. */
    corr = ipod_usb_in_stage_correlate(st, ctl->stage_owner,
                                       ctl->stage_generation, ctl->stage_id);
    if (corr != IPOD_USB_IN_STAGED) {
        xfer->stats.observation_uncorrelated++;
        xfer->stats.observation_refusals++;
        return URA_ERR_STATE;
    }
    len = st->len;
    if (!len || len > sizeof(out->bytes)) {
        xfer->stats.observation_refusals++;
        return URA_ERR_STATE;
    }
    memcpy(out->bytes, st->payload, len);
    out->length = (uint32_t)len;
    out->staged = true;
    out->stamp_owner = ctl->stage_owner;
    out->stamp_generation = ctl->stage_generation;
    out->stamp_id = ctl->stage_id;
    out->setup_epoch = ctl->stage_epoch;
    xfer->stats.observations++;
    return URA_OK;
}

bool ipod_host_xfer_packet_info(IPodHostXfer *xfer, uint64_t cookie,
                                ipod_host_packet_info_t *out)
{
    unsigned i;
    if (!xfer || !out || !cookie) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    for (i = 0; i < IPOD_HOST_XFER_MAX_PACKETS; i++) {
        HostPacket *r = &xfer->packets[i];
        if (r->cookie != cookie) {
            continue;
        }
        out->cookie = r->cookie;
        out->seq = r->seq;
        out->live = r->live;
        out->retired = !r->live && r->reason != 0;
        out->reason = r->reason;
        out->status = r->status;
        out->was_async = r->was_async;
        out->in_submit = r->in_submit;
        out->attached = r->attached;
        out->epoch = r->epoch;
        out->order = r->order;
        return true;
    }
    return false;
}

int ipod_host_xfer_pump(IPodHostXfer *xfer, uint64_t cookie)
{
    int rc;
    assert(qemu_mutex_iothread_locked());
    if (!xfer) {
        return URA_ERR_ARG;
    }
    host_reap_deferred(xfer);
    if (xfer->fence_seen) {
        return URA_ERR_SESSION_GONE;
    }
    rc = ipod_raw_bridge_pump_packet(xfer->bridge, cookie);
    host_reap_deferred(xfer);
    return rc;
}

int ipod_host_xfer_cancel(IPodHostXfer *xfer)
{
    assert(qemu_mutex_iothread_locked());
    if (!xfer) {
        return URA_ERR_ARG;
    }
    if (xfer->fence_seen) {
        return URA_ERR_SESSION_GONE;
    }
    ipod_raw_bridge_cancel_request(xfer->bridge);
    xfer->binding_open = false;
    /* Everything the drain cancelled is finalized in the ledger; no control
     * record owns a request any more. The stage-id tombstone is deliberately
     * KEPT: it is what stops a later handle from re-crediting those bytes. */
    host_control_close_all(xfer);
    host_reap_deferred(xfer);
    return URA_OK;
}

bool ipod_host_xfer_binding_open(const IPodHostXfer *xfer)
{
    return xfer ? xfer->binding_open : false;
}

void ipod_host_xfer_get_stats(const IPodHostXfer *xfer,
                              ipod_host_xfer_stats_t *out)
{
    if (!xfer || !out) {
        return;
    }
    *out = xfer->stats;
}

const char *ipod_host_xfer_state_name(ipod_host_xfer_state_t state)
{
    switch (state) {
    case IPOD_HOST_XFER_STATE_FREE:
        return "free";
    case IPOD_HOST_XFER_STATE_SUBMITTED:
        return "submitted";
    case IPOD_HOST_XFER_STATE_RETIRED:
        return "retired";
    }
    return "unknown";
}
