/*
 * EP0 request lifecycle and test-only DMA windows.
 * Private to ipod-host-server.c. All callbacks run under the same BQL.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
/* -------------------------------------------------------- guest-side access */

/*
 * Program the real controller's EP0 OUT registers so that ONE 8-byte SETUP is
 * accepted into the declared synthetic RAM window. This is the same ordinary
 * MMIO sequence a firmware stand-in performs; it is NOT a packet or state
 * injection. It writes model registers through the device's own MemoryRegion.
 */
static bool server_ctrl_write(IPodHostServer *srv, uint32_t off, uint32_t value)
{
    MemTxResult res;

    /*
     * Native mode must never write model MMIO: the real firmware owns EP0. This
     * guard is belt-and-braces on top of the handler-level refusals, and the
     * counter it feeds is asserted to stay zero by the native harness.
     */
    if (srv->mode == IPOD_HOST_MODE_NATIVE) {
        return false;
    }
    res = memory_region_dispatch_write(&srv->controller->iomem, off, value, MO_32 | MO_LE,
                                       MEMTXATTRS_UNSPECIFIED);
    if (res == MEMTX_OK) {
        srv->stats.mmio_writes++;
        return true;
    }
    return false;
}

static bool server_arm_setup_receiver(IPodHostServer *srv, uint32_t dma_addr, uint32_t length)
{
    if (length == 0 || length > 64 || (dma_addr & 3)) {
        return false;
    }
    if (!server_ctrl_write(srv, REG_GAHBCFG, GAHBCFG_DMAEN)) {
        return false;
    }
    /* Clear a stale SETUP-done interrupt, then arm the OUT endpoint. */
    if (!server_ctrl_write(srv, REG_DOEPINT0, DOEPINT_STUP)) {
        return false;
    }
    if (!server_ctrl_write(srv, REG_DOEPCTL0, EPCTL_EPENA | DOEPCTL_USBACTEP)) {
        return false;
    }
    if (!server_ctrl_write(srv, REG_DOEPTSIZ0, DOEPTSIZ_PKTCNT1 | DOEPTSIZ_XFRSIZ8 | length)) {
        return false;
    }
    if (!server_ctrl_write(srv, REG_DOEPDMA0, dma_addr)) {
        return false;
    }
    srv->stats.arm_setup_calls++;
    return true;
}

/*
 * Program the real controller's EP0 IN registers so a subsequent IN token can
 * stage up to `length` bytes from the declared synthetic RAM source window.
 * Again: model register writes only, no packet or completion fabrication.
 */
static bool server_arm_synthetic_in(IPodHostServer *srv, uint32_t dma_addr, uint32_t length)
{
    if (length == 0 || length > IPOD_HOST_RAM_IN_MAX || (dma_addr & 3)) {
        return false;
    }
    if (!server_ctrl_write(srv, REG_GAHBCFG, GAHBCFG_DMAEN)) {
        return false;
    }
    if (!server_ctrl_write(srv, REG_DIEPDMA0, dma_addr)) {
        return false;
    }
    if (!server_ctrl_write(srv, REG_DIEPTSIZ0, DIEPTSIZ_PKTCNT1 | DIEPTSIZ_XFRSIZ | length)) {
        return false;
    }
    /* EPENA|CNAK last: the controller arm sequence requires the enable last. */
    if (!server_ctrl_write(srv, REG_DIEPCTL0, EPCTL_EPENA | EPCTL_CNAK | DIEPCTL_USBACTEP)) {
        return false;
    }
    srv->stats.arm_in_calls++;
    return true;
}

/* Read back the declared synthetic SETUP window through the address space. */
static bool server_read_setup_window(IPodHostServer *srv, uint8_t *out, uint32_t *actual)
{
    if (address_space_read(&address_space_memory, srv->ram_base, MEMTXATTRS_UNSPECIFIED, out,
                           IPOD_HOST_RAM_SETUP_LEN) != MEMTX_OK) {
        return false;
    }
    *actual = IPOD_HOST_RAM_SETUP_LEN;
    srv->stats.setup_dma_reads++;
    return true;
}

/*
 * Turn the owner's packet retirement record into the protocol's explicit
 * outcome. "ACCEPTED" only ever means the copied controller receiver accepted
 * the 8 SETUP bytes and performed its single DMA; it is NOT an ACK, an XFRC, a
 * status completion or a URB success.
 */
