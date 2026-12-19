/* Isolated scanout kernels. No window, guest assets, or host GPU needed.
 * Compare builds on the same host and compiler with the same -O2 settings.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#define main c7_unit_main
#include "test_display.c"
#undef main
#include <windows.h>

enum { W = 320, H = 240, FRAMES = 320 };
static uint8_t source[W * H * 4], u[W * H], v[W * H];

static void fill(void)
{
    uint32_t seed = 73;
    for (unsigned i = 0; i < sizeof(source); i++) {
        seed = 1664525 * seed + 1013904223;
        source[i] = seed >> 24;
    }
    memcpy(u, source + W * H, sizeof(u));
    memcpy(v, source + W * H * 2, sizeof(v));
}

static uint64_t elapsed(void)
{
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return counter.QuadPart;
}

static void measure(const char *name, unsigned step, int alpha)
{
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    C7DispPlane planes[] = {{0, source}, {0, u}, {0, v}};
    uint32_t sum = 0;
    fill();
    if (alpha == 0 || alpha == 255) {
        for (unsigned i = 3; i < sizeof(source); i += 4) {
            source[i] = alpha;
        }
    }
    memset(lcd, 0x39, sizeof(lcd));
    uint64_t start = elapsed();
    for (unsigned frame = 0; frame < FRAMES; ++frame) {
        source[frame * 4] ^= (uint8_t)frame;
        for (unsigned y = 0; y < H; ++y) {
            if (step) {
                c7_integer_row(lcd + y * W, planes, W, y * step, 0, step, W * step - 1,
                               H * step - 1, W * step, W * step / 2);
            } else {
                c7_layer_row(lcd + y * W, source + y * W * 4, W, 4, alpha >= 0);
            }
        }
        sum += lcd[frame % W];
    }
    double us = (elapsed() - start) * 1e6 / frequency.QuadPart / FRAMES;
    for (unsigned i = 0; i < W * H; ++i) {
        sum = sum * 33u + lcd[i];
    }
    printf("%s %.3f %08x\n", name, us, sum);
}

int main(void)
{
    measure("YUV1", 1, -1);
    measure("YUV2", 2, -1);
    measure("BGRA", 0, -1);
    measure("transparent", 0, 0);
    measure("opaque", 0, 255);
    measure("mixed", 0, 1);
    return 0;
}
