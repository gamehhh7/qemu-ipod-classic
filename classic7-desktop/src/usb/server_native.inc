/*
 * Native link state, peer control and endpoint operations.
 * Private to ipod-host-server.c. All callbacks run under the same BQL.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
static int server_op_link_snapshot(IPodHostServer *srv, uint32_t length)
{
    uint32_t facts[8];
    uint64_t now;
    uint8_t reply[64] = {0};
    unsigned i;
    if (srv->mode != IPOD_HOST_MODE_NATIVE) {
        return server_reply_unsupported(srv, IPOD_HOST_OP_LINK_SNAPSHOT,
                                        IPOD_HOST_REASON_WRONG_MODE);
    }
    if (length) {
        return server_reply_refused(srv, IPOD_HOST_OP_LINK_SNAPSHOT, IPOD_HOST_REASON_MALFORMED);
    }
    ipod_classic_usb_link_snapshot(srv->controller, facts, &now);
    for (i = 0; i < 8; i++) {
        put_u32(reply + i * 4, facts[i]);
    }
    put_u64(reply + 32, now);
    put_u64(reply + 40, srv->controller->host_bus_policy.asserted_ns);
    put_u64(reply + 48, srv->controller->host_bus_policy.released_ns);
    put_u64(reply + 56, srv->controller->host_bus_policy.last_ns);
    return server_reply_ok(srv, IPOD_HOST_OP_LINK_SNAPSHOT, reply, sizeof(reply));
}

/* Dispatch one already-framed request. Returns -1 to end the connection. */

void ipod_classic_usb_rx_journal(IPodClassicUSBState *, const char *, uint32_t, uint32_t,
                                 const uint8_t *);
/* 0x30 SETUP(serial,token,setup8); 0x31 POLL_IN(serial,token,id,epoch);
 * 0x32 ACK_IN(serial,token,id,epoch,arm_nonce); 0x33 STATUS_OUT(same32).
 * Replies: result:i32,length:u32,id:u64,epoch:u64,nonce:u64,done:u32,bytes.
 * A completed native control does NOT complete an old bridge USB/IP URB.
 */
