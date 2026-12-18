/* Synthetic peripheral regression. No firmware, image or media file.
 * Loads a minimal substitute for the QEMU bus and virtual timer; the register
 * handlers, CAVLC body import, decoder and reference/output DMA are real.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <assert.h>
#include <stdint.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdbool.h>

#define SDRAM_MEM_BASE 0x08000000u
#define SDRAM_MEM_SIZE 0x04000000u
#define EDGEIC_MEM_SIZE 0x1000u
#define EDGEIC_MEM_BASE 0x38e02000u
#define DEVICE_LITTLE_ENDIAN 0
#define QEMU_CLOCK_VIRTUAL 0
#define QEMU_CLOCK_REALTIME 1
#define g_malloc malloc
#define g_new0(t, n) calloc(n, sizeof(t))
#define g_clear_pointer(p, f)                                                                      \
    do {                                                                                           \
        free(*(p));                                                                                \
        *(p) = NULL;                                                                               \
    } while (0)
#define le32_to_cpu(x) (x)
typedef uint64_t hwaddr;
typedef int MemoryRegion;
typedef int *qemu_irq;
typedef struct QEMUTimer {
    void (*cb)(void *);
    void *opaque;
    int64_t when;
} QEMUTimer;
typedef struct MemoryRegionOps {
    uint64_t (*read)(void *, hwaddr, unsigned);
    void (*write)(void *, hwaddr, uint64_t, unsigned);
    int endianness;
    struct {
        unsigned min_access_size, max_access_size;
    } impl;
} MemoryRegionOps;
static QEMUTimer timer;
static int64_t now;
static unsigned notes, budget;
void c7_clock_on_avc(void)
{
    budget++;
}
static uint8_t ram[8u << 20];
static uint8_t *at(uint32_t addr, size_t n)
{
    addr &= 0x7fffffff;
    assert(addr >= SDRAM_MEM_BASE && (uint64_t)addr + n <= SDRAM_MEM_BASE + sizeof(ram));
    return ram + (addr - SDRAM_MEM_BASE);
}
static void cpu_physical_memory_read(uint32_t addr, void *p, size_t n)
{
    memcpy(p, at(addr, n), n);
}
static void cpu_physical_memory_write(uint32_t addr, const void *p, size_t n)
{
    memcpy(at(addr, n), p, n);
}
static void qemu_set_irq(qemu_irq irq, int v)
{
    *irq = v;
}
static int64_t qemu_clock_get_ns(int type)
{
    return now;
}
static int64_t qemu_clock_get_us(int type)
{
    return now / 1000;
}
static QEMUTimer *timer_new_ns(int type, void (*cb)(void *), void *p)
{
    timer.cb = cb;
    timer.opaque = p;
    return &timer;
}
static void timer_del(QEMUTimer *t)
{
    t->when = 0;
}
static void timer_mod(QEMUTimer *t, int64_t expiry)
{
    assert(expiry > now);
    t->when = expiry;
}
static void memory_region_init_io(int *a, void *b, const MemoryRegionOps *op, void *p,
                                  const char *n, size_t len)
{
    assert(op && op->read && op->write && len);
}
static void memory_region_add_subregion(int *p, hwaddr addr, int *t)
{
    assert(addr == EDGEIC_MEM_BASE || addr == 0x39800000);
}
static void qemu_register_reset(void (*cb)(void *), void *p)
{
    cb(p);
}
void c7_video_decoded(const uint32_t *planes, unsigned serial)
{
    assert(serial && planes[0]);
    notes++;
}
#include <c7_avc.inc>

static int irq;
static C7Avc *dev;
static void wr(unsigned off, uint32_t val)
{
    c7_avc_write(dev, off, val, 4);
}
static uint32_t rd(unsigned off)
{
    return c7_avc_read(dev, off, 4);
}
static void ic(unsigned off, uint32_t val)
{
    c7_edge_write(dev, off, val, 4);
}
static uint32_t status(void)
{
    return c7_edge_read(dev, 0xc, 4);
}
static void service(void)
{
    assert(dev->busy && timer.when > now && (rd(0xe8) & 1));
    now = timer.when;
    timer_del(&timer);
    timer.cb(timer.opaque);
    assert(!dev->busy && !(rd(0xe8) & 1) && (status() & 8));
}
static unsigned pskip(uint8_t *p, unsigned count, unsigned skip)
{
    unsigned n = 0, k = count + 1;
    for (unsigned v = k; v > 1; v >>= 1) {
        n++;
    }
    /* ue(mb_skip_run) followed by rbsp_trailing_bits. */
    unsigned bits = skip + n + n + 2;
    uint32_t v = (2 * k + 1) << (32 - bits);
    for (unsigned i = 0; i < 4; i++) {
        p[i] = (uint8_t)(v >> (24 - 8 * i));
    }
    return (bits + 7) / 8;
}
enum { DESC = 0x08000040, DATA = 0x08008000, DST = 0x08100000, REF = 0x08400000 };
static unsigned tests;
static void frame(unsigned cols, unsigned rows, unsigned slices, unsigned pad, unsigned refs,
                  unsigned skip)
{
    unsigned mb = cols * rows, ypitch = cols * 16 + 2 * pad, cpitch = ypitch / 2;
    assert(slices <= mb && mb < 2048);
    wr(0xdc, DESC | 0x80000000);
    wr(0xe0, cols | (rows << 8));
    wr(0xe4, ypitch | (cpitch << 16));
    for (unsigned k = 0; k < 48; k++) {
        wr(k * 4, 0);
    }
    for (unsigned c = 0; c < 3; c++) {
        unsigned dest = DST + c * (1 << 20), src = REF + c * (1 << 20);
        wr(0xcc + c * 4, dest | 0x80000000);
        memset(at(dest, 1 << 20), 0xad, 1 << 20);
        for (unsigned k = 0; k < refs; k++) {
            unsigned rp = src + (k ? 0x80000 : 0);
            assert((size_t)ypitch * rows * 16 <= 0x80000);
            wr(12 * k + 4 * c, rp);
            memset(at(rp, 0x80000), k ? 227 : 64 + c * 52, 0x80000);
        }
    }
    /* Inactive entries may be stale after IDR. Never DMA from them. */
    if (refs && refs < C7_AVC_REFS) {
        wr(12 * refs, 0x0bffffff);
    }
    for (unsigned i = 0; i < slices; i++) {
        unsigned n = (i + 1) * mb / slices - i * mb / slices;
        unsigned addr = DATA + 4096 * i;
        uint8_t *p = at(addr, 4096);
        unsigned len;
        if (refs) {
            len = pskip(p, n, skip);
        } else {
            /* I_16x16_DC, zero chroma/luma coefficients. */
            memset(p, 0x27, n);
            p[n] = 0x80;
            len = n + 1;
        }
        uint32_t w[8] = {(i << 21) | (n << 10) | ((refs ? 0 : 2) << 6) | 26,
                         0x100 | (refs ? (refs - 1) << 10 : 0),
                         0,
                         0,
                         refs ? skip : 0,
                         addr | 0x80000000,
                         len,
                         0};
        memcpy(at(DESC + 32 * i, 32), w, 32);
    }
    ic(4, 0);
    wr(0xe8, 0x88000001 | (slices << 16) | (mb << 1));
    assert(!irq && !status() && *at(DST, 1) == 0xad);
    wr(0xcc, 0); /* GO latched the destination. */
    unsigned before = dev->errors;
    service();
    if (dev->errors != before) {
        fprintf(stderr, "bad frame %ux%u slices=%u refs=%u\n", cols, rows, slices, refs);
    }
    assert(!irq && !rd(0xf4) && dev->errors == before);
    ic(4, 8);
    assert(irq);
    ic(0xc, 2);
    assert(irq);
    ic(0xc, 8);
    assert(!irq && status() == 0);
    for (unsigned c = 0; c < 3; c++) {
        unsigned m = c ? 8 : 16, stride = c ? cpitch : ypitch;
        for (unsigned y = 0; y < rows * m; y++) {
            uint8_t *a = at(DST + c * (1 << 20) + stride * y, stride);
            for (unsigned x = 0; x < stride; x++) {
                unsigned exp = x >= cols * m ? 0xad : refs ? 64 + c * 52 : 128;
                assert(a[x] == exp);
            }
        }
    }
    tests++;
}
/* I_PCM byte alignment is measured against the *original* NAL.  The
 * board gets the bit skip from the guest, not that original NAL header.
 * Use all 8 offsets for both I and P slices, with a legal PCM payload. */
