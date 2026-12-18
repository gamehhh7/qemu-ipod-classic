/* PL080 transfer path. Shared with the checked address-space test. */
static void pl080_update(PL080State *s)
{
    bool tclevel = (s->tc_int & s->tc_mask);
    bool errlevel = (s->err_int & s->err_mask);

    qemu_set_irq(s->interr, errlevel);
    qemu_set_irq(s->inttc, tclevel);
    qemu_set_irq(s->irq, errlevel || tclevel);
}

/*
 * Load a channel's working registers from the linked-list descriptor at `lli`
 * (src @ +0, dest @ +4, next-link @ +8, control @ +12). This is exactly the
 * fetch the controller does at an LLI boundary; factored out so the terminal
 * relink path (pl080_write) and the mid-run boundary (pl080_run) stay identical.
 */
static void pl080_ch_load_lli(PL080State *s, pl080_channel *ch, uint32_t lli)
{
    ch->src = address_space_ldl_le(&s->downstream_as, lli, MEMTXATTRS_UNSPECIFIED, NULL);
    ch->dest = address_space_ldl_le(&s->downstream_as, lli + 4, MEMTXATTRS_UNSPECIFIED, NULL);
    ch->ctrl = address_space_ldl_le(&s->downstream_as, lli + 12, MEMTXATTRS_UNSPECIFIED, NULL);
    ch->lli = address_space_ldl_le(&s->downstream_as, lli + 8, MEMTXATTRS_UNSPECIFIED, NULL);
}

/* Candidate-only transport optimization. A synchronous paced I2S block is
 * already moved before returning to the guest. Cache its RAM source and exact
 * FIFO mapping for that one block, preserving each 16-bit device transaction,
 * channel cursor/count ordering, LLI completion and interrupt path. */
static volatile uint64_t c7_dma_cached_blocks, c7_dma_cached_bytes;
/* Optional bounded paired measurement, then permanently use the fast path.
 * Both paths execute the same real device transactions. No wall/guest clock,
 * FIFO data, interrupts, or sample rate is adjusted by this comparison. */
static uint64_t c7_dma_compare_seen;
/* State belongs to precisely one paced call, including every element
 * on the baseline path. Non-paced runs and nested requests cannot change it. */
typedef struct C7DmaTrial {
    unsigned path;
    uint64_t bytes;
} C7DmaTrial;
extern volatile uint64_t c7_sm1_frames; /* Observer only, never drives guest state. */
static unsigned pl080_cached_i2s_transfer(PL080State *s, pl080_channel *ch, unsigned count,
                                          unsigned flow, unsigned swidth, unsigned dwidth,
                                          C7DmaTrial *trial)
{
    static int enabled = -1;
    static bool compare;
    MemoryRegionCache source = {0}, sink = {0};
    unsigned copied = 0;
    uint64_t bytes = (uint64_t)count * 2;

    if (enabled < 0) {
        const char *e = getenv("CLASSIC7_DMA_CACHE");
        enabled = !e || strcmp(e, "0") != 0;
        e = getenv("CLASSIC7_DMA_COMPARE");
        compare = e && strcmp(e, "1") == 0;
    }
    if (!enabled || flow != 1 || swidth != 2 || dwidth != 2 || count < 2 ||
        (ch->ctrl & (PL080_CCTRL_SI | PL080_CCTRL_DI)) != PL080_CCTRL_SI ||
        ((ch->src | ch->dest) & 1) || bytes > UINT32_MAX - (uint64_t)ch->src ||
        !(s->paced_lines & (1u << ((ch->conf >> 6) & 31)))) {
        return 0;
    }
    if (trial && (trial->path == 1 || trial->path == 3)) {
        return 0;
    }
    RCU_READ_LOCK_GUARD();
    int64_t srclen = address_space_cache_init(&source, &s->downstream_as, ch->src, bytes, false);
    int64_t dstlen = address_space_cache_init(&sink, &s->downstream_as, ch->dest, 2, true);
    /* No IOMMU, MMIO source, RAM destination, partial mapping, or other device
     * is accelerated. Those all retain the exact original element loop. */
    if (!source.ptr || srclen < (int64_t)bytes || sink.ptr || dstlen < 2 || sink.xlat != 0x10 ||
        strcmp(memory_region_name(sink.mrs.mr), "s5l8702.i2s") != 0) {
        if (trial) {
            trial->path = 3; /* mapping fallback, exclude entire request */
        }
        goto out;
    }
    if (trial && compare && c7_sm1_frames >= 100 && !trial->path && c7_dma_compare_seen < 1024) {
        trial->path = (c7_dma_compare_seen & 1) ? 2 : 1;
        if (trial->path == 1) {
            goto out;
        }
    }
    for (unsigned i = 0; i < count; i++) {
        uint16_t value = address_space_lduw_le_cached(&source, i * 2, MEMTXATTRS_UNSPECIFIED, NULL);
        ch->src += 2;
        address_space_stw_le_cached(&sink, 0, value, MEMTXATTRS_UNSPECIFIED, NULL);
        ch->ctrl = (ch->ctrl & 0xfffff000) | (count - i - 1);
    }
    copied = count;
    c7_dma_cached_blocks++;
    c7_dma_cached_bytes += bytes;
out:
    address_space_cache_destroy(&sink);
    address_space_cache_destroy(&source);
    return copied;
}

