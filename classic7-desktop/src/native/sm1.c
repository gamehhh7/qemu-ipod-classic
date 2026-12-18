/*
 * S5L8702 SM1 register interface, 0x38500000.
 *
 * revB 2.0.4 submits a linked list at +0x100 and consumes the ready bit
 * in the PCM slot array. IRQ 18 is level-triggered until the callback
 * writes +0xc48. The separate frame report survives the acknowledgement.
 * IPOD_PLAYTRACE and SM1FLOWTRACE enable the optional observers.
 */
#include "qemu/osdep.h"
#include "c7_dec.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "migration/vmstate.h"
#include "hw/core/cpu.h"
#include "exec/cpu-common.h"
#include "hw/irq.h"
#include "qemu/timer.h"
#include "hw/arm/ipod_classic/ipod_classic_sm1.h"
#include "hw/arm/ipod_classic/ipod_classic_i2s.h"

/* The decoder reports whether a complete Layer III frame retained its
 * reservoir but has no PCM yet. This host outcome state belongs to one kick;
 * minimp3's reservoir and decoded return value remain unchanged. */
static bool sm1_mp3_reservoir_deficit;
static bool sm1_mp3_reservoir_saved;
static int sm1_mp3_need, sm1_mp3_pre, sm1_mp3_post;
static void sm1_mp3_reason(const char *reason, int a, int b, int c)
{
    static int enabled = -1;
    static unsigned count;
    if (!strcmp(reason, "reservoir_deficit")) {
        sm1_mp3_reservoir_deficit = true;
        sm1_mp3_need = a;
        sm1_mp3_pre = b;
    } else if (!strcmp(reason, "reservoir_saved")) {
        sm1_mp3_reservoir_saved = true;
        sm1_mp3_post = c;
    }
    if (enabled < 0) {
        const char *e = getenv("MINIMP3_REASONTRACE");
        enabled = e && *e && *e != '0';
    }
    if (enabled && count++ < 128) {
        fprintf(stderr, "SM1MP3DIAG reason=%s a=%d b=%d c=%d vns=%" PRId64 "\n", reason, a, b, c,
                qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
}
#define MINIMP3_DIAG(reason, a, b, c) sm1_mp3_reason(reason, a, b, c)
#define MINIMP3_NO_SIMD
#define MINIMP3_ONLY_MP3
#define MINIMP3_IMPLEMENTATION
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#include "minimp3.h"
#pragma GCC diagnostic pop

void ipod_classic_sm1_set_i2s(IPodClassicSM1State *s, struct IPodClassicI2SState *i2s)
{
    s->i2s = i2s;
}

#define SM1_EXEC_KICK_OFF 0x100
static uint32_t sm1_exec_ld(uint64_t addr)
{
    uint32_t v = 0;
    cpu_physical_memory_read(addr, &v, 4);
    return v;
}

static uint32_t sm1_exec_fnv1a(uint64_t addr, size_t n)
{
    uint32_t h = 2166136261u;
    uint8_t buf[512];
    while (n) {
        size_t block = n < sizeof(buf) ? n : sizeof(buf);
        cpu_physical_memory_read(addr, buf, block);
        for (size_t i = 0; i < block; i++) {
            h = (h ^ buf[i]) * 16777619u;
        }
        addr += block;
        n -= block;
    }
    return h;
}

#include "c7_sm1_trace.inc"
#include "c7_sm1_frame.inc"

static bool sm1_engine_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("SM1ENGINE");
        on = (e && *e && *e != '0') ? 1 : 0;
        if (on) {
            fprintf(stderr, "SM1ENGINE: executor milestone-2 armed -- kick decodes "
                            "the input frame (MP3/AAC/ALAC) and delivers it through the "
                            "slot contract at 0x22038100 with VIC-18 completion\n");
        }
    }
    return on == 1;
}

static QEMUTimer *engine_tick_timer;

static void sm1_engine_tick(void *opaque)
{
    IPodClassicSM1State *s = opaque;

    sm1_engine_desc_update(s);
    sm1_engine_observe();
    timer_mod(engine_tick_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 5 * 1000000ll);
}

static void sm1_engine_done(void *opaque)
{
    IPodClassicSM1State *s = opaque;

    s->frame_pending = true;
    c7_sm1_completions++;
    if (s->irq_armed && !s->irq_pending) {
        s->irq_pending = true;
        s->irqs++;
        qemu_irq_raise(s->irq);
        if (sm1_engine_verbose_frame(s->irqs)) {
            fprintf(stderr, "SM1ENGINE frame done: VIC-18 raised #%" PRIu64 "\n", s->irqs);
        }
    }
}

/*
 * The eight sub-block "state" registers (sub+0x14). Their absolute offsets are
 * the sub-block bases {0,0x20,0x40,0x60,0x100,0x180,0x200,0x230} plus 0x14. Each
 * one's command register (sub+0x10) sits exactly 4 bytes below it. We enumerate
 * them rather than test "offset ends in 4" so we never mistake an unrelated
 * register (e.g. +0x404, whose 4-below neighbour is the +0x400 run register) for
 * a sub-block state.
 */
