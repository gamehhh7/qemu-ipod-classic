/*
 * Classic S5L8702 AVC block. The ARM driver supplies slice descriptors,
 * reference surfaces and planar destination addresses. No access to the
 * storage backend, player UI or firmware working structures is required.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "c7_dec.h"
void c7_clock_on_avc(void);
void c7_video_decoded(const uint32_t *planes, unsigned serial);

#define C7_AVC_BASE 0x39800000u
#define C7_AVC_EDGE 8u
#define C7_AVC_GO 0xe8
#define C7_AVC_STAT 0xf4
#define C7_AVC_ERR (1u << 18)

typedef struct C7Avc {
    MemoryRegion block, edge;
    qemu_irq irq;
    QEMUTimer *timer;
    uint32_t reg[0x1000 / 4], ic[EDGEIC_MEM_SIZE / 4], latched[0x130 / 4];
    C7AvcCore *core;
    uint8_t *memory;
    unsigned frames, errors;
    bool busy, trace;
} C7Avc;

static bool c7_avc_range(uint32_t addr, size_t len)
{
    addr &= 0x7fffffff;
    return addr >= SDRAM_MEM_BASE && addr < SDRAM_MEM_BASE + SDRAM_MEM_SIZE &&
           len <= SDRAM_MEM_BASE + SDRAM_MEM_SIZE - addr;
}

static bool c7_avc_surface(C7Avc *s, unsigned reg, uint8_t **plane, bool store)
{
    uint32_t *r = s->latched;
    unsigned cols = r[0xe0 / 4] & 255, rows = (r[0xe0 / 4] >> 8) & 255;
    for (unsigned c = 0; c < 3; c++) {
        uint32_t addr = r[reg + c] & 0x7fffffff;
        unsigned stride = (r[0xe4 / 4] >> (c ? 16 : 0)) & 0xffff;
        unsigned m = c ? 8 : 16;
        unsigned width = cols * m, height = rows * m;
        if (stride < width || !c7_avc_range(addr, (height - 1) * stride + width)) {
            return false;
        }
        if (!plane) {
            continue;
        }
        if (stride == width) {
            width *= height;
            height = 1;
        }
        for (unsigned y = 0; y < height; y++) {
            if (store) {
                cpu_physical_memory_write(addr + y * stride, plane[c] + y * width, width);
            } else {
                cpu_physical_memory_read(addr + y * stride, plane[c] + y * width, width);
            }
        }
    }
    return true;
}

static int c7_avc_submit(C7Avc *s)
{
    uint32_t *r = s->latched;
    uint32_t ctrl = r[C7_AVC_GO / 4];
    uint32_t desc = r[0xdc / 4] & 0x7fffffff;
    C7AvcRequest j = {0};
    unsigned mb, n = 0;
    int status;
    j.cols = r[0xe0 / 4] & 255;
    j.rows = (r[0xe0 / 4] >> 8) & 255;
    j.slices = (ctrl >> 16) & 0xff;
    mb = j.cols * j.rows;
    if (s->trace && (s->frames <= 8 || s->frames % 240 == 0)) {
        fprintf(stderr,
                "AVCREQ %u ctrl=%08x wh=%08x pitch=%08x "
                "out=%08x %08x %08x refs=%08x %08x %08x %08x %08x %08x\n",
                s->frames, ctrl, r[0xe0 / 4], r[0xe4 / 4], r[0xcc / 4], r[0xd0 / 4], r[0xd4 / 4],
                r[0], r[1], r[2], r[3], r[4], r[5]);
    }
    if (!mb || mb > C7_AVC_MAX_MB || j.cols > 64 || j.rows > 64 || !j.slices ||
        j.slices > C7_AVC_SLICES || ((ctrl >> 1) & 2047) != mb ||
        !c7_avc_range(desc, 32 * j.slices) || !c7_avc_surface(s, 0xcc / 4, NULL, false)) {
        return -10;
    }
    if (!s->memory) {
        s->memory = g_malloc(C7_AVC_MAX_AU + (C7_AVC_REFS + 1) * C7_AVC_MAX_MB * 384);
    }
    for (unsigned k = 0; k < j.slices; k++) {
        uint32_t x[8];
        C7AvcSlice *a = &j.slice[k];
        cpu_physical_memory_read(desc + 32 * k, x, 32);
        for (unsigned i = 0; i < 8; i++) {
            x[i] = le32_to_cpu(x[i]);
        }
        a->mb_count = (x[0] >> 10) & 2047;
        a->kind = (x[0] >> 6) & 15;
        a->qp = x[0] & 63;
        a->params = x[1];
        a->skip = x[4];
        a->size = x[6];
        if (s->trace && (s->frames <= 8 || s->frames % 240 == 0)) {
            fprintf(stderr, "AVCSLICE %u/%u %08x %08x %08x %08x %08x %08x %08x %08x\n", s->frames,
                    k, x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7]);
        }
        if (!a->size || a->size > C7_AVC_MAX_AU - n || a->skip > 7 ||
            !c7_avc_range(x[5], a->size) || (x[0] >> 21) != k) {
            return -11;
        }
        a->data = s->memory + n;
        n += a->size;
        cpu_physical_memory_read(x[5] & 0x7fffffff, a->data, a->size);
        /* List 0 can retain stale surface addresses after an IDR. The
         * descriptor carries num_ref_idx_l0_active_minus1 in 13:10.
         * Load only the references active in at least one P slice. */
        if (a->kind == 0) {
            unsigned used = 1 + ((a->params >> 10) & 15);
            if (used > j.refs) {
                j.refs = used;
            }
        }
    }
    for (unsigned k = 0; k <= j.refs; k++) {
        uint8_t **plane = k == j.refs ? j.out : j.ref[k];
        plane[0] = s->memory + C7_AVC_MAX_AU + k * mb * 384;
        plane[1] = plane[0] + mb * 256;
        plane[2] = plane[1] + mb * 64;
        if (k < j.refs && !c7_avc_surface(s, 3 * k, plane, false)) {
            return -12;
        }
    }
    status = c7_avc_run(&s->core, &j);
    if (status == 0 && !c7_avc_surface(s, 0xcc / 4, j.out, true)) {
        status = -13;
    }
    if (s->trace && (s->frames <= 12 || s->frames % 240 == 0 || (status && s->errors < 8))) {
        uint32_t hash = 2166136261u;
        if (status == 0) {
            for (unsigned i = 0; i < mb * 384; i++) {
                hash = (hash ^ j.out[0][i]) * 16777619;
            }
        }
        fprintf(stderr,
                "AVCFRAME n=%u result=%d bytes=%u refs=%u fnv=%08x "
                "errors=%u t=%" PRId64 "\n",
                s->frames, status, n, j.refs, hash, s->errors,
                qemu_clock_get_us(QEMU_CLOCK_VIRTUAL));
    }
    return status;
}

