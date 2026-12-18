/*
 * Under BQL. One pending request per lease, 100 ms wall-clock deadline.
 * No synchronous guest execution and no uncertain replay after a lost reply.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
static void server_batch_cancel(IPodHostServer *srv)
{
    if (srv->batch_timer) {
        timer_del(srv->batch_timer);
    }
    if (srv->batch_deadline) {
        timer_del(srv->batch_deadline);
    }
    if (srv->batch_pending && srv->controller->bulk_arm_opaque == srv) {
        srv->controller->bulk_arm_notify = NULL;
        srv->controller->bulk_arm_opaque = NULL;
    }
    srv->batch_waiting = false;
    srv->batch_pending = false;
}

static void server_batch_finish(IPodHostServer *srv, int rc)
{
    C7BulkBatch *b = &srv->batch;
    uint16_t op = b->in ? IPOD_HOST_OP_BATCH_IN : IPOD_HOST_OP_BATCH_OUT;
    uint8_t *reply = b->buf;
    unsigned length = 16;
    server_batch_cancel(srv);
    put_u32(reply, rc);
    put_u32(reply + 4, b->at);
    if (b->in) {
        put_u64(reply + 8, b->first);
        put_u64(reply + 16, b->last);
        length = C7_IN_HEADER + b->at;
    } else {
        put_u64(reply + 8, srv->bulk_out_sequence);
    }
    if (srv->batch_timing && srv->batch_logged < 256) {
        ++srv->batch_logged;
        fprintf(stderr, "BULKBATCH in=%d rc=%d bytes=%u requested=%u ticks=%u "
                "naks=%u progress=%u start_vns=%" PRId64 " end_vns=%" PRId64
                " insns=%" PRId64 " ns_per_insn=%" PRId64 "\n",
                b->in, rc, b->at, b->size, srv->batch_ticks, srv->batch_naks,
                srv->batch_progress, srv->batch_started, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
                icount_enabled() ? icount_get_raw() - srv->batch_insns : 0,
                icount_enabled() ? icount_to_ns(1) : 0);
    }
    /* Even a terminal controller error must preserve the accepted prefix. */
    if (server_reply_ok(srv, op, reply, length) < 0) {
        server_close_client(srv);
        server_request_stop(srv);
    }
}

static void server_batch_expire(void *opaque)
{
    IPodHostServer *srv = opaque;
    if (srv->batch_pending) {
        server_batch_finish(srv, IPOD_BULK_WAIT);
    }
}

static void server_batch_schedule(IPodHostServer *srv, bool nak)
{
    C7BulkBatch *b = &srv->batch;
    IPodUSBRegisters *r = &srv->controller->regs;
    uint32_t size = b->in ? r->in_tsiz[b->ep] : r->out_tsiz[b->ep];
    unsigned programmed = (size >> 19) & 0x3ff;
    /* Prepay only slots the guest actually armed. A later arm can replace
     * a retry timer, but no packet runs in the MMIO callback. A watchdog
     * still observes stalls, resets, global NAK changes and missing IRQs. */
    srv->batch_waiting = nak || !srv->controller->bulk.armed[b->in][b->ep];
    b->slots = srv->batch_waiting ? C7_SLICE_PACKETS : MAX(1u, programmed);
    int64_t delay = srv->batch_waiting ? C7_NAK_NS : c7_batch_budget(b) * C7_TOKEN_NS;
    timer_mod(srv->batch_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + delay);
}

static void server_batch_armed(void *opaque, unsigned ep, bool in)
{
    IPodHostServer *srv = opaque;
    if (srv->batch_waiting && srv->batch_pending && srv->batch.ep == ep &&
        srv->batch.in == in) {
        server_batch_schedule(srv, false);
    }
}

