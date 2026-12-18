/* Source-only pending bridge. No status/data success or controller commit.
 * SETUP software packet success follows actual accepted 8-byte DMA/STUP only.
 * No static USB descriptors; no USB/IP server, physical ACK or guest IRQ producer.
 */
#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/iov.h"
#include "qapi/error.h"
#include "hw/usb/raw-packet.h"
#include "hw/usb/ipod-raw-packet-bridge.h"
#include "hw/arm/ipod_classic/ura_qemu_binding.h"

#define IPOD_RAW_PACKET_SLOTS 16 /* bounded transport resources, not endpoint caps */
typedef struct {
    USBPacket *packet;
    uint64_t packet_id, cookie;
    uint32_t seq;
    bool used;
} IPodRawPacketSlot;
struct IPodRawPacketBridge {
    USBDevice parent_obj;
    IPodClassicUSBState *controller;
    bool controller_held, closing, bound, draining, controller_dead;
    bool session_detached, pending_unregister, unregister_completing;
    uint32_t seq;
    uint64_t next_cookie, observer_token, owner_generation, session_serial;
    unsigned submit_depth;
    ipod_raw_owner_notify_fn owner_cb;
    void *owner_arg;
    ura_backend_ops_t ops;
    ura_adapter_t *adapter;
    ura_session_t *session;
    IPodRawPacketSlot packets[IPOD_RAW_PACKET_SLOTS];
};
static uint64_t bridge_session_serial; /* BQL only; realize-assigned identity */
static void bridge_ref(void *dev)
{
    object_ref(OBJECT(dev));
}
static void bridge_unref(void *dev)
{
    object_unref(OBJECT(dev));
}
static IPodRawPacketSlot *slot_packet(IPodRawPacketBridge *s, USBPacket *p)
{
    unsigned i;
    for (i = 0; i < IPOD_RAW_PACKET_SLOTS; i++) {
        if (s->packets[i].used && s->packets[i].packet == p && s->packets[i].packet_id == p->id) {
            return &s->packets[i];
        }
    }
    return NULL;
}
static IPodRawPacketSlot *slot_cookie(IPodRawPacketBridge *s, uint64_t cookie)
{
    unsigned i;
    for (i = 0; i < IPOD_RAW_PACKET_SLOTS; i++) {
        if (s->packets[i].used && s->packets[i].cookie == cookie) {
            return &s->packets[i];
        }
    }
    return NULL;
}
static void owner_notify(IPodRawPacketBridge *s, ipod_raw_owner_notify_t *n)
{
    ipod_raw_owner_notify_fn cb = s->owner_cb;
    void *arg = s->owner_arg;
    if (!cb) {
        return; /* unregistered: retirements stay silent, never late */
    }
    n->owner_generation = s->owner_generation;
    n->session_serial = s->session_serial;
    n->session_attached = !s->session_detached && !!s->session;
    n->setup_epoch =
        (s->controller_held && s->controller) ? ipod_classic_usb_setup_epoch(s->controller) : 0;
    n->in_owner_submit = s->submit_depth != 0;
    object_ref(OBJECT(s)); /* bridge lifetime across the re-entrant callback */
    cb(USB_DEVICE(s), n, arg);
    object_unref(OBJECT(s));
}
/* Retire one transport slot and notify the owner exactly once. The caller
 * consumes any negative URA final FIRST; the per-slot transport ref drops
 * before the notification so the owner observes a balanced bridge. The
 * callback may free the packet storage (contract ipod-raw-packet-bridge.h §9):
 * nothing may touch the packet after this returns. */
