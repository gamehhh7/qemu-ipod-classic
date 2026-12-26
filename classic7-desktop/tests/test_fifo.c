/* Compare the real queue to a byte-stream oracle, including overflow,
 * unaligned writes, counter wrap and changes of sample clock.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#define S5L8702_I2S_MCLK_HZ 12000000u
#define cpu_to_le32(v) (v) /* x86_64 Windows test host */
#define I2S_LIVE_MASK 255u

static struct {
    uint8_t buf[I2S_LIVE_MASK + 1];
    uint32_t rd, wr, partial_frame;
    unsigned partial_bytes;
    bool heard_pcm;
} i2s_live;

static volatile uint64_t c7_audio_input_bytes, c7_audio_overflow_bytes;
#include "c7_rate.h"
#include "c7_fifo.inc"
#include "../src/audio/c7_click.h"

static void test_fifo(unsigned width)
{
    uint8_t expected[256], pending[4];
    uint32_t x = 0x8365a701u;
    unsigned count = 0, held = 0, dropped = 0;
    bool audible = false;

    memset(&i2s_live, 0, sizeof(i2s_live));
    i2s_live.rd = i2s_live.wr = UINT32_MAX - 19;
    c7_audio_input_bytes = c7_audio_overflow_bytes = 0;
    for (unsigned i = 0; i < 200000; i++) {
        x = x * 1664525u + 1013904223u;
        unsigned size = width ? width : 1 + (x >> 30);
        uint32_t v = i < 500 ? 0 : x;
        i2s_live_enqueue(v, size);
        for (unsigned j = 0; j < size; j++) {
            pending[held++] = (uint8_t)(v >> (8 * j));
            if (held == 4) {
                if (count == sizeof(expected)) {
                    dropped += 4;
                } else {
                    memcpy(expected + count, pending, 4);
                    count += 4;
                    audible |= !!(pending[0] | pending[1] | pending[2] | pending[3]);
                }
                held = 0;
            }
        }
        assert(i2s_live_used() == count && i2s_live.partial_bytes == held);
        assert(i2s_live.heard_pcm == audible && c7_audio_overflow_bytes == dropped);
        if (i % 29 == 0) {
            unsigned take = 4 * ((x >> 17) % 16);
            if (take > count) {
                take = count;
            }
            for (unsigned k = 0; k < count; k++) {
                assert(expected[k] == i2s_live.buf[(i2s_live.rd + k) & I2S_LIVE_MASK]);
            }
            count -= take;
            memmove(expected, expected + take, count);
            i2s_live.rd += take;
        }
    }
    assert(dropped > 0 && c7_audio_input_bytes > dropped && i2s_live.wr < 2000000);
}

/* A synthetic effect exercises the matching code without distributing
 * recordings or any PCM extracted from the firmware. */
static void test_paired_click(void)
{
    uint8_t buf[8192], original[8192];
    const uint32_t mask = sizeof(buf) - 1, start = UINT32_MAX - 107;
    C7ClickPair pairs = {0};
    memset(original, 0x62, sizeof(original));
    for (unsigned n = 0; n < 2; n++) {
        uint32_t at = start + n * C7_CLICK_BYTES;
        for (unsigned i = 0; i < C7_CLICK_BYTES; i++) {
            original[(at + i) & mask] = i < 4 ? (i % 2 ? 1 : 0x12) : (uint8_t)(13 * i);
        }
    }
    uint64_t id = c7_click_id(original, mask, start);
    assert(id == c7_click_id(original, mask, start + C7_CLICK_BYTES));
    memcpy(buf, original, sizeof(buf));
    uint32_t rd = start - 8, wr = start + 2 * C7_CLICK_BYTES + 12;
    c7_click_pair(&pairs, buf, mask, rd, wr, 0, id);
    assert(!memcmp(buf, original, sizeof(buf)));

    /* A partial match, an expired event or one changed sample is safe. */
    c7_click_arm(&pairs, rd, 1, 10);
    c7_click_pair(&pairs, buf, mask, rd, start + C7_CLICK_BYTES - 4, 11, id);
    assert(!memcmp(buf, original, sizeof(buf)) && pairs.pending == 1);
    c7_click_pair(&pairs, buf, mask, rd, wr, 220, id);
    assert(!memcmp(buf, original, sizeof(buf)) && !pairs.pending);
    buf[(start + 876) & mask] ^= 1;
    c7_click_arm(&pairs, rd, 1, 300);
    c7_click_pair(&pairs, buf, mask, rd, start + C7_CLICK_BYTES, 305, id);
    assert(pairs.pending == 1);
    buf[(start + 876) & mask] ^= 1;
    assert(!memcmp(buf, original, sizeof(buf)));

    /* A single successful piezo tick can consume exactly one duplicate,
     * including when both the ring and 32-bit counters wrap. */
    c7_click_arm(&pairs, rd, 1, 600);
    c7_click_pair(&pairs, buf, mask, rd, wr, 601, id);
    assert(!pairs.pending);
    for (uint32_t i = 0; i <= mask; i++) {
        bool hit = ((i - start) & mask) < C7_CLICK_BYTES;
        assert(buf[i] == (hit ? 0 : original[i]));
    }
    memcpy(buf, original, sizeof(buf));
    c7_click_arm(&pairs, rd, 2, 900);
    c7_click_pair(&pairs, buf, mask, start + 4, wr, 910, id);
    assert(pairs.pending == 1);
    assert(buf[start & mask] == 0x12 && !buf[(start + C7_CLICK_BYTES) & mask]);
}

int main(void)
{
    test_paired_click();
    assert(c7_pcm_rate(0, 48000) == 44100);
    assert(c7_pcm_rate(UINT32_MAX, 48000) == 44100);
    assert(c7_pcm_rate(272, 0) == 44117);
    assert(c7_pcm_rate(272, 48000) == 48000);
    assert(c7_pcm_rate(272, 44100) == 44100);
    assert(c7_pcm_rate(250, 44100) == 48000);
    for (unsigned width = 0; width <= 4; width++) {
        test_fifo(width);
    }
    puts("I2S PASS: 1000000 FIFO writes, wrap, overflow, mixed widths, paired clicks and clocks");
    return 0;
}