static void server_batch_tick(void *opaque)
{
    IPodHostServer *srv = opaque;
    bool nak;
    int rc;
    assert(qemu_mutex_iothread_locked());
    if (!srv->batch_pending) {
        return;
    }
    if (!srv->client || srv->closing || !srv->session_open || srv->session_closed ||
        srv->session_serial != srv->batch_serial || srv->host_bus_token != srv->batch_token ||
        !server_bus_tokens_ready(srv)) {
        server_batch_finish(srv, IPOD_BULK_STALE);
        return;
    }
    unsigned before = srv->batch.at;
    ++srv->batch_ticks;
    rc = c7_batch_slice(&srv->batch, srv->controller, &srv->bulk_out_sequence, &nak);
    srv->batch_progress += srv->batch.at != before;
    if (rc != IPOD_BULK_WAIT) {
        server_batch_finish(srv, rc);
        return;
    }
    if (nak) {
        ++srv->batch_naks;
    }
    server_batch_schedule(srv, nak);
}

static int server_op_batch(IPodHostServer *srv, uint16_t op, const uint8_t *req, uint32_t length)
{
    bool in = op == IPOD_HOST_OP_BATCH_IN;
    C7BulkBatch *b = &srv->batch;
    unsigned ep, n;
    if (srv->mode != IPOD_HOST_MODE_NATIVE) {
        return server_reply_unsupported(srv, op, IPOD_HOST_REASON_WRONG_MODE);
    }
    if (length < 24) {
        return server_reply_refused(srv, op, IPOD_HOST_REASON_MALFORMED);
    }
    ep = get_u32(req + 16);
    n = get_u32(req + 20);
    if (!ep || ep >= IPOD_DWC_EP_SLOTS || n <= IPOD_BULK_MAX_PACKET || n > C7_BATCH_LIMIT ||
        (in ? (length != 24 || n % IPOD_BULK_MAX_PACKET) : length != 32 + n)) {
        return server_reply_refused(srv, op, IPOD_HOST_REASON_MALFORMED);
    }
    if (!srv->session_open || srv->session_closed || !srv->host_bus_token || srv->closing) {
        return server_reply_refused(srv, op, IPOD_HOST_REASON_NO_SESSION);
    }
    if (get_u64(req) != srv->session_serial || get_u64(req + 8) != srv->host_bus_token) {
        return server_reply_refused(srv, op, IPOD_HOST_REASON_IDENTITY);
    }
    if (srv->have_control || srv->peer.open || srv->pulse_pending ||
        srv->controller->bulk_arm_notify) {
        return server_reply_refused(srv, op, IPOD_HOST_REASON_SESSION_BUSY);
    }
    if (!server_bus_tokens_ready(srv)) {
        return server_reply_refused(srv, op, IPOD_HOST_REASON_RESET_RECOVERY);
    }
    if (!in) {
        unsigned packets = (n + IPOD_BULK_MAX_PACKET - 1) / IPOD_BULK_MAX_PACKET;
        if (srv->bulk_out_sequence > UINT64_MAX - packets ||
            get_u64(req + 24) != srv->bulk_out_sequence + 1) {
            return server_reply_refused(srv, op, IPOD_HOST_REASON_UNKNOWN_HANDLE);
        }
        memcpy(b->buf, req + 32, n);
    }
    if (!srv->batch_timer) {
        srv->batch_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, server_batch_tick, srv);
        srv->batch_deadline = timer_new_ms(QEMU_CLOCK_REALTIME, server_batch_expire, srv);
        srv->batch_timing = g_strcmp0(getenv("CLASSIC7_USB_TIMING"), "1") == 0;
    }
    b->in = in;
    b->ep = ep;
    b->size = n;
    b->at = 0;
    b->slots = C7_SLICE_PACKETS;
    b->first = b->last = 0;
    srv->batch_progress = srv->batch_naks = srv->batch_ticks = 0;
    srv->batch_token = srv->host_bus_token;
    srv->batch_serial = srv->session_serial;
    srv->batch_started = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (srv->batch_timing && icount_enabled()) {
        srv->batch_insns = icount_get_raw();
    }
    srv->controller->bulk_arm_opaque = srv;
    srv->controller->bulk_arm_notify = server_batch_armed;
    srv->batch_pending = true;
    timer_mod(srv->batch_deadline, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 100);
    server_batch_schedule(srv, false);
    return 0;
}
