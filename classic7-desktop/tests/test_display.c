/* Offline tests of the actual display/scanout code. No guest assets needed.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint64_t hwaddr;
typedef struct IPodClassicDispState {
    uint32_t reg[64];
} IPodClassicDispState;
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define CLAMP(v, a, b) ((v) < (a) ? (a) : MIN((v), (b)))
#define g_clear_pointer(p, destructor)                                                             \
    do {                                                                                           \
        destructor(*(p));                                                                          \
        *(p) = NULL;                                                                               \
    } while (0)
#define g_new(t, n) ((t *)malloc((n) * sizeof(t)))
#define g_free free
#define QEMU_CLOCK_VIRTUAL 0
#define SDRAM 0x08000000u
static uint8_t ram[4096];
static unsigned mappings;
static uint16_t lcd[320 * 240];
static int64_t now, lag;
static void *cpu_physical_memory_map(hwaddr addr, hwaddr *n, bool wr)
{
    assert(!wr && addr >= SDRAM);
    addr -= SDRAM;
    if (addr >= sizeof(ram)) {
        return NULL;
    }
    *n = MIN(*n, sizeof(ram) - addr);
    mappings++;
    return &ram[addr];
}
static void cpu_physical_memory_unmap(void *mem, hwaddr bytes, bool wr, hwaddr used)
{
    assert(!wr && used <= bytes && mappings && mem);
    mappings--;
}
static inline uint16_t disp_rgb565(unsigned r, unsigned g, unsigned b)
{
    return ((r & 0xf8) << 8) | ((g & 0xfc) << 3) | (b >> 3);
}
static int64_t qemu_clock_get_us(int clock)
{
    assert(!clock);
    return now;
}
int64_t c7_speaker_queue_us(void)
{
    return lag;
}
#define G_BYTE_ORDER 1234
#define G_LITTLE_ENDIAN 1234
#include <c7_plane.inc>
#include <c7_layer.inc>
#include <c7_video.inc>
#include <c7_present.inc>

static IPodClassicDispState chip;
static uint32_t *r = chip.reg;
static void color(unsigned y, unsigned u, unsigned v)
{
    for (int i = 0; i < 4; i++) {
        memset(ram + 8 * i, y, 4);
    }
    for (int i = 0; i < 2; i++) {
        memset(ram + 128 + 4 * i, u, 2);
        memset(ram + 256 + 4 * i, v, 2);
    }
}
static bool draw(void)
{
    bool ok = c7_disp_video(&chip, lcd, 320, 240);
    assert(!mappings);
    return ok;
}
static void regs(void)
{
    memset(&chip, 0, sizeof(chip));
    r[8 / 4] = 0x80;
    r[0x2c / 4] = (4 << 16) | 8;
    r[0x34 / 4] = 0x30003;
    r[0x38 / 4] = SDRAM | 0x80000000;
    r[0x3c / 4] = SDRAM + 128;
    r[0x44 / 4] = SDRAM + 256;
    r[0x4c / 4] = 0x10001000;
    r[0x54 / 4] = 0x40004;
}
static void post(unsigned serial)
{
    uint32_t a[3] = {SDRAM, SDRAM + 128, SDRAM + 256};
    c7_video_decoded(a, serial);
}
static void compare_video_rows(void)
{
    uint8_t samples[3][64 * 32];
    C7DispPlane planes[3];
    uint16_t actual[68];
    uint32_t seed = 0x131;
    for (unsigned k = 0; k < 3; k++) {
        planes[k].p = samples[k];
        for (unsigned i = 0; i < sizeof(samples[k]); ++i) {
            seed = seed * 1664525 + 1013904223;
            samples[k][i] = seed >> 24;
        }
    }
    for (unsigned last_x = 60; last_x < 64; ++last_x) {
        for (unsigned last_y = 29; last_y < 32; ++last_y) {
            for (unsigned y = 0; y <= last_y; ++y) {
                for (unsigned step = 1; step <= 5; ++step) {
                    for (unsigned sx = 0; sx < 3; ++sx) {
                        c7_integer_row(actual,planes,68,y,sx,step,last_x,last_y,64,32);
                        uint16_t cropped[29];
                        c7_integer_row(cropped,planes,29,y,sx,step,last_x,last_y,64,32);
                        assert(!memcmp(cropped,actual,sizeof(cropped)));
                        for (unsigned x = 0; x < 68; ++x) {
                            unsigned fx = MIN(sx + step*x,last_x) << 12;
                            unsigned fy = y << 12;
                            int l = c7_sample(samples[0],64,fx,fy,last_x,last_y);
                            int u = c7_sample(samples[1],32,fx>>1,fy>>1,last_x>>1,last_y>>1);
                            int v = c7_sample(samples[2],32,fx>>1,fy>>1,last_x>>1,last_y>>1);
                            assert(actual[x] == c7_yuv565(l,u,v));
                        }
                    }
                }
            }
        }
    }
    puts("YUV PASS: integer sampling equals the fractional reference for 379440 pixels");
}
static void clipped_layer_tests(void)
{
    /* Exercise partial tiles, unaligned reads, and predicate changes within
     * a single scan line. Compare the guard pixels on both sides as well. */
    uint8_t src[320 * 4 + 3];
    uint16_t dst[322], expected[322];
    for (unsigned offset = 0; offset <= 3; ++offset) {
        for (unsigned i = 0; i < 320; ++i) {
            uint8_t *px = src + offset + 4 * i;
            px[0] = i * 13;
            px[1] = i * 17;
            px[2] = i * 19;
            px[3] = i < 32 ? 0 : i < 64 ? 255 : i - 64;
        }
        for (unsigned w = 1; w <= 320; ++w) {
            for (unsigned i = 0; i < 322; ++i) {
                dst[i] = expected[i] = 0x5f13 ^ (i * 173);
            }
            for (unsigned i = 0; i < w; ++i) {
                const uint8_t *px = src + offset + 4 * i;
                unsigned a = px[3], b = 255 - a, d = expected[i + 1];
                expected[i + 1] = disp_rgb565((px[2] * a + (d >> 11) * 8 * b) / 255,
                                               (px[1] * a + ((d >> 5) & 63) * 4 * b) / 255,
                                               (px[0] * a + (d & 31) * 8 * b) / 255);
            }
            c7_layer_row(dst + 1, src + offset, w, 4, true);
            assert(!memcmp(dst, expected, sizeof(dst)));
        }
    }
    puts("LCD: all widths 1..320, unaligned mixed/opaque/transparent tiles and guard pixels OK");
}