static uint16_t server_setup_outcome(IPodHostXfer *xfer, uint64_t cookie,
                                     ipod_host_packet_info_t *pi_out)
{
    ipod_host_packet_info_t pi;

    memset(&pi, 0, sizeof(pi));
    if (!cookie || !ipod_host_xfer_packet_info(xfer, cookie, &pi)) {
        return IPOD_HOST_SETUP_PENDING;
    }
    if (pi_out) {
        *pi_out = pi;
    }
    if (!pi.retired) {
        /* Still parked in the transport: the honest answer is "pending". */
        return IPOD_HOST_SETUP_PENDING;
    }
    if (pi.status == USB_RET_SUCCESS) {
        return IPOD_HOST_SETUP_ACCEPTED;
    }
    if (pi.status == USB_RET_NAK) {
        return IPOD_HOST_SETUP_NAK;
    }
    return IPOD_HOST_SETUP_NEGATIVE;
}

static int server_reply_setup(IPodHostServer *srv, uint16_t op, uint64_t handle, uint64_t cookie,
                              const ipod_host_control_info_t *ci)
{
    uint8_t out[40];
    ipod_host_packet_info_t pi;

    memset(&pi, 0, sizeof(pi));
    memset(out, 0, sizeof(out));
    put_u64(out + 0, handle);
    put_u64(out + 8, cookie);
    put_u32(out + 16, ci->seq);
    put_u16(out + 20, server_setup_outcome(srv->xfer, cookie, &pi));
    put_u16(out + 22, 0);
    put_u32(out + 24, (uint32_t)ci->setup_status);
    put_u64(out + 28, ci->setup_epoch);
    return server_reply_ok(srv, op, out, 36);
}

static int server_op_submit_setup(IPodHostServer *srv, const uint8_t *req, uint32_t req_len)
{
    uint64_t handle = 0;
    int final_status = 0;
    int rc;
    ipod_host_control_info_t ci;

    if (req_len != 8) {
        return server_reply_refused(srv, IPOD_HOST_OP_SUBMIT_SETUP, IPOD_HOST_REASON_MALFORMED);
    }
    if (!srv->session_open) {
        return server_reply_refused(srv, IPOD_HOST_OP_SUBMIT_SETUP, IPOD_HOST_REASON_NO_SESSION);
    }
    if (!server_bus_tokens_ready(srv)) {
        return server_reply_refused(srv, IPOD_HOST_OP_SUBMIT_SETUP,
                                    IPOD_HOST_REASON_RESET_RECOVERY);
    }
    if (srv->have_control) {
        /* One control request per session keeps the ledger bound explicit. */
        return server_reply_refused(srv, IPOD_HOST_OP_SUBMIT_SETUP, IPOD_HOST_REASON_SESSION_BUSY);
    }

    rc = ipod_host_xfer_submit_control(srv->xfer, req, &handle, &final_status);
    srv->stats.setup_submits++;
    if (rc == IPOD_HOST_XFER_REJECTED) {
        return server_reply_negative(srv, IPOD_HOST_OP_SUBMIT_SETUP, final_status,
                                     IPOD_HOST_REASON_BACKEND);
    }
    if (rc != 0) {
        return server_reply_negative(srv, IPOD_HOST_OP_SUBMIT_SETUP, rc, IPOD_HOST_REASON_BACKEND);
    }

    srv->have_control = true;
    srv->control_handle = handle;

    memset(&ci, 0, sizeof(ci));
    (void)ipod_host_xfer_control_info(srv->xfer, handle, &ci);
    return server_reply_setup(srv, IPOD_HOST_OP_SUBMIT_SETUP, handle, ci.packet_cookie, &ci);
}

