/*
 * Read-only controller snapshots and transport counters.
 * Private to ipod-host-server.c. All callbacks run under the same BQL.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
/*
 * Native-only observation ops. These read; they never write. There is no op
 * anywhere in this protocol that can write guest RAM, a model register, a
 * USBPacket field, guest PC, or an IRQ line.
 */

/* Real machine controller identity + the honest statement of what is absent. */
static int server_op_native_info(IPodHostServer *srv, const uint8_t *req, uint32_t req_len)
{
    uint8_t out[48];
    const IPodUSBRegisters *r;
    uint32_t caps;

    if (req_len != 0) {
        return server_reply_refused(srv, IPOD_HOST_OP_NATIVE_INFO, IPOD_HOST_REASON_MALFORMED);
    }
    if (srv->mode != IPOD_HOST_MODE_NATIVE) {
        /* The synthetic server has no machine controller to describe. */
        srv->stats.refusals++;
        return server_reply_refused(srv, IPOD_HOST_OP_NATIVE_INFO, IPOD_HOST_REASON_WRONG_MODE);
    }
    if (!srv->controller) {
        return server_reply_refused(srv, IPOD_HOST_OP_NATIVE_INFO, IPOD_HOST_REASON_BACKEND);
    }

    r = &srv->controller->regs;
    caps = IPOD_HOST_CAP_OBSERVATION_ONLY | IPOD_HOST_CAP_NATIVE_CONTROLLER |
           IPOD_HOST_CAP_BUS_RESET_EVENTS | (1u << 8) | IPOD_HOST_CAP_BULK_OUT_BATCH |
           IPOD_HOST_CAP_BULK_IN_BATCH | IPOD_HOST_CAP_BATCH_64K;
    if (srv->xfer) {
        caps |= IPOD_HOST_CAP_OWNER_REGISTERED;
    }
    memset(out, 0, sizeof(out));
    put_u32(out + 0, IPOD_HOST_PROTO_VERSION);
    put_u32(out + 4, caps);
    put_u64(out + 8, srv->identity);
    /* Live controller line state: read-only facts, not inferred ones. */
    out[16] = r->vbus ? 1 : 0;
    out[17] = r->reset_line ? 1 : 0;
    out[18] = (r->gusbcfg & (1u << 29)) ? 1 : 0; /* host mode */
    out[19] = (r->gahbcfg & (1u << 5)) ? 1 : 0;  /* DMA enable */
    /* Controller identity the machine instantiated (the USBOTG window base). */
    put_u64(out + 24, (uint64_t)USBOTG_MEM_BASE);
    put_u32(out + 32, (uint32_t)ipod_classic_usb_setup_epoch(srv->controller));
    put_u32(out + 36, (uint32_t)ipod_classic_usb_in_arm_epoch(srv->controller));
    put_u32(out + 40, (uint32_t)ipod_classic_usb_in_staged_len(srv->controller));
    put_u32(out + 44, 0); /* reserved, always zero */
    return server_reply_ok(srv, IPOD_HOST_OP_NATIVE_INFO, out, sizeof(out));
}

/*
 * Read back the 8 SETUP bytes the firmware's own receiver wrote, from the
 * address the firmware itself programmed into DOEPDMA0.
 *
 * The window is not a constant: it is whatever the guest chose. It is accepted
 * only if it is 4-byte aligned, inside a real RAM window of this machine, and
 * fully readable for 8 bytes. Anything else is an explicit "unsupported" --
 * there is no fallback address and no synthetic substitute.
 */