static void slot_retire(IPodRawPacketBridge *s, IPodRawPacketSlot *slot, int reason, bool was_async)
{
    ipod_raw_owner_notify_t n;
    USBPacket *p = slot->packet;
    if (!slot->used) {
        return;
    }
    memset(&n, 0, sizeof(n));
    n.packet = p;
    n.cookie = slot->cookie;
    n.packet_id = slot->packet_id;
    n.seq = slot->seq;
    n.reason = reason;
    n.was_async = was_async;
    if (p) {
        n.packet_status = p->status;
    }
    memset(slot, 0, sizeof(*slot));
    object_unref(OBJECT(s)); /* transport ref taken at submit */
    owner_notify(s, &n);
}
static void bridge_abort_ura(IPodRawPacketBridge *s, uint32_t seq)
{
    ura_final_t final;
    int was;
    if (s->session) {
        (void)ura_unlink(s->session, seq, &final, &was);
    }
}
static void bridge_drain(IPodRawPacketBridge *s);
static void bridge_controller_lost(void *opaque, bool dead);
/* Core invokes this exactly once AFTER removing QUEUED or ASYNC from its queue.
 * It replaces the legacy class callback only for this optional interface. */
static void bridge_cancel_packet(USBDevice *dev, USBPacket *p, bool was_async)
{
    IPodRawPacketBridge *s = IPOD_RAW_PACKET_BRIDGE(dev);
    IPodRawPacketSlot *slot = slot_packet(s, p);
    assert(qemu_mutex_iothread_locked());
    if (!slot) {
        return;
    }
    object_ref(OBJECT(s));
    bridge_abort_ura(s, slot->seq); /* same ledger; terminal loser is suppressed */
    slot_retire(s, slot, IPOD_RAW_OWNER_CANCEL, was_async);
    if (!s->draining) {
        bridge_drain(s);
    }
    object_unref(OBJECT(s));
}
static void bridge_terminal_packet(USBDevice *dev, USBPacket *p)
{
    IPodRawPacketBridge *s = IPOD_RAW_PACKET_BRIDGE(dev);
    IPodRawPacketSlot *slot = slot_packet(s, p);
    int status = p->status; /* owner may free the packet inside the notification */
    assert(qemu_mutex_iothread_locked());
    if (!slot) {
        return;
    }
    object_ref(OBJECT(s));
    if (status != USB_RET_SUCCESS) {
        bridge_abort_ura(s, slot->seq);
    }
    slot_retire(s, slot, IPOD_RAW_OWNER_TERMINAL,
                false); /* before HCD callback may free packet storage */
    if (status != USB_RET_SUCCESS) {
        bridge_drain(s);
    }
    object_unref(OBJECT(s));
}
static void bridge_drain(IPodRawPacketBridge *s)
{
    USBDevice *dev = USB_DEVICE(s);
    unsigned i;
    if (s->draining) {
        return;
    }
    s->draining = true;
    /* No base-device assumption: explicitly remove ALL real EP0 queue entries.
     * Each cancel hook retires its slot and notifies its owner. */
    while (!QTAILQ_EMPTY(&dev->ep_ctl.queue)) {
        usb_cancel_packet(QTAILQ_FIRST(&dev->ep_ctl.queue));
    }
    for (i = 0; i < IPOD_RAW_PACKET_SLOTS; i++) {
        if (s->packets[i].used) {
            USBPacket *q = s->packets[i].packet;
            bridge_abort_ura(s, s->packets[i].seq);
            slot_retire(s, &s->packets[i], IPOD_RAW_OWNER_CANCEL,
                        q && q->state == USB_PACKET_ASYNC);
        }
    }
    if (s->bound) {
        ipod_raw_owner_notify_t n;
        uint32_t seq = s->seq;
        s->bound = false;
        bridge_abort_ura(s, seq); /* ledger closes before the owner notification */
        memset(&n, 0, sizeof(n));
        n.seq = seq;
        n.reason = IPOD_RAW_OWNER_BIND_CLOSED;
        owner_notify(s, &n);
    }
    /* Deferred unregister completion fence: the request came from inside a
     * retire callback of THIS drain. Every retirement has now been notified;
     * this fence is the owner's LAST callback, so the registration closes
     * here and no further callback can ever reach it. While the fence
     * callback runs, the registration is "completing": a redundant clear
     * from inside it is an idempotent URA_OK (this fence IS the
     * completion), never a fresh DEFERRED - otherwise the clear below
     * would leave a stale pending for whatever registers next. */
    if (s->pending_unregister) {
        ipod_raw_owner_notify_t n;
        s->pending_unregister = false;
        s->unregister_completing = true;
        memset(&n, 0, sizeof(n));
        n.reason = IPOD_RAW_OWNER_UNREGISTER_DONE;
        owner_notify(s, &n);
        s->unregister_completing = false;
        s->owner_cb = NULL;
        s->owner_arg = NULL;
        s->owner_generation++;
    }
    s->draining = false;
}
static bool bridge_live(IPodRawPacketBridge *s)
{
    return !s->closing && !s->controller_dead && s->controller_held && s->session && s->adapter &&
           DEVICE(s->controller)->realized && s->controller->in_stage.valid;
}
static void bridge_defer(USBPacket *p)
{
    /* QUEUED re-entry must not return NAK to usb_packet_complete_one(). */
    p->status = (p->state == USB_PACKET_QUEUED || p->state == USB_PACKET_ASYNC) ? USB_RET_ASYNC
                                                                                : USB_RET_NAK;
}
static void bridge_handle_packet(USBDevice *dev, USBPacket *p)
{
    IPodRawPacketBridge *s = IPOD_RAW_PACKET_BRIDGE(dev);
    IPodRawPacketSlot *slot = slot_packet(s, p);
    ura_packet_context_t context;
    assert(qemu_mutex_iothread_locked());
    p->actual_length = 0;
    if (!bridge_live(s) || !slot || !s->bound || slot->seq != s->seq || p->ep != &dev->ep_ctl ||
        p->parameter || p->stream || p->combined) {
        p->status = USB_RET_STALL;
        return;
    }
    if (ura_request_packet_context(s->session, slot->seq, &context) != URA_OK ||
        context.phase == URA_PACKET_TERMINAL) {
        p->status = USB_RET_STALL;
        return;
    }
    if (p->pid == USB_TOKEN_SETUP) {
        uint8_t setup[8];
        int result;
        if (p->iov.size != 8 || context.phase != URA_PACKET_WAIT_SETUP) {
            p->status = USB_RET_STALL;
            return;
        }
        if (iov_to_buf(p->iov.iov, p->iov.niov, 0, setup, 8) != 8) {
            p->status = USB_RET_STALL;
            return;
        }
        result = ura_deliver_setup_token(s->session, slot->seq, setup);
        if (result == URA_TOKEN_SETUP_ACCEPTED) {
            /* Software carrier acceptance only. Receiver already did DMA/STUP;
             * no second setup_event and no extra MMIO/register completion. */
            p->actual_length = 8;
            p->status = USB_RET_SUCCESS;
        } else if (result == URA_TOKEN_SETUP_DEFERRED) {
            bridge_defer(p);
        } else {
            p->status = USB_RET_STALL;
        }
        return;
    }
    if (p->pid == USB_TOKEN_IN) {
        if (context.phase == URA_PACKET_WAIT_SETUP) {
            bridge_defer(p);
            return;
        }
        if ((context.direction == 0 && context.length == 0 && p->iov.size != 0) ||
            (context.direction == 1 &&
             (context.length == 0 || p->iov.size == 0 || p->iov.size > URA_IN_STAGE_MAX))) {
            p->status = USB_RET_STALL;
            return;
        }
        (void)ura_pump(s->session); /* never delivers a token-driven SETUP */
        if (ura_request_packet_context(s->session, slot->seq, &context) != URA_OK ||
            context.phase == URA_PACKET_TERMINAL) {
            p->status = USB_RET_STALL;
            return;
        }
        /* IN/data may inspect the existing cached stage, never consume/ACK it. */
        if (context.direction == 1 && context.phase == URA_PACKET_DATA_STAGED) {
            uint8_t scratch[URA_IN_STAGE_MAX];
            uint32_t actual = 0;
            if (ura_request_retry_staged(s->session, slot->seq, scratch, sizeof(scratch),
                                         &actual) != URA_OK) {
                p->status = USB_RET_STALL;
                return;
            }
        }
        p->status = USB_RET_ASYNC; /* status/data commit remains unsupported */
        return;
    }
    /* STATUS_OUT and control-OUT data lack MMIO receive/commit semantics.
     * No generic fallback, no manufactured OUT/XFRC/ACK. */
    p->status = USB_RET_STALL;
}
bool ipod_raw_bridge_configure(USBDevice *dev, IPodClassicUSBState *controller, int carrier_speed,
                               Error **errp)
{
    IPodRawPacketBridge *s = IPOD_RAW_PACKET_BRIDGE(dev);
    assert(qemu_mutex_iothread_locked());
    if (dev->qdev.realized || s->controller_held || !controller ||
        (carrier_speed != USB_SPEED_FULL && carrier_speed != USB_SPEED_HIGH)) {
        error_setg(errp,
                   "raw bridge requires one pre-realize controller and explicit carrier speed");
        return false;
    }
    s->controller = controller;
    object_ref(OBJECT(controller));
    s->controller_held = true;
    if (!ipod_classic_usb_observer_register(controller, bridge_controller_lost, s,
                                            &s->observer_token)) {
        object_unref(OBJECT(controller));
        s->controller = NULL;
        s->controller_held = false;
        error_setg(errp, "raw bridge requires exclusive live-controller observer ownership");
        return false;
    }
    dev->speed = carrier_speed;
    dev->speedmask = 1u << carrier_speed;
    return true;
}
int ipod_raw_bridge_bind_request(USBDevice *dev, const ura_wire_submit_t *submit, ura_final_t *out)
{
    IPodRawPacketBridge *s = IPOD_RAW_PACKET_BRIDGE(dev);
    int result;
    assert(qemu_mutex_iothread_locked());
    if (!bridge_live(s) || s->bound || !submit || !out) {
        return URA_ERR_STATE;
    }
    result = ura_submit_deferred(s->session, submit, out);
    if (result == URA_OK && !out->has_final) {
        s->seq = submit->seq;
        s->bound = true;
    }
    return result;
}
int ipod_raw_bridge_submit_packet(USBDevice *dev, uint32_t seq, USBPacket *p, uint64_t *cookie)
{
    IPodRawPacketBridge *s = IPOD_RAW_PACKET_BRIDGE(dev);
    IPodRawPacketSlot *slot = NULL;
    unsigned i;
    assert(qemu_mutex_iothread_locked());
    if (cookie) {
        *cookie = 0;
    }
    if (!bridge_live(s) || dev->state != USB_STATE_DEFAULT || !dev->attached || !s->bound ||
        seq != s->seq || !p || !cookie || p->ep != &dev->ep_ctl || p->state != USB_PACKET_SETUP ||
        p->parameter || p->stream || p->combined) {
        return URA_ERR_ARG;
    }
    for (i = 0; i < IPOD_RAW_PACKET_SLOTS; i++) {
        if (s->packets[i].used && s->packets[i].packet == p) {
            return URA_ERR_STATE;
        }
        if (!s->packets[i].used && !slot) {
            slot = &s->packets[i];
        }
    }
    if (!slot || !s->next_cookie || s->next_cookie == UINT64_MAX) {
        return URA_ERR_TABLE_FULL;
    }
    *slot = (IPodRawPacketSlot){
        .packet = p, .packet_id = p->id, .cookie = s->next_cookie++, .seq = seq, .used = true};
    *cookie = slot->cookie;
    object_ref(OBJECT(s)); /* includes packets core QUEUES before dispatch */
    s->submit_depth++;
    usb_handle_packet(dev, p);
    /* Slot first: a sync terminal hook already retired the slot and the owner
     * callback may have freed the packet storage; while the slot lives the
     * storage is still owner-valid (no notification has fired for it).
     * The NAK retire still runs inside this submit call: submit_depth drops
     * only after it so the notification reports in_owner_submit=true. */
    if (slot->used && !usb_packet_is_inflight(p)) {
        /* NAK retire: packet attempt dead, URA request stays OPEN for a fresh
         * same-seq submission; sync completes were retired by terminal hook. */
        slot_retire(s, slot, IPOD_RAW_OWNER_NAK, false);
    }
    s->submit_depth--;
    return URA_OK;
}
int ipod_raw_bridge_pump_packet(USBDevice *dev, uint64_t cookie)
{
    IPodRawPacketBridge *s = IPOD_RAW_PACKET_BRIDGE(dev);
    IPodRawPacketSlot *slot;
    ura_packet_context_t context;
    int result = URA_OK;
    assert(qemu_mutex_iothread_locked());
    if (!bridge_live(s)) {
        ipod_raw_bridge_cancel_request(dev);
        return URA_ERR_SESSION_GONE;
    }
    slot = slot_cookie(s, cookie);
    if (!slot) {
        return URA_ERR_LATE;
    }
    if (slot->packet->id != slot->packet_id || !usb_packet_is_inflight(slot->packet)) {
        ipod_raw_bridge_cancel_request(dev);
        return URA_ERR_STATE;
    }
    /* Caller owns packet storage until cancel/drain. No timer holds raw pointers. */
    object_ref(OBJECT(s));
    if (slot->packet->state == USB_PACKET_ASYNC) {
        if (slot->packet->pid == USB_TOKEN_SETUP) {
            USBPacket *p = slot->packet;
            bridge_handle_packet(dev, p); /* same actual deferred SETUP packet */
            if (p->status != USB_RET_ASYNC) {
                /* Only actual receiver OK permits software SETUP success;
                 * negative packet failure is not a controller completion. */
                usb_packet_complete(dev, p);
            }
            object_unref(OBJECT(s));
            return URA_OK; /* p may be freed by HCD */
        }
        (void)ura_pump(s->session);
        if (ura_request_packet_context(s->session, slot->seq, &context) != URA_OK ||
            context.phase == URA_PACKET_TERMINAL) {
            bridge_drain(s);
            result = URA_ERR_STATE;
        }
    }
    object_unref(OBJECT(s));
    return result;
}
void ipod_raw_bridge_cancel_request(USBDevice *dev)
{
    IPodRawPacketBridge *s = IPOD_RAW_PACKET_BRIDGE(dev);
    assert(qemu_mutex_iothread_locked());
    object_ref(OBJECT(s));
    bridge_drain(s);
    object_unref(OBJECT(s));
}
int ipod_raw_bridge_poll_final(USBDevice *dev, ura_final_t *out)
{
    IPodRawPacketBridge *s = IPOD_RAW_PACKET_BRIDGE(dev);
    assert(qemu_mutex_iothread_locked());
    return s->session ? ura_poll_final(s->session, out) : URA_ERR_SESSION_GONE;
}
int ipod_raw_bridge_set_owner_notify(USBDevice *dev, ipod_raw_owner_notify_fn cb, void *owner,
                                     uint64_t *generation)
{
    IPodRawPacketBridge *s = IPOD_RAW_PACKET_BRIDGE(dev);
    bool pending = false;
    unsigned i;
    assert(qemu_mutex_iothread_locked());
    if (generation) {
        *generation = 0;
    }
    if (cb && !s->session) {
        return URA_ERR_SESSION_GONE;
    }
    if (s->unregister_completing) {
        /* The fence of THIS unregister is being delivered right now (either
         * exit: drain epilogue or inline non-drain). This check precedes
         * the idempotent fast path ON PURPOSE: the API has no parameter
         * separating an "identical re-registration" from a query of the
         * current one, and inside this window even the identical
         * callback+opaque pair MUST be refused - the epilogue clears the
         * registration the moment the fence returns, so an URA_OK here
         * (pre-fix behavior) would falsely promise continuation. A
         * redundant clear is an idempotent URA_OK - the in-flight fence is
         * the completion, no new pending is recorded and no further fence
         * will fire. Every non-NULL call returns URA_ERR_STATE; retry
         * after the fence returns. */
        if (cb) {
            return URA_ERR_STATE;
        }
        if (generation) {
            *generation = s->owner_generation;
        }
        return URA_OK;
    }
    if (cb == s->owner_cb && (cb == NULL || owner == s->owner_arg)) {
        if (generation) {
            *generation = s->owner_generation; /* idempotent, no change */
        }
        return URA_OK;
    }
    if (s->draining) {
        /* Called from a notification callback: the unregister cannot complete
         * inline (the drain still has retirements to notify). Never silence
         * them - the callback is KEPT, the fence at the end of this same
         * drain completes the unregister (contract §10). */
        if (cb) {
            return URA_ERR_STATE; /* re-registering inside a drain refused */
        }
        if (!s->owner_cb) {
            if (generation) {
                *generation = s->owner_generation;
            }
            return URA_OK; /* nothing registered: plain no-op */
        }
        s->pending_unregister = true;
        if (generation) {
            *generation = s->owner_generation; /* unchanged until fence */
        }
        return IPOD_RAW_OWNER_DEFERRED;
    }
    object_ref(OBJECT(s));
    if (s->owner_cb) {
        /* Complete the OLD registration first: flush still-live retirements
         * (notifications under the old generation), then the fence, then the
         * clear. A deferred request from inside that drain may already have
         * done all of this - then owner_cb is NULL here and we skip. */
        for (i = 0; i < IPOD_RAW_PACKET_SLOTS; i++) {
            pending = pending || s->packets[i].used;
        }
        pending = pending || s->bound;
        if (pending) {
            bridge_drain(s);
        }
        if (s->owner_cb) {
            ipod_raw_owner_notify_t n;
            /* Same completing window as the drain epilogue: a redundant
             * clear from inside this fence is an idempotent URA_OK handled
             * by the completing branch above, and can never schedule a
             * second fence or outlive this registration. */
            s->unregister_completing = true;
            memset(&n, 0, sizeof(n));
            n.reason = IPOD_RAW_OWNER_UNREGISTER_DONE;
            owner_notify(s, &n); /* LAST callback of the old registration */
            s->unregister_completing = false;
            s->owner_cb = NULL;
            s->owner_arg = NULL;
            s->owner_generation++;
        }
    }
    if (cb) {
        /* A pending request can never outlive its own registration (both
         * fence epilogues consume it), so this is belt-and-braces: a new
         * generation must never inherit a stale pending bit. */
        s->pending_unregister = false;
        s->owner_cb = cb;
        s->owner_arg = owner;
        s->owner_generation++;
    }
    if (generation) {
        *generation = s->owner_generation;
    }
    object_unref(OBJECT(s));
    return URA_OK;
}
static void bridge_flush(USBDevice *dev, USBEndpoint *ep)
{
    IPodRawPacketBridge *s = IPOD_RAW_PACKET_BRIDGE(dev);
    USBPacket *head;
    assert(qemu_mutex_iothread_locked());
    if (ep != &dev->ep_ctl) {
        return;
    }
    if (!bridge_live(s)) {
        bridge_drain(s);
        return;
    }
    head = QTAILQ_FIRST(&ep->queue);
    if (head) {
        IPodRawPacketSlot *slot = slot_packet(s, head);
        if (!slot || ipod_raw_bridge_pump_packet(dev, slot->cookie) != URA_OK) {
            bridge_drain(s);
        }
    }
    /* Normal HCD flush ends queueing, not the URB; keep live ASYNC pending.
     * Stale/error pump and closing flush explicitly drain the entire queue. */
}
static void bridge_controller_lost(void *opaque, bool dead)
{
    IPodRawPacketBridge *s = opaque;
    assert(qemu_mutex_iothread_locked());
    object_ref(OBJECT(s));
    if (dead) {
        s->controller_dead = true;
        if (s->observer_token) {
            bool removed =
                ipod_classic_usb_observer_unregister(s->controller, s, s->observer_token);
            assert(removed);
            s->observer_token = 0;
        }
    }
    bridge_drain(s); /* guarded; controller metadata is already cleared */
    object_unref(OBJECT(s));
}
static void bridge_reset(USBDevice *dev)
{
    IPodRawPacketBridge *s = IPOD_RAW_PACKET_BRIDGE(dev);
    int n;
    assert(qemu_mutex_iothread_locked());
    bridge_drain(s);
    if (s->session) {
        (void)ura_notify_bus_reset(s->session, &n);
    }
    /* Keep controller binding and session live for the next accepted SETUP.
     * This is metadata drain, not a fabricated S5L electrical reset/IRQ. */
}
static void bridge_realize(USBDevice *dev, Error **errp)
{
    IPodRawPacketBridge *s = IPOD_RAW_PACKET_BRIDGE(dev);
    assert(qemu_mutex_iothread_locked());
    dev->auto_attach = 0;
    if (!s->controller_held || !s->controller->in_stage.valid || s->adapter) {
        error_setg(errp, "raw bridge requires a configured live controller; no repeated realize");
        return;
    }
    s->ops = ura_qemu_backend_ops;
    s->ops.ref = bridge_ref;
    s->ops.unref = bridge_unref;
    s->adapter = ura_adapter_create();
    if (!s->adapter) {
        error_setg(errp, "raw bridge adapter allocation failed");
        return;
    }
    s->session = ura_attach(s->adapter, 1, 1, &s->ops, s->controller);
    if (!s->session) {
        ura_adapter_destroy(s->adapter);
        s->adapter = NULL;
        error_setg(errp, "raw bridge controller session attach failed");
        return;
    }
    s->closing = false;
    s->session_serial = ++bridge_session_serial;
    s->session_detached = false;
}
static void bridge_unrealize(USBDevice *dev)
{
    IPodRawPacketBridge *s = IPOD_RAW_PACKET_BRIDGE(dev);
    assert(qemu_mutex_iothread_locked());
    s->closing = true;
    if (s->observer_token) {
        bool removed = ipod_classic_usb_observer_unregister(s->controller, s, s->observer_token);
        assert(removed);
        s->observer_token = 0;
    }
    /* Establish ENODEV once before transport cancel notifications can UNLINK.
     * Later cancellation sees the detached session and cannot replace its final. */
    if (s->session) {
        (void)ura_detach(s->session);
    }
    s->session_detached = true; /* owner notifications report the detached state */
    bridge_drain(s);
    if (s->adapter) {
        ura_adapter_destroy(s->adapter);
        s->adapter = NULL;
        s->session = NULL;
    }
    if (s->controller_held) {
        object_unref(OBJECT(s->controller));
        s->controller_held = false;
        s->controller = NULL;
    }
}
static void bridge_instance_init(Object *obj)
{
    IPodRawPacketBridge *s = IPOD_RAW_PACKET_BRIDGE(obj);
    s->next_cookie = 1;
}
static void bridge_instance_finalize(Object *obj)
{
    IPodRawPacketBridge *s = IPOD_RAW_PACKET_BRIDGE(obj);
    unsigned i;
    assert(!s->adapter && !s->session);
    for (i = 0; i < IPOD_RAW_PACKET_SLOTS; i++) {
        assert(!s->packets[i].used);
    }
    if (s->observer_token) {
        bool removed = ipod_classic_usb_observer_unregister(s->controller, s, s->observer_token);
        assert(removed);
        s->observer_token = 0;
    }
    if (s->controller_held) {
        object_unref(OBJECT(s->controller));
    }
}
static void bridge_class_init(ObjectClass *klass, void *data)
{
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);
    USBRawPacketClass *raw = USB_RAW_PACKET_CLASS(klass);
    (void)data;
    uc->realize = bridge_realize;
    uc->unrealize = bridge_unrealize;
    uc->handle_reset = bridge_reset;
    uc->flush_ep_queue = bridge_flush;
    uc->product_desc = "Internal raw-token bridge (no USB descriptors)";
    raw->handle_packet = bridge_handle_packet;
    raw->cancel_packet = bridge_cancel_packet;
    raw->terminal_packet = bridge_terminal_packet;
}
static const TypeInfo bridge_info = {.name = TYPE_IPOD_RAW_PACKET_BRIDGE,
                                     .parent = TYPE_USB_DEVICE,
                                     .instance_size = sizeof(IPodRawPacketBridge),
                                     .instance_init = bridge_instance_init,
                                     .instance_finalize = bridge_instance_finalize,
                                     .class_init = bridge_class_init,
                                     .interfaces = (InterfaceInfo[]){{TYPE_USB_RAW_PACKET}, {}}};
static void bridge_register_types(void)
{
    type_register_static(&bridge_info);
}
type_init(bridge_register_types)