static void c7_avc_update_irq(C7Avc *s)
{
    qemu_set_irq(s->irq, !!(s->ic[1] & s->ic[3] & C7_AVC_EDGE));
}

static void c7_avc_finish(void *opaque)
{
    C7Avc *s = opaque;
    int result;
    if (!s->busy) {
        return;
    }
    s->frames++;
    result = c7_avc_submit(s);
    s->busy = false;
    s->reg[C7_AVC_GO / 4] &= ~1u;
    s->reg[C7_AVC_STAT / 4] = result == 0 ? 0 : C7_AVC_ERR;
    if (!result) {
        c7_clock_on_avc();
        c7_video_decoded(&s->latched[0xcc / 4], s->frames);
    }
    if (result != 0) {
        s->errors++;
    }
    if (s->trace && (s->frames < 5 || (result != 0 && s->errors < 10))) {
        fprintf(stderr, "AVCIRQ n=%u result=%d mask=%08x pending=%08x\n", s->frames, result,
                s->ic[1], s->ic[3]);
    }
    s->ic[3] |= C7_AVC_EDGE;
    c7_avc_update_irq(s);
}

static uint64_t c7_avc_read(void *opaque, hwaddr off, unsigned size)
{
    C7Avc *s = opaque;
    return s->reg[off >> 2];
}

static void c7_avc_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    C7Avc *s = opaque;
    s->reg[off >> 2] = v;
    if (off == 0xec && (v & 1)) {
        timer_del(s->timer);
        s->busy = false;
        s->reg[C7_AVC_GO / 4] &= ~1u;
        s->reg[C7_AVC_STAT / 4] = 0;
    }
    if (off == C7_AVC_GO && (v & 1) && !s->busy) {
        s->busy = true;
        memcpy(s->latched, s->reg, sizeof(s->latched));
        s->reg[C7_AVC_STAT / 4] = 0;
        /* Model asynchronous work on the virtual clock, never a host sleep. */
        timer_mod(s->timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 100000 + ((v >> 1) & 2047) * 2000);
    }
}

static uint64_t c7_edge_read(void *opaque, hwaddr off, unsigned size)
{
    C7Avc *s = opaque;
    return s->ic[off >> 2];
}

static void c7_edge_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    C7Avc *s = opaque;
    if (off == 0xc) {
        s->ic[3] &= ~v;
    } else {
        s->ic[off >> 2] = v;
    }
    if (s->trace && s->frames < 4 && (v & 8)) {
        fprintf(stderr, "AVCEDGE +%x=%08x pending=%08x\n", (unsigned)off, (unsigned)v, s->ic[3]);
    }
    c7_avc_update_irq(s);
}

static const MemoryRegionOps c7_avc_ops = {
    .read = c7_avc_read,
    .write = c7_avc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = {.min_access_size = 4, .max_access_size = 4},
};
static const MemoryRegionOps c7_edge_ops = {
    .read = c7_edge_read,
    .write = c7_edge_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = {.min_access_size = 4, .max_access_size = 4},
};

static void c7_avc_reset(void *opaque)
{
    C7Avc *s = opaque;
    timer_del(s->timer);
    s->busy = false;
    memset(s->reg, 0, sizeof(s->reg));
    memset(s->ic, 0, sizeof(s->ic));
    c7_avc_free(&s->core);
    g_clear_pointer(&s->memory, g_free);
    c7_avc_update_irq(s);
}

static void c7_avc_init(MemoryRegion *sysmem, qemu_irq irq)
{
    C7Avc *s = g_new0(C7Avc, 1);
    s->irq = irq;
    s->trace = getenv("C7TRACEAV") != NULL;
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, c7_avc_finish, s);
    memory_region_init_io(&s->edge, NULL, &c7_edge_ops, s, "s5l8702.edgeic", EDGEIC_MEM_SIZE);
    memory_region_add_subregion(sysmem, EDGEIC_MEM_BASE, &s->edge);
    memory_region_init_io(&s->block, NULL, &c7_avc_ops, s, "s5l8702.avc", 0x1000);
    memory_region_add_subregion(sysmem, C7_AVC_BASE, &s->block);
    qemu_register_reset(c7_avc_reset, s);
}