static void layer_tests(void)
{
    /* Independent reference for every alpha value and both visible formats. */
    for (unsigned i = 0; i < sizeof(ram); ++i) {
        ram[i] = (i * 131 + i / 4) & 255;
    }
    for (unsigned i = 0; i < 256; ++i) {
        ram[4*i+3] = i;
    }
    for (unsigned bpp = 2; bpp <= 4; bpp += 2) {
        for (unsigned alpha = 0; alpha <= 1; ++alpha) {
            for (unsigned pad = 0; pad <= 3; ++pad) {
                unsigned w = 32, h = 8, pitch = w + pad, stride = w * bpp + pad;
                uint16_t expected[300], actual[300];
                for (unsigned i = 0; i < 300; ++i) {
                    actual[i] = expected[i] = 0xa3c7 ^ (i * 97);
                }
                for (unsigned y = 0; y < h; ++y) {
                    for (unsigned x = 0; x < w; ++x) {
                        const uint8_t *p = ram + y * stride + x * bpp;
                        uint16_t *dst = expected + y * pitch + x;
                        if (bpp == 2) {
                            *dst = p[0] | (p[1] << 8);
                        } else {
                            unsigned a = alpha ? p[3] : 255, inv = 255 - a;
                            unsigned r = (*dst >> 11) * 8, g = ((*dst >> 5) & 63) * 4;
                            unsigned b = (*dst & 31) * 8;
                            *dst = disp_rgb565((a * p[2] + inv * r) / 255,
                                               (a * p[1] + inv * g) / 255,
                                               (a * p[0] + inv * b) / 255);
                        }
                    }
                }
                assert(c7_mapped_layer(actual, pitch, SDRAM | 0x80000000u, stride,
                                       w, h, bpp, alpha));
                assert(!mappings && !memcmp(expected, actual, sizeof(actual)));
            }
        }
    }
    assert(!c7_mapped_layer(lcd, 32, SDRAM+4090, 64, 32, 1, 2, false));
    assert(!c7_mapped_layer(lcd, 32, SDRAM, 63, 32, 1, 2, false));
    assert(!c7_mapped_layer(lcd, 32, SDRAM-1, 64, 32, 1, 2, false));
    assert(!mappings);
    memset(ram,0,sizeof(ram));
    puts("LCD PASS: 4096 RGB565/BGRA pixels, alpha, stride, padding, alias and partial map");
}