static int server_op_read_native_setup(IPodHostServer *srv, const uint8_t *req, uint32_t req_len)
{
    uint8_t out[4 + IPOD_HOST_RAM_SETUP_LEN];
    uint8_t bytes[IPOD_HOST_RAM_SETUP_LEN];
    uint32_t addr;
    uint32_t end;

    if (req_len != 0) {
        return server_reply_refused(srv, IPOD_HOST_OP_READ_NATIVE_SETUP,
                                    IPOD_HOST_REASON_MALFORMED);
    }
    if (srv->mode != IPOD_HOST_MODE_NATIVE) {
        srv->stats.refusals++;
        return server_reply_refused(srv, IPOD_HOST_OP_READ_NATIVE_SETUP,
                                    IPOD_HOST_REASON_WRONG_MODE);
    }
    if (!srv->session_open) {
        return server_reply_refused(srv, IPOD_HOST_OP_READ_NATIVE_SETUP,
                                    IPOD_HOST_REASON_NO_SESSION);
    }
    if (!srv->controller) {
        return server_reply_refused(srv, IPOD_HOST_OP_READ_NATIVE_SETUP, IPOD_HOST_REASON_BACKEND);
    }

    /*
     * The firmware-selected SETUP DMA target. If the guest has not armed EP0
     * OUT with a DMA address, there is nothing to read and saying so is the
     * only honest answer.
     */
    addr = srv->controller->regs.out_dma[0];
    if (!addr || (addr & 3)) {
        srv->stats.native_setup_absent++;
        return server_reply_refused(srv, IPOD_HOST_OP_READ_NATIVE_SETUP,
                                    IPOD_HOST_REASON_NOT_ARMED);
    }
    end = addr + (uint32_t)IPOD_HOST_RAM_SETUP_LEN;
    if (end < addr) { /* 32-bit wrap */
        srv->stats.native_setup_absent++;
        return server_reply_refused(srv, IPOD_HOST_OP_READ_NATIVE_SETUP, IPOD_HOST_REASON_RANGE);
    }
    if (!((addr >= SDRAM_MEM_BASE && end <= SDRAM_MEM_BASE + SDRAM_MEM_SIZE) ||
          (addr >= SDRAM_UNCACHED_MEM_BASE && end <= SDRAM_UNCACHED_MEM_BASE + SDRAM_MEM_SIZE) ||
          (addr >= IRAM0_MEM_BASE && end <= IRAM0_MEM_BASE + 0x20000u) ||
          (addr >= IRAM1_MEM_BASE && end <= IRAM1_MEM_BASE + 0x20000u))) {
        /*
         * The guest programmed a DMA target outside every RAM window this
         * machine maps. Refuse rather than read a device or an unmapped hole.
         */
        srv->stats.native_setup_absent++;
        return server_reply_refused(srv, IPOD_HOST_OP_READ_NATIVE_SETUP, IPOD_HOST_REASON_RANGE);
    }
    if (address_space_read(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED, bytes,
                           IPOD_HOST_RAM_SETUP_LEN) != MEMTX_OK) {
        srv->stats.native_setup_absent++;
        return server_reply_negative(srv, IPOD_HOST_OP_READ_NATIVE_SETUP, -1,
                                     IPOD_HOST_REASON_BACKEND);
    }

    srv->stats.native_setup_reads++;
    memset(out, 0, sizeof(out));
    put_u32(out + 0, IPOD_HOST_RAM_SETUP_LEN);
    memcpy(out + 4, bytes, IPOD_HOST_RAM_SETUP_LEN);
    return server_reply_ok(srv, IPOD_HOST_OP_READ_NATIVE_SETUP, out, sizeof(out));
}

/* Read-only EP0 arm snapshot: what the firmware has programmed, verbatim. */
static int server_op_query_ep0(IPodHostServer *srv, const uint8_t *req, uint32_t req_len)
{
    uint8_t out[64];
    const IPodUSBRegisters *r;

    if (req_len != 0) {
        return server_reply_refused(srv, IPOD_HOST_OP_QUERY_EP0, IPOD_HOST_REASON_MALFORMED);
    }
    if (srv->mode != IPOD_HOST_MODE_NATIVE) {
        srv->stats.refusals++;
        return server_reply_refused(srv, IPOD_HOST_OP_QUERY_EP0, IPOD_HOST_REASON_WRONG_MODE);
    }
    if (!srv->controller) {
        return server_reply_refused(srv, IPOD_HOST_OP_QUERY_EP0, IPOD_HOST_REASON_BACKEND);
    }
    r = &srv->controller->regs;
    memset(out, 0, sizeof(out));
    put_u32(out + 0, r->out_ctl[0]);
    put_u32(out + 4, r->out_tsiz[0]);
    put_u32(out + 8, r->out_dma[0]);
    put_u32(out + 12, r->in_ctl[0]);
    put_u32(out + 16, r->in_tsiz[0]);
    put_u32(out + 20, r->in_dma[0]);
    put_u32(out + 24, r->out_int[0]);
    put_u32(out + 28, r->in_int[0]);
    put_u32(out + 32, r->gahbcfg);
    put_u32(out + 36, r->dcfg);
    out[40] = r->vbus ? 1 : 0;
    out[41] = r->reset_line ? 1 : 0;
    out[42] = r->in_nak_requested ? 1 : 0;
    out[43] = r->out_nak_requested ? 1 : 0;
    put_u64(out + 48, ipod_classic_usb_setup_epoch(srv->controller));
    put_u64(out + 56, ipod_classic_usb_in_arm_epoch(srv->controller));
    srv->stats.ep0_queries++;
    return server_reply_ok(srv, IPOD_HOST_OP_QUERY_EP0, out, sizeof(out));
}

