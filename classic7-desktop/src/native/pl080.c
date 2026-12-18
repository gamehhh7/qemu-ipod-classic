/*
 * Arm PrimeCell PL080/PL081 DMA controller
 *
 * Copyright (c) 2006 CodeSourcery.
 * Written by Paul Brook
 *
 * This code is licensed under the GPL.
 */

#include "qemu/osdep.h"
#include "hw/sysbus.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/dma/pl080.h"
#include "hw/hw.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "qapi/error.h"
#include "hw/core/cpu.h"
#include "qemu/timer.h"

#include "c7_dma_regs.h"

static const VMStateDescription vmstate_pl080_channel = {
    .name = "pl080_channel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (VMStateField[]) {
        VMSTATE_UINT32(src, pl080_channel),
        VMSTATE_UINT32(dest, pl080_channel),
        VMSTATE_UINT32(lli, pl080_channel),
        VMSTATE_UINT32(ctrl, pl080_channel),
        VMSTATE_UINT32(conf, pl080_channel),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_pl080 = {
    .name = "pl080",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (VMStateField[]) {
        VMSTATE_UINT8(tc_int, PL080State),
        VMSTATE_UINT8(tc_mask, PL080State),
        VMSTATE_UINT8(err_int, PL080State),
        VMSTATE_UINT8(err_mask, PL080State),
        VMSTATE_UINT32(conf, PL080State),
        VMSTATE_UINT32(sync, PL080State),
        VMSTATE_UINT32(req_single, PL080State),
        VMSTATE_UINT32(req_burst, PL080State),
        VMSTATE_UINT8(tc_int, PL080State),
        VMSTATE_UINT8(tc_int, PL080State),
        VMSTATE_UINT8(tc_int, PL080State),
        VMSTATE_STRUCT_ARRAY(chan, PL080State, PL080_MAX_CHANNELS,
                             1, vmstate_pl080_channel, pl080_channel),
        VMSTATE_INT32(running, PL080State),
        VMSTATE_END_OF_LIST()
    }
};

static const unsigned char pl080_id[] =
{ 0x80, 0x10, 0x04, 0x0a, 0x0d, 0xf0, 0x05, 0xb1 };

static const unsigned char pl081_id[] =
{ 0x81, 0x10, 0x04, 0x0a, 0x0d, 0xf0, 0x05, 0xb1 };

/*
 * DMATRACE=1: report what the guest programs into each DMA channel, and how
 * many terminal-count interrupts each channel raises.
 *
 * This exists to settle one question for the iPod classic 6G audio work. The
 * DMA interrupt handler was measured running 7 185 times, which was taken as
 * evidence that the DMA was healthy -- but a global handler count does not say
 * WHICH channel those interrupts came from. If they are all display or ATA
 * traffic and nothing ever points a channel at the I2S TX FIFO (request line
 * 0xA), then the audio DMA never runs at all and the conclusion was wrong.
 * Observational only, and silent unless the variable is set.
 */
static int dmatrace = -1;

static uint32_t pl080_trace_pc(void)
{
    CPUState *cs = current_cpu;
    return cs ? (uint32_t)CPU_GET_CLASS(cs)->get_pc(cs) : 0;
}


static bool pl080_trace_on(void)
{
    if (dmatrace < 0) {
        const char *e = getenv("DMATRACE");
        dmatrace = (e && *e && *e != '0') ? 1 : 0;
    }
    return dmatrace == 1;
}

/*
 * Both DMACs share this model, so the trace has to say which one it is. The
 * machine creates DMAC0 before DMAC1, so labelling by first-seen instance is
 * enough here and costs no plumbing through the device tree.
 */
static const void *pl080_trace_first;

static const char *pl080_trace_tag(PL080State *s)
{
    if (!pl080_trace_first) {
        pl080_trace_first = s;
    }
    return (pl080_trace_first == s) ? "dmac0" : "dmac1";
}

#include "c7_dma_transfer.inc"

static uint64_t pl080_read_inner(void *opaque, hwaddr offset,
                           unsigned size)
{
    PL080State *s = (PL080State *)opaque;
    uint32_t i;
    uint32_t mask;

    if (offset >= 0xfe0 && offset < 0x1000) {
        if (s->nchannels == 8) {
            return pl080_id[(offset - 0xfe0) >> 2];
        } else {
            return pl081_id[(offset - 0xfe0) >> 2];
        }
    }
    if (offset >= 0x100 && offset < 0x200) {
        i = (offset & 0xe0) >> 5;
        if (i >= s->nchannels)
            goto bad_offset;
        switch ((offset >> 2) & 7) {
        case 0: /* SrcAddr */
            return s->chan[i].src;
        case 1: /* DestAddr */
            return s->chan[i].dest;
        case 2: /* LLI */
            return s->chan[i].lli;
        case 3: /* Control */
            return s->chan[i].ctrl;
        case 4: /* Configuration */
            return s->chan[i].conf;
        default:
            goto bad_offset;
        }
    }
    switch (offset >> 2) {
    case 0: /* IntStatus */
        return (s->tc_int & s->tc_mask) | (s->err_int & s->err_mask);
    case 1: /* IntTCStatus */
        return (s->tc_int & s->tc_mask);
    case 3: /* IntErrorStatus */
        return (s->err_int & s->err_mask);
    case 5: /* RawIntTCStatus */
        return s->tc_int;
    case 6: /* RawIntErrorStatus */
        return s->err_int;
    case 7: /* EnbldChns */
        mask = 0;
        for (i = 0; i < s->nchannels; i++) {
            if (s->chan[i].conf & PL080_CCONF_E)
                mask |= 1 << i;
        }
        return mask;
    case 8: /* SoftBReq */
    case 9: /* SoftSReq */
    case 10: /* SoftLBReq */
    case 11: /* SoftLSReq */
        /* ??? Implement these. */
        return 0;
    case 12: /* Configuration */
        return s->conf;
    case 13: /* Sync */
        return s->sync;
    default:
    bad_offset:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "pl080_read: Bad offset %x\n", (int)offset);
        return 0;
    }
}