static int server_op_retry_setup(IPodHostServer *srv, const uint8_t *req, uint32_t req_len)
{
    uint64_t handle;
    uint64_t cookie = 0;
    int rc;
    ipod_host_control_info_t ci;

    /* handle(8) */
    if (req_len != 8) {
        return server_reply_refused(srv, IPOD_HOST_OP_RETRY_SETUP, IPOD_HOST_REASON_MALFORMED);
    }
    if (!srv->session_open) {
        return server_reply_refused(srv, IPOD_HOST_OP_RETRY_SETUP, IPOD_HOST_REASON_NO_SESSION);
    }
    if (!server_bus_tokens_ready(srv)) {
        return server_reply_refused(srv, IPOD_HOST_OP_RETRY_SETUP, IPOD_HOST_REASON_RESET_RECOVERY);
    }
    handle = get_u64(req);
    if (!srv->have_control || handle != srv->control_handle) {
        return server_reply_refused(srv, IPOD_HOST_OP_RETRY_SETUP, IPOD_HOST_REASON_UNKNOWN_HANDLE);
    }
    rc = ipod_host_xfer_retry_setup(srv->xfer, handle, &cookie);
    if (rc != 0) {
        /* A retry is only legal after a NAK retirement; anything else is a
         * negative answer, never a fabricated acceptance. */
        return server_reply_negative(srv, IPOD_HOST_OP_RETRY_SETUP, rc, IPOD_HOST_REASON_BAD_SHAPE);
    }
    memset(&ci, 0, sizeof(ci));
    (void)ipod_host_xfer_control_info(srv->xfer, handle, &ci);
    return server_reply_setup(srv, IPOD_HOST_OP_RETRY_SETUP, handle, ci.packet_cookie, &ci);
}

static int server_op_stage_in(IPodHostServer *srv, const uint8_t *req, uint32_t req_len)
{
    uint8_t out[24];
    uint8_t buf[IPOD_HOST_RAM_IN_MAX];
    uint64_t handle;
    uint64_t cookie = 0;
    uint32_t length;
    int rc;

    /* handle(8) + length(4) = 12 */
    if (req_len != 12) {
        return server_reply_refused(srv, IPOD_HOST_OP_STAGE_IN, IPOD_HOST_REASON_MALFORMED);
    }
    if (!srv->session_open) {
        return server_reply_refused(srv, IPOD_HOST_OP_STAGE_IN, IPOD_HOST_REASON_NO_SESSION);
    }
    if (!server_bus_tokens_ready(srv)) {
        return server_reply_refused(srv, IPOD_HOST_OP_STAGE_IN, IPOD_HOST_REASON_RESET_RECOVERY);
    }
    handle = get_u64(req);
    length = get_u32(req + 8);
    if (!srv->have_control || handle != srv->control_handle) {
        return server_reply_refused(srv, IPOD_HOST_OP_STAGE_IN, IPOD_HOST_REASON_UNKNOWN_HANDLE);
    }
    if (length > IPOD_HOST_RAM_IN_MAX) {
        return server_reply_refused(srv, IPOD_HOST_OP_STAGE_IN, IPOD_HOST_REASON_OVERSIZE);
    }

    if (length == 0) {
        /* Status stage of a no-data request: zero-length IN, no caller buffer. */
        rc = ipod_host_xfer_submit_stage_in(srv->xfer, handle, NULL, 0, &cookie);
    } else {
        rc = ipod_host_xfer_submit_stage_in(srv->xfer, handle, buf, length, &cookie);
    }
    srv->stats.stage_in_submits++;
    if (rc != 0) {
        return server_reply_negative(srv, IPOD_HOST_OP_STAGE_IN, rc, IPOD_HOST_REASON_BAD_SHAPE);
    }

    memset(out, 0, sizeof(out));
    put_u64(out + 0, cookie);
    put_u32(out + 8, length);
    put_u32(out + 12, 0);
    put_u64(out + 16, handle);
    return server_reply_ok(srv, IPOD_HOST_OP_STAGE_IN, out, sizeof(out));
}