static void pcm_frame(unsigned skip, unsigned p)
{
    uint8_t *b = at(DATA, 4096), expected[384];
    memset(b, 0, 4096);
    unsigned pos = skip;
    if (p) {
        b[pos / 8] |= 128 >> (pos & 7);
        pos++;
    }                                /* mb_skip_run = 0 */
    unsigned ue_value = p ? 31 : 26; /* mb_type = 30 in P, 25 in I */
    for (unsigned i = 0; i < 9; i++, pos++) {
        if ((ue_value >> (8 - i)) & 1) {
            b[pos / 8] |= 128 >> (pos & 7);
        }
    }
    unsigned addr = (pos + 7) / 8;
    for (unsigned i = 0; i < 384; i++) {
        b[addr + i] = expected[i] = 5 + ((i * 97 + skip * 7) % 237);
    }
    b[addr + 384] = 0x80;
    wr(0xe0, 0x101);
    wr(0xe4, 0x00080010);
    wr(0xcc, DST);
    wr(0xd0, DST + 256);
    wr(0xd4, DST + 320);
    wr(0, REF);
    wr(4, REF + 256);
    wr(8, REF + 320);
    wr(0xdc, DESC);
    uint32_t w[8] = {
        (1u << 10) | (p ? 0 : (2u << 6)) | (15 + skip), 0x100, 0, 0, skip, DATA, addr + 385, 0};
    memcpy(at(DESC, 32), w, 32);
    memset(at(DST, 384), 0xec, 384);
    wr(0xe8, 0x10003);
    service();
    if (rd(0xf4) || memcmp(at(DST, 384), expected, 384)) {
        printf("BAD PCM %c offset=%u stat=%x Y[0]=%02x expected=%02x\n", p ? 'P' : 'I', skip,
               rd(0xf4), *at(DST, 1), expected[0]);
    } else {
        tests++;
    }
    ic(0xc, 8);
}