static void pl080_run_trial(PL080State *s, C7DmaTrial *trial)
{
    int c;
    int flow;
    pl080_channel *ch;
    int swidth;
    int dwidth;
    int xsize;
    int n;
    int src_id;
    int dest_id;
    int size;
    uint8_t buff[4];
    uint32_t req;

    s->tc_mask = 0;
    for (c = 0; c < s->nchannels; c++) {
        if (s->chan[c].conf & PL080_CCONF_ITC) {
            s->tc_mask |= 1 << c;
        }
        if (s->chan[c].conf & PL080_CCONF_IE) {
            s->err_mask |= 1 << c;
        }
    }

    if ((s->conf & PL080_CONF_E) == 0) {
        return;
    }

    /* If we are already in the middle of a DMA operation then indicate that
       there may be new DMA requests and return immediately.  */
    if (s->running) {
        s->running++;
        return;
    }
    s->running = 1;
    while (s->running) {
        for (c = 0; c < s->nchannels; c++) {
            ch = &s->chan[c];
        again:
            /* Test if thiws channel has any pending DMA requests.  */
            if ((ch->conf & (PL080_CCONF_H | PL080_CCONF_E)) != PL080_CCONF_E) {
                continue;
            }
            /*
             * Resume a completed-pending paced channel that the guest has since
             * relinked: it wrote the next task's descriptor pointer to the LINK
             * register while we were holding the enable bit high (see the
             * terminal handling below). Load that descriptor now -- this is the
             * point at which real hardware consumes the LINK register -- and drop
             * the pending flag so the channel runs the new task normally.
             */
            if ((s->paced_pending & (1u << c)) && ch->lli != 0) {
                pl080_ch_load_lli(s, ch, ch->lli);
                s->paced_pending &= ~(1u << c);
            }
            flow = (ch->conf >> 11) & 7;
            if (flow >= 4) {
                hw_error("pl080_run: Peripheral flow control not implemented\n");
            }
            src_id = (ch->conf >> 1) & 0x1f;
            dest_id = (ch->conf >> 6) & 0x1f;
            size = ch->ctrl & 0xfff;
            req = s->req_single | s->req_burst;
            switch (flow) {
            case 0:
                break;
            case 1:
                /*
                 * mem -> peripheral, DMAC is the flow controller. The stock
                 * model transferred unconditionally (the request check was
                 * commented out), which drains the whole buffer at once. We now
                 * honour the request, but ONLY for lines a peripheral has marked
                 * paced -- every other line keeps the old full-speed behaviour,
                 * so this cannot change any DMA that worked before. See
                 * paced_lines in the header.
                 */
                if ((s->paced_lines & (1u << dest_id)) && (req & (1u << dest_id)) == 0) {
                    size = 0;
                }
                break;
            case 2:
                if ((s->paced_lines & (1u << src_id)) && (req & (1u << src_id)) == 0) {
                    size = 0;
                }
                break;
            case 3:
                if ((req & (1u << src_id)) == 0 || (req & (1u << dest_id)) == 0) {
                    size = 0;
                }
                break;
            }
            if (!size) {
                continue;
            }

            /* Transfer one element.  */
            /* ??? Should transfer multiple elements for a burst request.  */
            /* ??? Unclear what the proper behavior is when source and
               destination widths are different.  */
            swidth = 1 << ((ch->ctrl >> 18) & 7);
            dwidth = 1 << ((ch->ctrl >> 21) & 7);
            unsigned cached = pl080_cached_i2s_transfer(s, ch, size, flow, swidth, dwidth, trial);
            if (trial && (trial->path == 1 || trial->path == 2) && flow == 1 && swidth == 2 &&
                dwidth == 2 && (s->paced_lines & (1u << dest_id))) {
                trial->bytes += cached ? cached * 2u : 2u;
            }
            if (cached) {
                size -= cached;
            } else {
                for (n = 0; n < dwidth; n += swidth) {
                    address_space_read(&s->downstream_as, ch->src, MEMTXATTRS_UNSPECIFIED, buff + n,
                                       swidth);
                    if (ch->ctrl & PL080_CCTRL_SI) {
                        ch->src += swidth;
                    }
                }
                xsize = (dwidth < swidth) ? swidth : dwidth;
                /* ??? This may pad the value incorrectly for dwidth < 32.  */
                for (n = 0; n < xsize; n += dwidth) {
                    address_space_write(&s->downstream_as, ch->dest + n, MEMTXATTRS_UNSPECIFIED,
                                        buff + n, dwidth);
                    if (ch->ctrl & PL080_CCTRL_DI) {
                        ch->dest += swidth;
                    }
                }

                // printf("Transfer size: %d, destination: 0x%08x\n", size, ch->dest);
                size--;
            }
            ch->ctrl = (ch->ctrl & 0xfffff000) | size;
            if (size == 0) {
                /* Transfer complete.  */
                if (ch->lli) {
                    pl080_ch_load_lli(s, ch, ch->lli);
                } else if (s->paced_lines & ((1u << dest_id) | (1u << src_id))) {
                    /*
                     * Terminal LLI (no link) on a PACED channel. Do NOT clear
                     * the enable bit here. Rockbox's audio driver keeps a single
                     * continuous DMA alive by extending the LLI chain from its
                     * terminal-count IRQ handler (dmac_ch_queue_2d, QUEUE_LINK):
                     * when it sees DMACCxLINK==0 it writes the next task's link
                     * and then re-reads DMACCxCONFIG, and it panics
                     * "DMA ch%d: link error" if the enable bit is already clear.
                     * Our paced drain runs from a host QEMUTimer that the guest's
                     * IRQ masking cannot hold off, so auto-disabling the channel
                     * the instant the terminal element drains races that check
                     * and makes playback panic under some timings (graphical
                     * window, loaded host). Instead we keep the channel enabled
                     * and idle (completed-pending); it resumes when the guest
                     * writes a new LINK (pl080_write case 2) and is disabled only
                     * when the guest explicitly aborts (writes CONFIG.E=0). This
                     * removes the race for ANY relative timing: a late relink now
                     * costs at most a brief underrun, never a panic. Non-paced
                     * channels (all retailOS/5G DMA, and everything when AUDIOPACE
                     * is off) keep the exact stock auto-disable below.
                     */
                    s->paced_pending |= (1u << c);
                    if (pl080_trace_on()) {
                        static unsigned terminal_reports;
                        if (terminal_reports++ < 128) {
                            fprintf(stderr,
                                    "DMALIFE terminal ch=%d conf=%08x "
                                    "ctrl=%08x lli=%08x pending=%08x "
                                    "vns=%" PRId64 " pc=%08x\n",
                                    c, ch->conf, ch->ctrl, ch->lli, s->paced_pending,
                                    qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), pl080_trace_pc());
                        }
                    }
                } else {
                    ch->conf &= ~PL080_CCONF_E;
                }
                if (ch->ctrl & PL080_CCTRL_I) {
                    // printf("Setting interrupt status of channel %d\n", c);
                    s->tc_int |= 1 << c;
                    if (pl080_trace_on()) {
                        s->tc_count[c]++;
                        if (s->tc_count[c] <= 3 || s->tc_count[c] % 500 == 0) {
                            fprintf(stderr,
                                    "DMATRACE %s ch%d TC #%u srcid=%d dstid=%d "
                                    "srcend=0x%08x dst=0x%08x lli=0x%08x "
                                    "conf=%08x pending=%08x vns=%" PRId64 " pc=%08x\n",
                                    pl080_trace_tag(s), c, s->tc_count[c], src_id, dest_id, ch->src,
                                    ch->dest, ch->lli, ch->conf, s->paced_pending,
                                    qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), pl080_trace_pc());
                        }
                    }
                    /*
                     * A paced peripheral gets exactly one chunk per request
                     * pulse: consume the request so the next iteration stalls
                     * until the peripheral asks again. Only touches paced lines.
                     */
                    if (s->paced_lines & (1u << dest_id)) {
                        s->req_burst &= ~(1u << dest_id);
                        s->req_single &= ~(1u << dest_id);
                    }
                    if (s->paced_lines & (1u << src_id)) {
                        s->req_burst &= ~(1u << src_id);
                        s->req_single &= ~(1u << src_id);
                    }
                }
            }
            goto again;
        }
        if (--s->running) {
            s->running = 1;
        }
    }
    pl080_update(s);
}

