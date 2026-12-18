
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#define MEMTXATTRS_UNSPECIFIED 0
#define RCU_READ_LOCK_GUARD() ((void)0)
typedef struct {
    uint32_t src, dest, lli, ctrl, conf;
} pl080_channel;
typedef struct {
    uint32_t paced_lines;
    int downstream_as;
    uint32_t tc_mask, err_mask, tc_int, err_int, conf, req_burst, req_single, paced_pending,
        tc_count[8];
    int irq, inttc, interr, running, nchannels;
    pl080_channel chan[8];
} PL080State;
typedef struct {
    const char *name;
} MemoryRegion;
typedef struct {
    void *ptr;
    uint64_t xlat;
    struct {
        MemoryRegion *mr;
    } mrs;
} MemoryRegionCache;
static unsigned reads, linked;
static uint8_t mem[8192];
static MemoryRegion ram = {"ram"}, i2s = {"s5l8702.i2s"};
static int destroyed, which, mode;
static unsigned writes, count;
static uint32_t start;
static pl080_channel *current;
volatile uint64_t c7_sm1_frames = 100;
static int64_t address_space_cache_init(MemoryRegionCache *c, int *as, uint64_t addr, uint64_t len,
                                        bool wr)
{
    (void)as;
    (void)addr;
    if (!wr) {
        c->ptr = mode == 1 ? NULL : mem;
        c->mrs.mr = &ram;
        c->xlat = 0;
        return mode == 2 ? len - 1 : len;
    }
    c->ptr = mode == 3 ? mem : NULL;
    c->mrs.mr = &i2s;
    c->xlat = mode == 4 ? 0x14 : 0x10;
    return mode == 5 ? 1 : 2;
}
static const char *memory_region_name(MemoryRegion *r)
{
    return mode == 6 ? "other" : r->name;
}
static void address_space_cache_destroy(MemoryRegionCache *c)
{
    assert(c->mrs.mr);
    destroyed++;
}
static uint16_t address_space_lduw_le_cached(MemoryRegionCache *c, uint64_t off, int a, void *b)
{
    (void)c;
    (void)a;
    (void)b;
    return mem[off] | mem[off + 1] << 8;
}
static void address_space_stw_le_cached(MemoryRegionCache *c, uint64_t off, uint16_t v, int a,
                                        void *b)
{
    (void)c;
    (void)a;
    (void)b;
    assert(off == 0);
    assert(v == (uint16_t)(writes * 73 + 19));
    assert(current->src == start + (writes + 1) * 2);
    assert((current->ctrl & 4095) == count - writes);
    assert(current->lli == 0x22000080);
    assert(current->dest == 0x3ca00010);
    writes++;
}
#include "c7_dma_regs.h"

#include <inttypes.h>
#define QEMU_CLOCK_VIRTUAL 0
#define QEMU_CLOCK_REALTIME 1
#define pl080_trace_on() (false)
#define pl080_trace_tag(s) "test"
#define pl080_trace_pc() 0
#define hw_error(x) abort()
static int64_t qemu_clock_get_ns(int id)
{
    static int64_t now;
    return now += 1 + id;
}
static bool signal[3];
static unsigned pulses;
static void qemu_set_irq(int n, bool level)
{
    assert(n >= 0 && n < 3);
    if (n == 2 && !signal[n] && level) {
        pulses++;
    }
    signal[n] = level;
}
static uint32_t address_space_ldl_le(int *as, uint32_t addr, int a, void *b)
{
    assert(writes == count);
    assert(addr >= 0x22000080 && addr < 0x22000090);
    linked++;
    const uint32_t next[4] = {0x8000000, 0x3ca00010, 0x22000080, 0x84240000 | 2048};
    return next[(addr - 0x22000080) / 4];
}
static void address_space_read(int *as, uint32_t addr, int a, void *dst, int width)
{
    assert(width == 2 && addr == start + 2 * writes && writes < count);
    memcpy(dst, mem + addr - start, width);
    reads++;
}
static void address_space_write(int *as, uint32_t addr, int a, uint8_t *buf, int width)
{
    assert(width == 2 && addr == 0x3ca00010);
    address_space_stw_le_cached(NULL, 0, buf[0] | buf[1] << 8, a, NULL);
}
#include "c7_dma_transfer.inc"