static int server_op_observe(IPodHostServer *srv, const uint8_t *req, uint32_t req_len)
{
    uint8_t out[8 + 4 + 4 + 1 + 3 + 4 + 8 * 4 + IPOD_HOST_PROTO_MAX_PAYLOAD];
    ipod_host_observation_t obs;
    uint64_t handle;
    uint32_t off = 0;
    int rc;

    if (req_len != 8) {
        return server_reply_refused(srv, IPOD_HOST_OP_OBSERVE, IPOD_HOST_REASON_MALFORMED);
    }
    if (!srv->session_open) {
        return server_reply_refused(srv, IPOD_HOST_OP_OBSERVE, IPOD_HOST_REASON_NO_SESSION);
    }
    handle = get_u64(req);
    if (!srv->have_control || handle != srv->control_handle) {
        return server_reply_refused(srv, IPOD_HOST_OP_OBSERVE, IPOD_HOST_REASON_UNKNOWN_HANDLE);
    }

    memset(&obs, 0, sizeof(obs));
    rc = ipod_host_xfer_observe(srv->xfer, handle, &obs);
    if (rc == URA_ERR_STATE) {
        return server_reply_refused(srv, IPOD_HOST_OP_OBSERVE, IPOD_HOST_REASON_NOTHING_STAGED);
    }
    if (rc != 0) {
        return server_reply_negative(srv, IPOD_HOST_OP_OBSERVE, rc, IPOD_HOST_REASON_BACKEND);
    }
    srv->stats.observations++;

    memset(out, 0, sizeof(out));
    put_u32(out + off, obs.length);
    off += 4;
    put_u32(out + off, obs.declared_length);
    off += 4;
    out[off++] = obs.direction;
    /*
     * Provenance is a statement about where the bytes could have come from, so
     * it is derived from the mode: a native observation can only ever be guest
     * RAM the real firmware staged from, never the fixture's synthetic window.
     */
    out[off++] = (srv->mode == IPOD_HOST_MODE_NATIVE) ? (uint8_t)IPOD_HOST_SOURCE_GUEST_RAM
                                                      : (uint8_t)IPOD_HOST_SOURCE_SYNTHETIC_RAM;
    out[off++] = 1; /* observation_only: always true in this slice */
    out[off++] = obs.staged ? 1 : 0;
    put_u32(out + off, obs.seq);
    off += 4;
    put_u64(out + off, obs.setup_epoch);
    off += 8;
    put_u64(out + off, obs.stamp_owner);
    off += 8;
    put_u64(out + off, obs.stamp_generation);
    off += 8;
    put_u64(out + off, obs.stamp_id);
    off += 8;
    memcpy(out + off, obs.bytes, obs.length);
    off += obs.length;
    return server_reply_ok(srv, IPOD_HOST_OP_OBSERVE, out, off);
}

static int server_op_query_control(IPodHostServer *srv, const uint8_t *req, uint32_t req_len)
{
    uint8_t out[40];
    ipod_host_control_info_t ci;
    uint64_t handle;

    if (req_len != 8) {
        return server_reply_refused(srv, IPOD_HOST_OP_QUERY_CONTROL, IPOD_HOST_REASON_MALFORMED);
    }
    if (!srv->session_open) {
        return server_reply_refused(srv, IPOD_HOST_OP_QUERY_CONTROL, IPOD_HOST_REASON_NO_SESSION);
    }
    handle = get_u64(req);
    memset(&ci, 0, sizeof(ci));
    if (!ipod_host_xfer_control_info(srv->xfer, handle, &ci)) {
        return server_reply_refused(srv, IPOD_HOST_OP_QUERY_CONTROL,
                                    IPOD_HOST_REASON_UNKNOWN_HANDLE);
    }
    memset(out, 0, sizeof(out));
    put_u64(out + 0, ci.req_handle);
    put_u64(out + 8, ci.packet_cookie);
    put_u32(out + 16, ci.seq);
    out[20] = ci.direction;
    out[21] = ci.open ? 1 : 0;
    out[22] = ci.setup_retired ? 1 : 0;
    out[23] = 0;
    put_u32(out + 24, ci.declared_length);
    put_u32(out + 28, (uint32_t)ci.setup_status);
    put_u64(out + 32, ci.setup_epoch);
    return server_reply_ok(srv, IPOD_HOST_OP_QUERY_CONTROL, out, sizeof(out));
}