static void pl080_run(PL080State *s)
{
    pl080_run_trial(s, NULL);
}

void pl080_set_paced_line(PL080State *s, int line, bool on)
{
    if (on) {
        s->paced_lines |= (1u << line);
    } else {
        s->paced_lines &= ~(1u << line);
    }
}

static volatile uint64_t c7_dma_request_ns, c7_dma_request_calls;
static volatile uint64_t c7_dma_compare_ns[2], c7_dma_compare_bytes[2], c7_dma_compare_calls[2];
void pl080_pace_request(PL080State *s, int line)
{
    /*
     * Assert a burst request and let the controller run. pl080_run transfers
     * until the next terminal-count on this line, then the consume logic above
     * clears the bit and the channel stalls until the next call.
     */
    int64_t work_start = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    C7DmaTrial trial = {0};
    s->req_burst |= (1u << line);
    pl080_run_trial(s, &trial);
    int64_t work_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - work_start;
    c7_dma_request_ns += work_ns;
    if (trial.path == 1 || trial.path == 2) {
        unsigned i = trial.path - 1;
        c7_dma_compare_ns[i] += work_ns;
        c7_dma_compare_bytes[i] += trial.bytes;
        c7_dma_compare_calls[i]++;
        if (++c7_dma_compare_seen == 1024) {
            fprintf(stderr,
                    "C7DMA baseline_calls=%" PRIu64 " fast_calls=%" PRIu64
                    " baseline_bytes=%" PRIu64 " fast_bytes=%" PRIu64 " baseline_ns=%" PRIu64
                    " fast_ns=%" PRIu64 "\n",
                    c7_dma_compare_calls[0], c7_dma_compare_calls[1], c7_dma_compare_bytes[0],
                    c7_dma_compare_bytes[1], c7_dma_compare_ns[0], c7_dma_compare_ns[1]);
        }
    }
    c7_dma_request_calls++;
    /*
     * One-shot request. pl080_run's consume logic clears the request bit at a
     * terminal-count, but if this pulse moved nothing -- the channel was not
     * enabled yet, or was stalled between tasks -- the bit would LINGER. A
     * lingering request then drains a whole task the instant the guest enables
     * the channel (measured: Rockbox's dmac_ch_run for the first audio task,
     * followed at once by a terminal-count that clears the channel E-bit, so
     * the guest's very next dmac_ch_queue_2d link check sees E=0 and panics
     * "DMA ch link error"). Dropping the pulse here keeps pacing honest: the
     * channel only advances on a live request, so it stays enabled between
     * ticks and the guest can extend the LLI chain in time. Paced lines only.
     */
    s->req_burst &= ~(1u << line);
    s->req_single &= ~(1u << line);
}
