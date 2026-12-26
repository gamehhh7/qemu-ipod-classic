/*
 * Reconcile the two outputs of the Classic 7 clicker on one PC speaker.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef CLASSIC7_CLICK_H
#define CLASSIC7_CLICK_H

#include <stdint.h>
#include <string.h>

#define C7_CLICK_BYTES (624u * 4u)
#define C7_CLICK_ID UINT64_C(0xf4964db19d7660e9)

/* The desktop has a single I2S transmitter. Both the WinMM pump and the
 * I2S mixer callback execute under the QEMU lock. */
void c7_i2s_tick_submitted(unsigned count);

typedef struct C7ClickPair {
    uint32_t scan;
    unsigned pending;
    int64_t expires_ms;
} C7ClickPair;

static inline void c7_click_arm(C7ClickPair *p, uint32_t rd, unsigned count, int64_t now_ms)
{
    if (!p->pending || now_ms >= p->expires_ms) {
        p->scan = rd;
        p->pending = 0;
    }
    p->pending += count;
    if (p->pending > 16) {
        p->pending = 16;
    }
    p->expires_ms = now_ms + 200;
}

/* FNV-1a over the complete isolated little-endian stereo effect. Any
 * different waveform, including a click mixed with music, passes through. */
static inline uint64_t c7_click_id(const uint8_t *buf, uint32_t mask, uint32_t start)
{
    uint64_t h = UINT64_C(14695981039346656037);
    for (uint32_t i = 0; i < C7_CLICK_BYTES; i++) {
        h = (h ^ buf[(start + i) & mask]) * UINT64_C(1099511628211);
    }
    return h;
}

/* Only touch host presentation samples, after raw FIFO logging and
 * before AUD_write. Do not remove time, defer playback or gate the stream.
 * rd, wr and scan are aligned free-running byte counters modulo 2^32. */
static inline void c7_click_pair(C7ClickPair *p, uint8_t *buf, uint32_t mask,
                                 uint32_t rd, uint32_t wr, int64_t now_ms, uint64_t id)
{
    if (now_ms >= p->expires_ms) {
        p->pending = 0;
        return;
    }
    if (wr - p->scan > wr - rd) {
        p->scan = rd;
    }
    while (p->pending && wr - p->scan >= C7_CLICK_BYTES) {
        uint32_t pos = p->scan & mask;
        /* Cheap first-frame rejection avoids hashing the entire queue. */
        if (buf[pos] != 0x12 || buf[pos + 1] != 0x01 ||
            buf[pos + 2] != 0x12 || buf[pos + 3] != 0x01 ||
            c7_click_id(buf, mask, p->scan) != id) {
            p->scan += 4;
            continue;
        }
        uint32_t n = mask + 1 - pos;
        if (n > C7_CLICK_BYTES) {
            n = C7_CLICK_BYTES;
        }
        memset(buf + pos, 0, n);
        memset(buf, 0, C7_CLICK_BYTES - n);
        p->scan += C7_CLICK_BYTES;
        p->pending--;
    }
}

#endif