/*
 * Trace wrapper. The channel-register cases above return directly, so the tally
 * cannot live inside them without restructuring the switch. This asks the one
 * question that matters for the audio work: which DMAC register does the
 * firmware POLL to decide how much room the output has, and what value does the
 * model hand back? The codec is being called with a sample count of zero, and
 * that count is derived from the guest's own book-keeping of DMA progress.
 */
static uint64_t pl080_read(void *opaque, hwaddr offset, unsigned size)
{
    uint64_t val = pl080_read_inner(opaque, offset, size);

    if (pl080_trace_on() && offset < 0x200) {
        static uint64_t n[128];
        unsigned slot = (unsigned)(offset >> 2) & 127;
        uint64_t c = ++n[slot];

        if ((c & (c - 1)) == 0 || c % 100000 == 0) {
            fprintf(stderr, "DMATRACE %s RD +0x%03" HWADDR_PRIx
                    " -> 0x%08x  n=%llu vns=%" PRId64 " pc=%08x\n",
                    pl080_trace_tag((PL080State *)opaque),
                    offset, (uint32_t)val, (unsigned long long)c,
                    qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), pl080_trace_pc());
        }
    }
    return val;
}

static void pl080_write(void *opaque, hwaddr offset,
                        uint64_t value, unsigned size)
{
    PL080State *s = (PL080State *)opaque;
    int i;

    //fprintf(stderr, "%s: writing 0x%08x to 0x%08x\n", __func__, value, offset);

    if (offset >= 0x100 && offset < 0x200) {
        i = (offset & 0xe0) >> 5;
        if (i >= s->nchannels)
            goto bad_offset;
        switch ((offset >> 2) & 7) {
        case 0: /* SrcAddr */
            //printf("%s: setting source address of channel %d to 0x%08x\n", __func__, i, value);
            s->chan[i].src = value;
            break;
        case 1: /* DestAddr */
            //printf("%s: setting destination address of channel %d to 0x%08x\n", __func__, i, value);
            s->chan[i].dest = value;
            break;
        case 2: /* LLI */
            s->chan[i].lli = value;
            /*
             * If this channel is a completed-pending paced channel (see the
             * terminal handling in pl080_run), the guest is extending the chain:
             * we only RECORD the new link here. The channel is reloaded from it
             * in pl080_run on the next drain, mirroring the hardware, which
             * consumes the LINK register only when it reaches the end of the
             * terminal LLI. Reloading synchronously here would change what the
             * guest's own read-back of DMACCxLINK returns a few instructions
             * later and corrupt its book-keeping. Because the enable bit was
             * never dropped, the guest's follow-up CONFIG.E read passes instead
             * of panicking "DMA ch link error".
             */
            break;
        case 3: /* Control */
            //printf("%s: setting control of channel %d to 0x%08x (transfer size: %d)\n", __func__, i, value, value & 0xfff);
            s->chan[i].ctrl = value;
            /* A fresh descriptor with real work clears any completed-pending
               state (e.g. dmac_ch_run starting a new task). */
            if (value & 0xfff) {
                s->paced_pending &= ~(1u << i);
            }
            break;
        case 4: /* Configuration */
            //printf("%s: setting configuration of channel %d to 0x%08x\n", __func__, i, value);
            if (!(value & PL080_CCONF_E)) {
                /* Explicit disable/abort resolves the completed-pending state. */
                s->paced_pending &= ~(1u << i);
            }
            if (pl080_trace_on() &&
                ((s->chan[i].conf ^ value) & (PL080_CCONF_E | PL080_CCONF_H))) {
                fprintf(stderr, "DMALIFE config ch=%d old=%08x new=%08x "
                        "lli=%08x ctrl=%08x pending=%08x vns=%" PRId64
                        " pc=%08x\n", i, s->chan[i].conf, (uint32_t)value,
                        s->chan[i].lli, s->chan[i].ctrl, s->paced_pending,
                        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), pl080_trace_pc());
            }
            s->chan[i].conf = value;
            if (pl080_trace_on() && (value & PL080_CCONF_E)) {
                fprintf(stderr,
                        "DMATRACE %s ch%d ENABLE conf=0x%08x flow=%d "
                        "srcid=%d dstid=%d src=0x%08x dst=0x%08x lli=0x%08x "
                        "xsize=%u vns=%" PRId64 " pc=%08x\n",
                        pl080_trace_tag(s), i, (uint32_t)value,
                        (int)((value >> 11) & 7), (int)((value >> 1) & 0x1f),
                        (int)((value >> 6) & 0x1f), s->chan[i].src,
                        s->chan[i].dest, s->chan[i].lli,
                        (unsigned)(s->chan[i].ctrl & 0xfff),
                        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), pl080_trace_pc());
            }
            pl080_run(s);
            break;
        }
        return;
    }
    switch (offset >> 2) {
    case 2: /* IntTCClear */
        s->tc_int &= ~value;
        break;
    case 4: /* IntErrorClear */
        s->err_int &= ~value;
        break;
    case 8: /* SoftBReq */
    case 9: /* SoftSReq */
    case 10: /* SoftLBReq */
    case 11: /* SoftLSReq */
        /* ??? Implement these.  */
        qemu_log_mask(LOG_UNIMP, "pl080_write: Soft DMA not implemented\n");
        break;
    case 12: /* Configuration */
        s->conf = value;
        if (s->conf & (PL080_CONF_M1 | PL080_CONF_M2)) {
            qemu_log_mask(LOG_UNIMP,
                          "pl080_write: Big-endian DMA not implemented\n");
        }
        pl080_run(s);
        break;
    case 13: /* Sync */
        s->sync = value;
        break;
    default:
    bad_offset:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "pl080_write: Bad offset %x\n", (int)offset);
    }
    pl080_update(s);
}