int main(void)
{
    PL080State s = {.paced_lines = 1u << 10};
    pl080_channel ch;
    current = &ch;
    unsigned cases = 0;
    for (unsigned n = 2; n <= 4095; n += 17) {
        count = n;
        start = 0x08000000;
        writes = destroyed = mode = 0;
        for (unsigned i = 0; i < n; i++) {
            uint16_t v = i * 73 + 19;
            mem[i * 2] = v;
            mem[i * 2 + 1] = v >> 8;
        }
        ch = (pl080_channel){start, 0x3ca00010, 0x22000080, 0x80400000 | PL080_CCTRL_SI | n,
                             10 << 6};
        uint32_t flags = ch.ctrl & ~4095u;
        unsigned got = pl080_cached_i2s_transfer(&s, &ch, n, 1, 2, 2, NULL);
        if (getenv("CLASSIC7_DMA_CACHE") && !strcmp(getenv("CLASSIC7_DMA_CACHE"), "0")) {
            assert(!got && !writes && !destroyed);
            puts("disabled fallback PASS");
            return 0;
        }
        assert(got == n && writes == n && destroyed == 2 && ch.ctrl == flags &&
               ch.src == start + n * 2);
        cases++;
    }
    count = 32;
    start = 0x08000000;
    for (mode = 1; mode <= 6; mode++) {
        writes = destroyed = 0;
        ch = (pl080_channel){start, 0x3ca00010, 0x22000080, PL080_CCTRL_SI | count, 10 << 6};
        pl080_channel before = ch;
        assert(pl080_cached_i2s_transfer(&s, &ch, count, 1, 2, 2, NULL) == 0);
        assert(!writes && destroyed == 2 && !memcmp(&ch, &before, sizeof(ch)));
        cases++;
    }
    mode = 0;
    for (which = 0; which < 8; which++) {
        writes = destroyed = 0;
        ch = (pl080_channel){start, 0x3ca00010, 0x22000080, PL080_CCTRL_SI | count, 10 << 6};
        unsigned flow = 1, sw = 2, dw = 2, n = count;
        if (which == 0) {
            flow = 0;
        }
        if (which == 1) {
            sw = 4;
        }
        if (which == 2) {
            dw = 1;
        }
        if (which == 3) {
            n = 1;
        }
        if (which == 4) {
            ch.ctrl |= PL080_CCTRL_DI;
        }
        if (which == 5) {
            ch.src++;
        }
        if (which == 6) {
            ch.src = 0xfffffff0;
        }
        if (which == 7) {
            ch.conf = 0;
        }
        pl080_channel before = ch;
        assert(!pl080_cached_i2s_transfer(&s, &ch, n, flow, sw, dw, NULL));
        assert(!writes && !destroyed && !memcmp(&ch, &before, sizeof(ch)));
        cases++;
    }

    PL080State dma = {.nchannels = 1, .conf = 1, .irq = 2, .inttc = 1, .interr = 0};
    pl080_set_paced_line(&dma, 10, true);
    current = &dma.chan[0];
    count = 2048;
    start = 0x8000000;
    mode = 0;
    *current = (pl080_channel){start, 0x3ca00010, 0x22000080, 0x84240000 | count,
                               1 | (10 << 6) | (1 << 11) | 0x8000};
    uint64_t before = c7_dma_cached_blocks;
    for (unsigned i = 0; i < 1028; i++) {
        reads = writes = linked = 0;
        dma.tc_int = 0;
        pl080_run(&dma);
        assert(!writes && !signal[2] && !signal[1] && !signal[0]);
        pl080_pace_request(&dma, 10);
        assert(writes == count && linked == 4 && !dma.req_burst && !dma.req_single);
        assert(!dma.running && !dma.paced_pending && dma.tc_int == 1 && dma.tc_mask == 1);
        assert(signal[2] && signal[1] && !signal[0] && pulses == i + 1);
        assert(reads == ((i < 1024 && !(i & 1)) ? count : 0));
        assert(current->ctrl == (0x84240000 | count) && current->src == start &&
               current->lli == 0x22000080);
    }
    assert(c7_dma_cached_blocks - before == 516 && c7_dma_compare_seen == 1024);
    assert(c7_dma_compare_calls[0] == 512 && c7_dma_compare_calls[1] == 512);
    assert(c7_dma_compare_bytes[0] == 2097152 && c7_dma_compare_bytes[1] == 2097152);
    printf("%u linked transfers PASS, %u TC pulses, 512+512 matched blocks and 4 cached after "
           "comparison\n",
           1028u, pulses);
    printf("%u transaction-order/boundary/fallback cases PASS\n", cases);
    return 0;
}