int main(void)
{
    layer_tests();
    clipped_layer_tests();
    compare_video_rows();
    regs();
    color(235, 128, 128);
    assert(draw() && lcd[0] == 0xffff && lcd[3 * 320 + 3] == 0xffff && !lcd[4]);
    r[0x2c / 4] = 0x00020004;
    r[0x34 / 4] = 0x00040004;
    memset(ram, 235, 16);
    memset(ram + 128, 128, 4);
    memset(ram + 256, 128, 4);
    assert(draw() && lcd[3 * 320 + 3] == 0xffff && !lcd[4]);
    r[0x54 / 4] = 0x00020002;
    r[0x4c / 4] = 0x20002000;
    assert(draw() && lcd[321] == 0xffff && !lcd[322]);
    regs();
    color(81, 90, 240);
    assert(draw() && lcd[320] == 0xf800);
    color(41, 240, 110);
    assert(draw() && lcd[321] == 0x001f);
    color(145, 54, 34);
    assert(draw() && lcd[323] == 0x07e0);
    color(16, 128, 128);
    ram[1] = 235;
    r[0x4c / 4] = 0x10000800;
    r[0x50 / 4] = 0x10001;
    assert(draw() && !lcd[321] && lcd[322] == 0x8410 && lcd[323] == 0xffff);
    r[0x50 / 4] = (319 << 16) + 239;
    r[0x30 / 4] = 0x10000;
    assert(draw() && lcd[239 * 320 + 319] == 0xffff);
    regs();
    r[0x38 / 4] = SDRAM - 4;
    assert(!draw());
    regs();
    r[0x38 / 4] = 0xbfffffe;
    assert(!draw());
    regs();
    r[0x44 / 4] = SDRAM + 4094;
    assert(!draw());
    regs();
    r[0x3c / 4] = SDRAM + 4096;
    assert(!draw());
    regs();
    r[0x2c / 4] = 0x40003;
    assert(!draw());
    regs();
    r[0x4c / 4] = 0;
    assert(!draw());
    regs();
    r[8 / 4] = 0;
    assert(!draw());
    regs();
    r[8 / 4] = 0x180;
    lcd[7] = 123;
    assert(draw() && lcd[7] == 123);
    regs();
    lag = 250000;
    color(81, 90, 240);
    assert(draw() && !panel.frame);
    post(1);
    assert(draw() && panel.count == 1 && lcd[0] == 0xf800);
    color(41, 240, 110);
    now = 40000;
    post(2);
    c7_video_scan(&chip);
    color(16, 128, 128);
    assert(draw() && panel.count == 2 && lcd[0] == 0xf800);
    now = 289999;
    assert(draw() && lcd[0] == 0xf800);
    now++;
    assert(draw() && lcd[0] == 0x001f && panel.count == 1);
    r[8 / 4] = 0;
    assert(c7_video_tail(&chip, lcd, 320, 240) && lcd[0] == 0x001f);
    c7_video_user_exit();
    assert(!c7_video_tail(&chip, lcd, 320, 240));
    r[8 / 4] = 0x80;
    color(235, 128, 128);
    now += 5000000;
    assert(draw() && lcd[0] == 0x001f && panel.count == 1);
    r[0x50 / 4] = 1;
    assert(draw() && !lcd[0] && lcd[320] == 0xffff);
    r[0x40 / 4] = 4;
    assert(!draw() && !panel.frame);
    regs();
    lag = 0;
    assert(draw() && !panel.frame);
    lag = 300000;
    for (unsigned n = 0; n < 7; n++) {
        now = 10000000 + 40000 * n + (n == 3 ? 14000 : 0);
        post(3 + n);
        assert(draw() && panel.count == n + 1);
    }
    assert(panel.frame[3].when == 10422000);
    for (unsigned n = 0; n < 128; n++) {
        now += 2000;
        post(n + 10);
        assert(draw() && panel.count <= C7_CAPACITY);
    }
    r[8 / 4] = 0x180;
    assert(draw() && !panel.frame && !panel.count);
    assert(!mappings);
    puts("DISP: YUV420 stride, color, crop, scale, DMA limits, UI, timing, pause and 128 queued "
         "frames OK");
    return 0;
}