static const hwaddr sm1_sub_state_off[] = {
    0x0014, 0x0034, 0x0054, 0x0074, /* idx 0..3: base + idx*0x20 + 0x14 */
    0x0114, 0x0194, 0x0214, 0x0244, /* idx 4..7                          */
};

static bool sm1_is_sub_state(hwaddr offset)
{
    for (size_t i = 0; i < ARRAY_SIZE(sm1_sub_state_off); i++) {
        if (offset == sm1_sub_state_off[i]) {
            return true;
        }
    }
    return false;
}

static bool sm1_is_sub_cmd(hwaddr offset)
{
    /* A command register is the state register minus 4. */
    for (size_t i = 0; i < ARRAY_SIZE(sm1_sub_state_off); i++) {
        if (offset == sm1_sub_state_off[i] - 4) {
            return true;
        }
    }
    return false;
}

static uint64_t ipod_classic_sm1_read(void *opaque, hwaddr offset, unsigned size)
{
    IPodClassicSM1State *s = opaque;
    uint32_t val;
    bool was_pending = s->irq_pending;

    /* Status is observational. A read does not acknowledge VIC 18. */
    /* Above the modelled low page: a plain zero window, as before. */
    if (offset >= S5L8702_SM1_REG_BYTES) {
        sm1_count_hit(offset, false, 0);
        return 0;
    }

    switch (offset) {
    case S5L8702_SM1_ID:
        /* Block identity. A mismatch here is an eternal `b .`. */
        val = S5L8702_SM1_ID_MAGIC;
        break;

    case S5L8702_SM1_STAT:
        val = (s->powered || was_pending) ? S5L8702_SM1_STAT_READY : 0;
        /* The render pump tests bit 12 after the IRQ callback. */
        if (s->frame_pending) {
            val |= S5L8702_SM1_STAT_FRAME;
        }
        break;

    default:
        if (sm1_is_sub_state(offset)) {
            /* Power-up expects 7, but render builds its context only
             * after a stop command has returned the channel to idle. */
            uint32_t cmd = s->reg[(offset - 4) / 4];
            switch (cmd) {
            case S5L8702_SM1_SUB_CMD_UP:
            case S5L8702_SM1_SUB_CMD_RUN:
                val = S5L8702_SM1_SUB_STATE_READY;
                break;
            default: /* 0 = never commanded, 96 = stopped */
                val = 0;
                break;
            }
        } else {
            /* +0xa44/+0xa48 are latched window registers. Deriving them
             * from a playback cursor misdirects firmware program copies. */
            val = s->reg[offset / 4];
        }
        break;
    }

    sm1_count_hit(offset, false, val);

    if (sm1_trace_on()) {
        fprintf(stderr,
                "SM1TRACE rd +0x%03" HWADDR_PRIx " -> 0x%08x  "
                "pc~0x%08x%s\n",
                offset, val, sm1_trace_pc(),
                offset == S5L8702_SM1_STAT  ? "  [STAT bit2=ready]"
                : offset == S5L8702_SM1_ID  ? "  [ID]"
                : offset == S5L8702_SM1_RUN ? "  [RUN]"
                : sm1_is_sub_state(offset)  ? "  [SUBSTATE]"
                                            : "");
    }
    return val;
}