static const MemoryRegionOps pl080_ops = {
    .read = pl080_read,
    .write = pl080_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
};

static void pl080_reset(DeviceState *dev)
{
    PL080State *s = PL080(dev);
    int i;

    s->tc_int = 0;
    s->tc_mask = 0;
    s->err_int = 0;
    s->err_mask = 0;
    s->conf = 0;
    s->sync = 0;
    s->req_single = 0;
    s->req_burst = 0;
    s->running = 0;
    s->paced_pending = 0;

    for (i = 0; i < s->nchannels; i++) {
        s->chan[i].src = 0;
        s->chan[i].dest = 0;
        s->chan[i].lli = 0;
        s->chan[i].ctrl = 0;
        s->chan[i].conf = 0;
    }
}

static void pl080_init(Object *obj)
{
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);
    PL080State *s = PL080(obj);

    memory_region_init_io(&s->iomem1, OBJECT(s), &pl080_ops, s, "pl080", 0x1000);
    sysbus_init_mmio(sbd, &s->iomem1);
    memory_region_init_io(&s->iomem2, OBJECT(s), &pl080_ops, s, "pl080", 0x1000);
    sysbus_init_mmio(sbd, &s->iomem2);
    sysbus_init_irq(sbd, &s->irq);
    sysbus_init_irq(sbd, &s->interr);
    sysbus_init_irq(sbd, &s->inttc);
    s->nchannels = 8;
}

static void pl080_realize(DeviceState *dev, Error **errp)
{
    PL080State *s = PL080(dev);

    if (!s->downstream) {
        error_setg(errp, "PL080 'downstream' link not set");
        return;
    }

    address_space_init(&s->downstream_as, s->downstream, "pl080-downstream");
}

static void pl081_init(Object *obj)
{
    PL080State *s = PL080(obj);

    s->nchannels = 2;
}

static Property pl080_properties[] = {
    DEFINE_PROP_LINK("downstream", PL080State, downstream,
                     TYPE_MEMORY_REGION, MemoryRegion *),
    DEFINE_PROP_END_OF_LIST(),
};

static void pl080_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->vmsd = &vmstate_pl080;
    dc->realize = pl080_realize;
    device_class_set_props(dc, pl080_properties);
    dc->reset = pl080_reset;
}

static const TypeInfo pl080_info = {
    .name          = TYPE_PL080,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(PL080State),
    .instance_init = pl080_init,
    .class_init    = pl080_class_init,
};

static const TypeInfo pl081_info = {
    .name          = TYPE_PL081,
    .parent        = TYPE_PL080,
    .instance_init = pl081_init,
};

/* The PL080 and PL081 are the same except for the number of channels
   they implement (8 and 2 respectively).  */
static void pl080_register_types(void)
{
    type_register_static(&pl080_info);
    type_register_static(&pl081_info);
}

type_init(pl080_register_types)