static int server_op_stats(IPodHostServer *srv, const uint8_t *req, uint32_t req_len)
{
    uint8_t out[8 * 16];
    ipod_host_xfer_stats_t xs;
    uint32_t off = 0;

    if (req_len != 0) {
        return server_reply_refused(srv, IPOD_HOST_OP_STATS, IPOD_HOST_REASON_MALFORMED);
    }
    memset(&xs, 0, sizeof(xs));
    ipod_host_xfer_get_stats(srv->xfer, &xs);
    memset(out, 0, sizeof(out));
    put_u64(out + off, xs.submits);
    off += 8;
    put_u64(out + off, xs.stage_in_submits);
    off += 8;
    put_u64(out + off, xs.notifications);
    off += 8;
    put_u64(out + off, xs.terminals);
    off += 8;
    put_u64(out + off, xs.cancels);
    off += 8;
    put_u64(out + off, xs.naks);
    off += 8;
    put_u64(out + off, xs.observations);
    off += 8;
    put_u64(out + off, xs.observation_refusals);
    off += 8;
    put_u64(out + off, xs.rejects);
    off += 8;
    put_u64(out + off, xs.bind_closes);
    off += 8;
    put_u64(out + off, xs.fences);
    off += 8;
    put_u64(out + off, xs.packets_freed);
    off += 8;
    put_u64(out + off, xs.post_fence_notifications);
    off += 8;
    put_u64(out + off, xs.control_closes);
    off += 8;
    put_u64(out + off, xs.destroy_refused_no_fence);
    off += 8;
    put_u64(out + off, xs.unregister_rc);
    off += 8;
    return server_reply_ok(srv, IPOD_HOST_OP_STATS, out, off);
}

/*
 * Server-level statistics, separate from the owner's own counters above. A
 * client needs both to tell "the transport saw nothing" from "the owner had
 * nothing": the second one is the honest no-observation answer.
 */
static int server_op_transport_stats(IPodHostServer *srv, const uint8_t *req, uint32_t req_len)
{
    uint8_t out[8 * 12];
    uint32_t off = 0;

    if (req_len != 0) {
        return server_reply_refused(srv, IPOD_HOST_OP_TRANSPORT_STATS, IPOD_HOST_REASON_MALFORMED);
    }
    memset(out, 0, sizeof(out));
    put_u64(out + off, srv->stats.client_connections);
    off += 8;
    put_u64(out + off, srv->stats.frames_in);
    off += 8;
    put_u64(out + off, srv->stats.frames_out);
    off += 8;
    put_u64(out + off, srv->stats.protocol_errors);
    off += 8;
    put_u64(out + off, srv->stats.synthetic_refusals);
    off += 8;
    put_u64(out + off, srv->stats.native_setup_reads);
    off += 8;
    put_u64(out + off, srv->stats.native_setup_absent);
    off += 8;
    put_u64(out + off, srv->stats.ep0_queries);
    off += 8;
    put_u64(out + off, srv->stats.mmio_writes);
    off += 8;
    put_u64(out + off, (uint64_t)srv->mode);
    off += 8;
    put_u64(out + off, srv->stats.native_watchdog_fired ? 1 : 0);
    off += 8;
    put_u64(out + off, srv->stats.lifecycle_closed ? 1 : 0);
    off += 8;
    return server_reply_ok(srv, IPOD_HOST_OP_TRANSPORT_STATS, out, off);
}