static int server_op_query_packet(IPodHostServer *srv, const uint8_t *req, uint32_t req_len)
{
    uint8_t out[48];
    ipod_host_packet_info_t pi;
    uint64_t cookie;

    if (req_len != 8) {
        return server_reply_refused(srv, IPOD_HOST_OP_QUERY_PACKET, IPOD_HOST_REASON_MALFORMED);
    }
    if (!srv->session_open) {
        return server_reply_refused(srv, IPOD_HOST_OP_QUERY_PACKET, IPOD_HOST_REASON_NO_SESSION);
    }
    cookie = get_u64(req);
    memset(&pi, 0, sizeof(pi));
    if (!ipod_host_xfer_packet_info(srv->xfer, cookie, &pi)) {
        return server_reply_refused(srv, IPOD_HOST_OP_QUERY_PACKET,
                                    IPOD_HOST_REASON_UNKNOWN_COOKIE);
    }
    memset(out, 0, sizeof(out));
    put_u64(out + 0, pi.cookie);
    put_u32(out + 8, pi.seq);
    put_u32(out + 12, (uint32_t)pi.reason);
    put_u32(out + 16, (uint32_t)pi.status);
    out[20] = pi.retired ? 1 : 0;
    out[21] = pi.live ? 1 : 0;
    out[22] = pi.was_async ? 1 : 0;
    out[23] = pi.in_submit ? 1 : 0;
    out[24] = pi.attached ? 1 : 0;
    out[25] = 0;
    out[26] = 0;
    out[27] = 0;
    put_u64(out + 28, pi.epoch);
    put_u64(out + 36, pi.order);
    return server_reply_ok(srv, IPOD_HOST_OP_QUERY_PACKET, out, 44);
}

static int server_op_pump(IPodHostServer *srv, const uint8_t *req, uint32_t req_len)
{
    uint8_t out[8];
    uint64_t cookie;
    int rc;

    if (req_len != 8) {
        return server_reply_refused(srv, IPOD_HOST_OP_PUMP, IPOD_HOST_REASON_MALFORMED);
    }
    if (!srv->session_open) {
        return server_reply_refused(srv, IPOD_HOST_OP_PUMP, IPOD_HOST_REASON_NO_SESSION);
    }
    cookie = get_u64(req);
    rc = ipod_host_xfer_pump(srv->xfer, cookie);
    if (rc == URA_ERR_LATE) {
        return server_reply_refused(srv, IPOD_HOST_OP_PUMP, IPOD_HOST_REASON_UNKNOWN_COOKIE);
    }
    if (rc != 0) {
        return server_reply_negative(srv, IPOD_HOST_OP_PUMP, rc, IPOD_HOST_REASON_BACKEND);
    }
    memset(out, 0, sizeof(out));
    put_u64(out + 0, cookie);
    return server_reply_ok(srv, IPOD_HOST_OP_PUMP, out, sizeof(out));
}

static int server_op_cancel(IPodHostServer *srv, const uint8_t *req, uint32_t req_len)
{
    uint8_t out[8];
    int rc;

    if (req_len != 0) {
        return server_reply_refused(srv, IPOD_HOST_OP_CANCEL, IPOD_HOST_REASON_MALFORMED);
    }
    if (!srv->session_open) {
        return server_reply_refused(srv, IPOD_HOST_OP_CANCEL, IPOD_HOST_REASON_NO_SESSION);
    }
    rc = ipod_host_xfer_cancel(srv->xfer);
    /* The drain closes every control record; the handle is now stale. */
    srv->have_control = false;
    srv->control_handle = 0;
    if (rc != 0) {
        return server_reply_negative(srv, IPOD_HOST_OP_CANCEL, rc, IPOD_HOST_REASON_BACKEND);
    }
    memset(out, 0, sizeof(out));
    put_u64(out + 0, srv->session_serial);
    return server_reply_ok(srv, IPOD_HOST_OP_CANCEL, out, sizeof(out));
}