/* The PPS initial QP is not a device register. Mix four different
 * slice QPs, and insert emulation-prevention bytes into the PCM data. */
static unsigned eglen(unsigned value)
{
    unsigned bits = 1;
    for (++value; value > 1; value >>= 1) {
        bits += 2;
    }
    return bits;
}

static void varied_pcm_frame(unsigned frame_bits, unsigned p)
{
    const unsigned qp[4] = {28, 30, 19, 29};
    uint8_t expected[4 * 384];
    uint8_t source[4][1024];
    wr(0xe0, 0x401);
    wr(0xe4, 0x00080010);
    wr(0xcc, DST);
    wr(0xd0, DST + 1024);
    wr(0xd4, DST + 1280);
    wr(0, REF);
    wr(4, REF + 1024);
    wr(8, REF + 1280);
    wr(0xdc, DESC);
    for (unsigned k = 0; k < 4; k++) {
        uint8_t *b = at(DATA + k * 1024, 1024);
        memset(b, 0, 1024);
        int d = (int)qp[k] - 28;
        unsigned skip =
            (eglen(k) + frame_bits + eglen(d > 0 ? 2 * d - 1 : -2 * d) + (p ? 8 : 10)) & 7;
        unsigned pos = skip;
        if (p) {
            b[pos / 8] |= 128 >> (pos & 7);
            pos++;
        }
        for (unsigned i = 0; i < 9; i++, pos++) {
            if (((p ? 31 : 26) >> (8 - i)) & 1) {
                b[pos / 8] |= 128 >> (pos & 7);
            }
        }
        unsigned len = (pos + 7) / 8, zeros = b[len - 1] ? 0 : 1;
        for (unsigned i = 0; i < 384; i++) {
            unsigned idx = i < 256   ? k * 256 + i
                           : i < 320 ? 1024 + k * 64 + i - 256
                                     : 1280 + k * 64 + i - 320;
            unsigned c = i % 29 < 2 ? 0 : i % 29 == 2 ? k : 7 + ((i * 97 + k * 5) % 201);
            expected[idx] = c;
            if (zeros == 2 && c <= 3) {
                b[len++] = 3;
                zeros = 0;
            }
            b[len++] = c;
            zeros = c ? 0 : zeros + 1;
        }
        b[len++] = 0x80;
        memcpy(source[k], b, 1024);
        uint32_t w[8] = {(k << 21) | (1u << 10) | (p ? 0 : (2u << 6)) | qp[k],
                         0x100,
                         0,
                         0,
                         skip,
                         DATA + 1024 * k,
                         len,
                         0};
        memcpy(at(DESC + 32 * k, 32), w, 32);
    }
    memset(at(DST, sizeof(expected)), 0xec, sizeof(expected));
    wr(0xe8, 0x40009);
    service();
    assert(!rd(0xf4) && !memcmp(at(DST, sizeof(expected)), expected, sizeof(expected)));
    assert(!memcmp(at(DATA, sizeof(source)), source, sizeof(source)));
    ic(0xc, 8);
    tests++;
}