static int server_op_peer(IPodHostServer *srv, uint16_t op, const uint8_t *req, uint32_t length)
{
    uint8_t out[36 + 64] = {0};
    uint32_t expected = op == IPOD_HOST_OP_PEER_SETUP ? 24 : op == IPOD_HOST_OP_PEER_ACK ? 40 : 32;
    int result;
    uint32_t bytes = 0;
    if (srv->mode != IPOD_HOST_MODE_NATIVE) {
        return server_reply_unsupported(srv, op, IPOD_HOST_REASON_WRONG_MODE);
    }
    if (length != expected) {
        return server_reply_refused(srv, op, IPOD_HOST_REASON_MALFORMED);
    }
    if (!srv->session_open || srv->session_closed || !srv->host_bus_token) {
        return server_reply_refused(srv, op, IPOD_HOST_REASON_NO_SESSION);
    }
    if (get_u64(req) != srv->session_serial || get_u64(req + 8) != srv->host_bus_token) {
        return server_reply_refused(srv, op, IPOD_HOST_REASON_IDENTITY);
    }
    if (!server_bus_tokens_ready(srv)) {
        return server_reply_refused(srv, op, IPOD_HOST_REASON_RESET_RECOVERY);
    }
    if (srv->have_control) {
        return server_reply_refused(srv, op, IPOD_HOST_REASON_SESSION_BUSY);
    }
    if (op == IPOD_HOST_OP_PEER_SETUP) {
        if (srv->peer.open || srv->next_peer_id == UINT64_MAX) {
            return server_reply_refused(srv, op, IPOD_HOST_REASON_SESSION_BUSY);
        }
        ipod_classic_usb_rx_journal(srv->controller, "before_SETUP", op, 0, req + 16);
        result = ipod_classic_usb_peer_begin(srv->controller, &srv->peer, req + 16,
                                             srv->next_peer_id + 1);
        ipod_classic_usb_rx_journal(srv->controller, "after_SETUP", op, result, req + 16);
        if (result == IPOD_PEER_OK) {
            srv->next_peer_id++;
            srv->peer_mode = true;
        }
    } else {
        if (!srv->peer_mode || !srv->peer.open || get_u64(req + 16) != srv->peer.id ||
            get_u64(req + 24) != srv->peer.epoch) {
            return server_reply_refused(srv, op, IPOD_HOST_REASON_UNKNOWN_HANDLE);
        }
        if (op == IPOD_HOST_OP_PEER_POLL) {
            result = ipod_classic_usb_peer_poll(srv->controller, &srv->peer);
        } else if (op == IPOD_HOST_OP_PEER_ACK) {
            result = ipod_classic_usb_peer_ack(srv->controller, &srv->peer, get_u64(req + 32));
        } else {
            result = ipod_classic_usb_peer_status_out(srv->controller, &srv->peer);
        }
        if (op == IPOD_HOST_OP_PEER_POLL && result == IPOD_PEER_OK) {
            bytes = srv->peer.actual;
        }
    }
    if (op == IPOD_HOST_OP_PEER_ACK || op == IPOD_HOST_OP_PEER_STATUS) {
        ipod_classic_usb_rx_journal(srv->controller, "after_ACK_or_STATUS", op, result,
                                    srv->peer.setup);
    }
    put_u32(out, (uint32_t)result);
    put_u32(out + 4, bytes);
    put_u64(out + 8, srv->peer.id);
    put_u64(out + 16, srv->peer.epoch);
    put_u64(out + 24, srv->peer.packet_nonce);
    put_u32(out + 32, srv->peer.done);
    if (bytes) {
        memcpy(out + 36, srv->peer.data, bytes);
    }
    fprintf(stderr,
            "USBPEER op=%02x result=%d id=%" PRIu64 " epoch=%" PRIu64 " arm=%" PRIu64
            " bytes=%u done=%d vns=%" PRId64 "\n",
            op, result, srv->peer.id, srv->peer.epoch, srv->peer.packet_nonce, bytes,
            srv->peer.done, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    return server_send(srv, op, result < 0 ? IPOD_HOST_ST_NEGATIVE : IPOD_HOST_ST_OK, out,
                       36 + bytes);
}

/* op34 OUT: serial/token/ep/length/sequence/bytes; op35 IN: serial/token/ep/0;
 * op36 ACK: serial/token/ep/0/nonce. Replies result/length/nonce/bytes (LE).
 * OUT accepted sequences are consumed before reply; lost replies are terminal,
 * not permission to replay a write. IN polling pins bytes; ACK alone consumes.
 */
#include "native_pulse.inc"
#include "native_batch.inc"
static int server_op_bulk(IPodHostServer *srv, uint16_t op, const uint8_t *req, uint32_t length)
{
    uint8_t reply[16 + 512] = {0};
    unsigned ep, n = 0;
    uint64_t nonce = 0, seq;
    int rc;
    IPodBulkPacket *packet = NULL;
    if (srv->mode != IPOD_HOST_MODE_NATIVE) {
        return server_reply_unsupported(srv, op, IPOD_HOST_REASON_WRONG_MODE);
    }
    if (length < (op == IPOD_HOST_OP_BULK_IN ? 24 : 32)) {
        return server_reply_refused(srv, op, IPOD_HOST_REASON_MALFORMED);
    }
    ep = get_u32(req + 16);
    if (!ep || ep >= IPOD_DWC_EP_SLOTS || (op != IPOD_HOST_OP_BULK_OUT && get_u32(req + 20))) {
        return server_reply_refused(srv, op, IPOD_HOST_REASON_MALFORMED);
    }
    if (op == IPOD_HOST_OP_BULK_OUT) {
        n = get_u32(req + 20);
        if (n > 512 || length != 32 + n) {
            return server_reply_refused(srv, op, IPOD_HOST_REASON_MALFORMED);
        }
    } else if (length != (op == IPOD_HOST_OP_BULK_IN ? 24 : 32)) {
        return server_reply_refused(srv, op, IPOD_HOST_REASON_MALFORMED);
    }
    if (!srv->session_open || srv->session_closed || !srv->host_bus_token) {
        return server_reply_refused(srv, op, IPOD_HOST_REASON_NO_SESSION);
    }
    if (get_u64(req) != srv->session_serial || get_u64(req + 8) != srv->host_bus_token) {
        return server_reply_refused(srv, op, IPOD_HOST_REASON_IDENTITY);
    }
    if (!server_bus_tokens_ready(srv)) {
        return server_reply_refused(srv, op, IPOD_HOST_REASON_RESET_RECOVERY);
    }
    if (srv->have_control || srv->peer.open) {
        return server_reply_refused(srv, op, IPOD_HOST_REASON_SESSION_BUSY);
    }
    if (op == IPOD_HOST_OP_BULK_OUT) {
        seq = get_u64(req + 24);
        if (srv->bulk_out_sequence == UINT64_MAX || seq != srv->bulk_out_sequence + 1) {
            return server_reply_refused(srv, op, IPOD_HOST_REASON_UNKNOWN_HANDLE);
        }
        rc = ipod_classic_usb_bulk_out(srv->controller, ep, req + 32, n);
        if (rc == IPOD_BULK_OK) {
            srv->bulk_out_sequence = seq;
            nonce = seq;
        } else {
            n = 0;
        }
    } else if (op == IPOD_HOST_OP_BULK_IN) {
        rc = ipod_classic_usb_bulk_in(srv->controller, ep, &packet);
        if (rc == IPOD_BULK_OK) {
            n = packet->length;
            nonce = packet->nonce;
            memcpy(reply + 16, packet->bytes, n);
        }
    } else {
        nonce = get_u64(req + 24);
        rc = ipod_classic_usb_bulk_ack(srv->controller, ep, nonce);
    }
    put_u32(reply, rc);
    put_u32(reply + 4, n);
    put_u64(reply + 8, nonce);
    if (rc != IPOD_BULK_WAIT && (rc != IPOD_BULK_OK || srv->trace_packets)) {
        fprintf(stderr,
                "USBBULK op=%02x ep=%u result=%d bytes=%u nonce=%" PRIu64 " vns=%" PRId64 "\n", op,
                ep, rc, n, nonce, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
    return server_send(srv, op, rc < 0 ? IPOD_HOST_ST_NEGATIVE : IPOD_HOST_ST_OK, reply,
                       16 + (op == IPOD_HOST_OP_BULK_IN ? n : 0));
}

static int server_op_endpoint_snapshot(IPodHostServer *srv, const uint8_t *req, uint32_t length)
{
    unsigned ep, in;
    uint8_t out[48] = {0};
    IPodUSBRegisters *r;
    if (srv->mode != IPOD_HOST_MODE_NATIVE) {
        return server_reply_unsupported(srv, IPOD_HOST_OP_EP_SNAPSHOT, IPOD_HOST_REASON_WRONG_MODE);
    }
    if (length != 24 || !(ep = get_u32(req + 16)) || ep >= IPOD_DWC_EP_SLOTS ||
        (in = get_u32(req + 20)) > 1) {
        return server_reply_refused(srv, IPOD_HOST_OP_EP_SNAPSHOT, IPOD_HOST_REASON_MALFORMED);
    }
    if (!srv->session_open || srv->session_closed || !srv->host_bus_token) {
        return server_reply_refused(srv, IPOD_HOST_OP_EP_SNAPSHOT, IPOD_HOST_REASON_NO_SESSION);
    }
    if (get_u64(req) != srv->session_serial || get_u64(req + 8) != srv->host_bus_token) {
        return server_reply_refused(srv, IPOD_HOST_OP_EP_SNAPSHOT, IPOD_HOST_REASON_IDENTITY);
    }
    r = &srv->controller->regs;
    put_u32(out, 1);
    put_u32(out + 4, ep);
    put_u32(out + 8, in);
    put_u32(out + 12, in ? r->in_ctl[ep] : r->out_ctl[ep]);
    put_u32(out + 16, in ? r->in_tsiz[ep] : r->out_tsiz[ep]);
    put_u32(out + 20, in ? r->in_dma[ep] : r->out_dma[ep]);
    put_u32(out + 24, in ? r->in_int[ep] : r->out_int[ep]);
    put_u32(out + 28, ipod_usb_status(r));
    put_u64(out + 32, srv->controller->bulk.generation[in][ep]);
    put_u64(out + 40, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    return server_reply_ok(srv, IPOD_HOST_OP_EP_SNAPSHOT, out, sizeof(out));
}