static void ipod_classic_sm1_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    IPodClassicSM1State *s = opaque;

    if (offset >= S5L8702_SM1_REG_BYTES) {
        if (sm1_hi_on()) {
            static uint64_t hi_writes;
            static hwaddr hi_lo = (hwaddr)-1, hi_hi;
            uint64_t n = ++hi_writes;

            if (offset < hi_lo) {
                hi_lo = offset;
            }
            if (offset > hi_hi) {
                hi_hi = offset;
            }
            if ((n & (n - 1)) == 0 || n % 100000 == 0) {
                fprintf(stderr,
                        "SM1TRACE HI-WRITE #%" PRIu64 " +0x%05" HWADDR_PRIx
                        " = 0x%08x  (rango visto +0x%05" HWADDR_PRIx "..+0x%05" HWADDR_PRIx
                        ")  pc~0x%08x\n",
                        n, offset, (uint32_t)value, hi_lo, hi_hi, sm1_trace_pc());
            }
        }
        sm1_count_hit(offset, true, (uint32_t)value);
        return;
    }

    switch (offset) {
    case S5L8702_SM1_COMMIT: /* +c48: current callback clears bit2 */
        s->powered = true;
        if (sm1_engine_on() && (value & S5L8702_SM1_STAT_READY) && s->irq_pending) {
            s->irq_pending = false;
            qemu_irq_lower(s->irq);
            /* The pump consumes the bit12 report AFTER this callback.
             * Clearing the IRQ must not discard that frame report. */
            if (sm1_engine_verbose_frame(s->irqs)) {
                fprintf(stderr,
                        "SM1ENGINE guest IRQ clear: +c48=0x%08x"
                        " vns=%" PRId64 " pc=0x%08x frame=%u\n",
                        (uint32_t)value, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), sm1_trace_pc(),
                        s->frame_pending);
            }
        }
        break;
    case 0xa90:
        /* Preserve the existing initialization behavior. Current payload
         * writes 0x07ffffff here before its first kick; the per-frame callback
         * instead ends with +c48=4. Further +a90 semantics remain open. */
        if (s->irq_pending) {
            s->irq_pending = false;
            qemu_irq_lower(s->irq);
        }
        break;
    case S5L8702_SM1_CODEC_EN: /* +0x824 codec enable   */
        s->powered = true;
        break;
    case S5L8702_SM1_RUN: /* +0x400 start (nonzero) */
        if (value & S5L8702_SM1_RUN_MASK) {
            s->powered = true;
        }
        break;
    case S5L8702_SM1_INTEN: /* +0xa8c interrupt enable */
        if (value & S5L8702_SM1_INTEN_FRAME) {
            /* This firmware arms the DSP after each program upload, even
             * when the codec family is unchanged (reopen or seek). */
            sm1_stream_reset();
            if (!s->irq_armed) {
                s->irq_armed = true;
                fprintf(stderr,
                        "SM1_IRQ: guest armed the engine interrupt "
                        "(+0xa8c = 0x%02x); VIC line 18 live\n",
                        (uint32_t)value);
            }
        } else {
            s->irq_armed = false;
        }
        break;
    default:
        if (sm1_is_sub_cmd(offset) && value != 0) {
            s->powered = true; /* a channel was commanded up */
        }
        break;
    }

    s->reg[offset / 4] = (uint32_t)value;

    if (offset == SM1_EXEC_KICK_OFF && sm1_exec_on()) {
        sm1_exec_kick(s, (uint32_t)value);
    }

    if (offset == SM1_EXEC_KICK_OFF && sm1_engine_on()) {
        sm1_engine_frame(s, (uint32_t)value);
    }

    sm1_count_hit(offset, true, (uint32_t)value);

    if (sm1_trace_on()) {
        fprintf(stderr,
                "SM1TRACE wr +0x%03" HWADDR_PRIx " = 0x%08x  "
                "pc~0x%08x%s%s\n",
                offset, (uint32_t)value, sm1_trace_pc(), sm1_is_sub_cmd(offset) ? "  [SUBCMD]" : "",
                s->powered ? "  powered" : "");
    }
}

static const MemoryRegionOps ipod_classic_sm1_ops = {
    .read = ipod_classic_sm1_read,
    .write = ipod_classic_sm1_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void ipod_classic_sm1_reset(DeviceState *dev)
{
    IPodClassicSM1State *s = IPOD_CLASSIC_SM1(dev);
    sm1_stream_reset();
    c7_sm1_clock = 0;

    memset(s->reg, 0, sizeof(s->reg));
    s->powered = false;
    s->frame_pending = false;
    if (sm1_engine_on()) {
        /* Do not deliver a completion scheduled before a device reset. */
        if (engine_done_timer) {
            timer_del(engine_done_timer);
        }
        s->irq_pending = false;
        s->irq_armed = false;
        qemu_irq_lower(s->irq);
    }
}

static void ipod_classic_sm1_init(Object *obj)
{
    IPodClassicSM1State *s = IPOD_CLASSIC_SM1(obj);

    memory_region_init_io(&s->iomem, obj, &ipod_classic_sm1_ops, s, TYPE_IPOD_CLASSIC_SM1,
                          S5L8702_SM1_MEM_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);

    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);

    /* The guest clears consumed slots in RAM, outside MMIO. Refresh its
     * descriptor every 5 virtual ms, and again at each completion. */
    if (sm1_engine_on() && !engine_tick_timer) {
        engine_tick_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sm1_engine_tick, s);
        timer_mod(engine_tick_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 5 * 1000000ll);
    }
    if (sm1_engine_on() && !engine_done_timer) {
        engine_done_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sm1_engine_done, s);
    }
}

static const VMStateDescription vmstate_ipod_classic_sm1 = {
    .name = TYPE_IPOD_CLASSIC_SM1,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields =
        (VMStateField[]){VMSTATE_UINT32_ARRAY(reg, IPodClassicSM1State, S5L8702_SM1_REG_WORDS),
                         VMSTATE_BOOL(powered, IPodClassicSM1State), VMSTATE_END_OF_LIST()},
};

static void ipod_classic_sm1_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "S5L8702 SM1 audio clock/stream engine";
    dc->reset = ipod_classic_sm1_reset;
    dc->vmsd = &vmstate_ipod_classic_sm1;
    dc->user_creatable = false;
}

static const TypeInfo ipod_classic_sm1_info = {
    .name = TYPE_IPOD_CLASSIC_SM1,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(IPodClassicSM1State),
    .instance_init = ipod_classic_sm1_init,
    .class_init = ipod_classic_sm1_class_init,
};

static void ipod_classic_sm1_register_types(void)
{
    type_register_static(&ipod_classic_sm1_info);
}

type_init(ipod_classic_sm1_register_types)
