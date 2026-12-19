/* Measure the actual emulated AVC submission with synthetic P-skip slices.
 * Repeat at the same DMA addresses, changing the live reference each time.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#define main c7_avc_unit_main
#include "test_avc.c"
#undef main
#include <windows.h>

static void measure(unsigned cols, unsigned rows, unsigned refs, int pattern)
{
    enum { FRAMES = 100 };
    LARGE_INTEGER frequency, start, end;
    QueryPerformanceFrequency(&frequency);
    frame(cols, rows, 2, 0, refs, 3);
    uint32_t seed = 37;
    for (unsigned c = 0; c < 3; ++c) {
        unsigned bytes = cols * rows * (c ? 64 : 256);
        uint8_t *src = at(REF + (c << 20), bytes);
        for (unsigned i = 0; i < bytes; ++i) {
            seed = seed * 1664525 + 1013904223;
            unsigned pixel = seed >> 24;
            src[i] = pattern == 0 ? 16 + pixel % 220 : pattern == 1 ? pixel : 0;
        }
    }
    QueryPerformanceCounter(&start);
    for (unsigned i = 0; i < FRAMES; ++i) {
        *at(REF, 1) = i;
        int rc = c7_avc_submit(dev);
        assert(rc == 0 && *at(DST, 1) == i);
    }
    QueryPerformanceCounter(&end);
    for (unsigned c = 0; c < 3; ++c) {
        unsigned bytes = cols * rows * (c ? 64 : 256);
        assert(!memcmp(at(REF + (c << 20), bytes), at(DST + (c << 20), bytes), bytes));
    }
    double us = (end.QuadPart - start.QuadPart) * 1e6 / frequency.QuadPart / FRAMES;
    printf("%ux%u-%uref-%d %.3f\n", cols * 16, rows * 16, refs, pattern, us);
}

int main(void)
{
    c7_avc_init(NULL, &irq);
    dev = timer.opaque;
    measure(20, 15, 1, 0);
    measure(40, 30, 2, 0);
    measure(40, 30, 2, 1);
    measure(20, 15, 1, 2);
    c7_avc_reset(dev);
    free(dev);
    return 0;
}