int main(void)
{
    c7_avc_init(NULL, &irq);
    dev = timer.opaque;
    frame(1, 1, 1, 0, 0, 0);
    frame(20, 15, 1, 0, 0, 0);
    frame(40, 23, 2, 4, 0, 0);
    frame(40, 30, 10, 8, 0, 0);
    for (unsigned i = 0; i < 8; i++) {
        frame(40, 23, 2, 8, 1, i);
    }
    frame(20, 15, 3, 0, 2, 4);
    frame(30, 17, 3, 0, 3, 2);
    frame(40, 30, 4, 0, 2, 6);
    for (unsigned p = 0; p < 2; p++) {
        for (unsigned i = 0; i < 8; i++) {
            pcm_frame(i, p);
        }
    }
    for (unsigned p = 0; p < 2; p++) {
        for (unsigned i = 4; i < 12; i++) {
            varied_pcm_frame(i, p);
        }
    }
    assert(tests == 47 && tests == notes);
    /* Reject partial, oversized and out-of-range jobs, then recover. */
    for (unsigned i = 0; i < 7; i++) {
        uint32_t ctrl = (1u << 16) | 3;
        wr(0xe0, 0x101);
        wr(0xe4, 0x00080010);
        wr(0xcc, DST);
        wr(0xd0, DST + 256);
        wr(0xd4, DST + 320);
        wr(0xdc, DESC);
        uint32_t w[8] = {1 << 10 | 2 << 6 | 26, 0x100, 0, 0, 0, DATA, 2, 0};
        if (i == 0) {
            wr(0xdc, 0x0bfffff0);
        }
        if (i == 1) {
            wr(0xd4, 0x0bfffff0);
        }
        if (i == 2) {
            w[6] = C7_AVC_MAX_AU + 1;
        }
        if (i == 3) {
            w[4] = 8;
        }
        if (i == 4) {
            w[0] = 1 << 10 | 1 << 6 | 26;
        }
        if (i == 5) {
            ctrl = 1;
        }
        if (i == 6) {
            w[0] = (1 << 10) | 26;
            w[1] = 0x0500;
            wr(12, 0x0bffffff);
        }
        memcpy(at(DESC, 32), w, 32);
        memset(at(DST, 384), 0x65, 384);
        wr(0xe8, ctrl);
        service();
        assert(irq && (rd(0xf4) & C7_AVC_ERR));
        for (unsigned j = 0; j < 384; j++) {
            assert(at(DST, 384)[j] == 0x65);
        }
        ic(0xc, 8);
    }
    assert(notes == tests && dev->errors == 7 && budget == notes);
    wr(0xe8, 0x10003);
    wr(0xec, 1);
    assert(!timer.when && !dev->busy && !irq);
    frame(1, 1, 1, 0, 0, 0);
    assert(budget == notes);
    c7_avc_reset(dev);
    assert(!irq && !dev->core && !dev->memory && !timer.when);
    printf("AVC PASS %u valid DMA frames, 7 rejected jobs, reset and recovery\n", tests);
    free(dev);
    return 0;
}