static int server_op_arm_synthetic_in(IPodHostServer *srv, const uint8_t *req, uint32_t req_len)
{
    uint8_t out[16];
    uint32_t offset;
    uint32_t length;

    /*
     * Native mode has no synthetic source window and must not program model
     * MMIO. Refuse before reading the request so nothing can be misread as a
     * range or session error.
     */
    if (srv->mode == IPOD_HOST_MODE_NATIVE) {
        return server_reply_synthetic_only(srv, IPOD_HOST_OP_ARM_SYNTHETIC_IN);
    }
    /* offset(4) + length(4) */
    if (req_len != 8) {
        return server_reply_refused(srv, IPOD_HOST_OP_ARM_SYNTHETIC_IN, IPOD_HOST_REASON_MALFORMED);
    }
    if (!srv->session_open) {
        return server_reply_refused(srv, IPOD_HOST_OP_ARM_SYNTHETIC_IN,
                                    IPOD_HOST_REASON_NO_SESSION);
    }
    offset = get_u32(req);
    length = get_u32(req + 4);
    if (length == 0 || length > IPOD_HOST_RAM_IN_MAX || offset != IPOD_HOST_RAM_IN_OFFSET ||
        offset + length > srv->ram_size) {
        return server_reply_refused(srv, IPOD_HOST_OP_ARM_SYNTHETIC_IN, IPOD_HOST_REASON_RANGE);
    }
    if (!server_arm_synthetic_in(srv, (uint32_t)(srv->ram_base + offset), length)) {
        return server_reply_negative(srv, IPOD_HOST_OP_ARM_SYNTHETIC_IN, -1,
                                     IPOD_HOST_REASON_BACKEND);
    }
    memset(out, 0, sizeof(out));
    put_u32(out + 0, offset);
    put_u32(out + 4, length);
    put_u64(out + 8, srv->ram_base + offset);
    return server_reply_ok(srv, IPOD_HOST_OP_ARM_SYNTHETIC_IN, out, sizeof(out));
}

static int server_op_arm_setup_receiver(IPodHostServer *srv, const uint8_t *req, uint32_t req_len)
{
    uint8_t out[8];

    if (srv->mode == IPOD_HOST_MODE_NATIVE) {
        return server_reply_synthetic_only(srv, IPOD_HOST_OP_ARM_SETUP_RECEIVER);
    }
    if (req_len != 4) {
        return server_reply_refused(srv, IPOD_HOST_OP_ARM_SETUP_RECEIVER,
                                    IPOD_HOST_REASON_MALFORMED);
    }
    if (!srv->session_open) {
        return server_reply_refused(srv, IPOD_HOST_OP_ARM_SETUP_RECEIVER,
                                    IPOD_HOST_REASON_NO_SESSION);
    }
    if (!server_arm_setup_receiver(srv, (uint32_t)(srv->ram_base + IPOD_HOST_RAM_SETUP_OFFSET),
                                   get_u32(req))) {
        return server_reply_negative(srv, IPOD_HOST_OP_ARM_SETUP_RECEIVER, -1,
                                     IPOD_HOST_REASON_BACKEND);
    }
    memset(out, 0, sizeof(out));
    put_u32(out + 0, IPOD_HOST_RAM_SETUP_OFFSET);
    put_u32(out + 4, IPOD_HOST_RAM_SETUP_LEN);
    return server_reply_ok(srv, IPOD_HOST_OP_ARM_SETUP_RECEIVER, out, sizeof(out));
}

static int server_op_read_setup_dma(IPodHostServer *srv, const uint8_t *req, uint32_t req_len)
{
    uint8_t out[4 + IPOD_HOST_RAM_SETUP_LEN];
    uint8_t bytes[IPOD_HOST_RAM_SETUP_LEN];
    uint32_t actual = 0;

    /*
     * The synthetic read-back reads the fixture's declared window. Native mode
     * has no such window, and must never fall back to a fixed address: the only
     * legal native read-back is READ_NATIVE_SETUP, which is bound to whatever
     * address the firmware itself programmed into DOEPDMA0.
     */
    if (srv->mode == IPOD_HOST_MODE_NATIVE) {
        return server_reply_synthetic_only(srv, IPOD_HOST_OP_READ_SETUP_DMA);
    }
    if (req_len != 0) {
        return server_reply_refused(srv, IPOD_HOST_OP_READ_SETUP_DMA, IPOD_HOST_REASON_MALFORMED);
    }
    if (!srv->session_open) {
        return server_reply_refused(srv, IPOD_HOST_OP_READ_SETUP_DMA, IPOD_HOST_REASON_NO_SESSION);
    }
    if (!server_read_setup_window(srv, bytes, &actual)) {
        return server_reply_negative(srv, IPOD_HOST_OP_READ_SETUP_DMA, -1,
                                     IPOD_HOST_REASON_BACKEND);
    }
    memset(out, 0, sizeof(out));
    put_u32(out + 0, actual);
    memcpy(out + 4, bytes, actual);
    return server_reply_ok(srv, IPOD_HOST_OP_READ_SETUP_DMA, out, 4 + actual);
}
