/* Regression of the actual SM1 request walker and slot publication code.
 * Deterministic PCM isolates the protocol from compression: each request
 * has a unique block ID. The reader follows the ARM driver's offsets.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <inttypes.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <assert.h>
#include <string.h>
#include <c7_dec.h>
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#define QEMU_CLOCK_VIRTUAL 0
#define S5L8702_I2S_MCLK_HZ 12000000u
#define MINIMP3_MAX_SAMPLES_PER_FRAME 2304
#define le16_to_cpu(v) (v)
#define cpu_to_le16(v) (v)
typedef int16_t mp3d_sample_t;
typedef struct {
    int active;
} mp3dec_t;
typedef struct {
    int layer, hz, channels, frame_bytes, frame_offset;
} mp3dec_frame_info_t;
typedef struct {
    int64_t when;
} QEMUTimer;
typedef struct {
    unsigned clkdiv;
} I2S;
typedef struct {
    bool frame_pending;
    I2S *i2s;
} IPodClassicSM1State;
static bool sm1_mp3_reservoir_deficit, sm1_mp3_reservoir_saved;
static int sm1_mp3_need, sm1_mp3_pre, sm1_mp3_post;
static unsigned idx, token, copies;
static bool cyclic;
static uint8_t mem[0x8000];
static QEMUTimer done;
static void timer_del(QEMUTimer *q)
{
    q->when = 0;
}
static void timer_mod(QEMUTimer *q, int64_t when)
{
    q->when = when;
}
static int64_t qemu_clock_get_ns(int unused)
{
    return 9000;
}
static bool sm1_engine_verbose_frame(uint64_t unused)
{
    return false;
}
static unsigned mode, resets, mp3starts, rate = 44100, payload = 4;
static int output_frames = 4096;
/* ALAC replaces the starts of the two banks, but its shorter program
 * can leave both AAC signatures intact. */
static uint32_t sm1_exec_fnv1a(uint64_t addr, unsigned size)
{
    if (mode == 1 && size == 512) {
        if (addr == 0x22020000) {
            return 0x52757316;
        }
        if (addr == 0x22024000) {
            return 0xd13b6f13;
        }
    }
    if (mode && size == 64) {
        if (addr == 0x22020c00) {
            return 0x9ba04eb8;
        }
        if (addr == 0x22024c00) {
            return 0x02f2bdbd;
        }
    }
    return 0;
}
static uint32_t sm1_exec_ld(uint64_t addr)
{
    switch (addr) {
    case 0x2201072c:
        return rate;
    case 0x08a0ec70:
        return idx;
    case 0x08a0ec68:
        return 0x22038000;
    case 0x08000000:
        return 0x08000021;
    case 0x08000004:
        return 4 << 16;
    case 0x08000008:
        return 0x08000040;
    case 0x08000020:
        return cyclic ? 0x08000001 : 1;
    case 0x08000024:
        return payload << 16;
    case 0x08000028:
        return 0x88000080;
    default:
        abort();
    }
}
/* Keep the fake memory bus as a checked I/O boundary, like QEMU. */
static __attribute__((noinline)) uint8_t *map(uint64_t addr, size_t size)
{
    uint64_t off = addr - 0x22038000u;
    assert(size <= sizeof(mem) && off <= sizeof(mem) - size);
    return &mem[off];
}
static void cpu_physical_memory_write(uint64_t addr, const void *src, size_t n)
{
    memcpy(map(addr, n), src, n);
}
static void cpu_physical_memory_read(uint64_t addr, void *dst, size_t n)
{
    assert(addr != 0x08000040); /* control data must never be copied */
    if (addr == 0x08000080) {
        copies++;
        assert(n == payload);
        if (mode) {
            memset(dst, 0x20, n);
        } else {
            memcpy(dst, &token, n);
        }
        return;
    }
    memcpy(dst, map(addr, n), n);
}
static void mp3dec_init(mp3dec_t *d)
{
    d->active = 1;
    mp3starts++;
}
static int mp3dec_decode_frame(mp3dec_t *d, const uint8_t *data, int n, int16_t *pcm,
                               mp3dec_frame_info_t *info)
{
    unsigned v = 0;
    assert(d->active && n == 4);
    memcpy(&v, data, n);
    assert(v == token);
    info->layer = 3;
    info->channels = 2;
    info->hz = rate;
    info->frame_bytes = n;
    for (int k = 0; k < 2304; k++) {
        pcm[k] = (int16_t)(v + k);
    }
    return 1152;
}
void c7_aac_reset(void)
{
    resets++;
}
void c7_alac_reset(void) {}
int c7_alac_decode(const uint8_t *p, size_t n, const C7AlacConfig *cfg, int16_t *pcm, size_t len)
{
    assert(mode == 1 && n == 16388 && cfg->channels == 2 && cfg->hz == rate);
    assert(cfg->multiplier == 40 && cfg->initial == 10 && cfg->limit == 14 && cfg->bits == 16);
    assert(len == 16384);
    if (output_frames <= 4096) {
        for (int i = 0; i < 2 * output_frames; i++) {
            pcm[i] = (int16_t)(token + i);
        }
    }
    return output_frames;
}
int c7_aac_channels(const uint8_t *p, size_t n)
{
    assert(mode == 2);
    return 2;
}
int c7_aac_decode(const uint8_t *p, size_t n, int hz, int target, int channels, int16_t *pcm,
                  size_t len)
{
    assert(mode == 2 && len == 4608 && hz == 48000 && target == 44117);
    memset(pcm, 0, 940 * 4);
    return 940 * 4;
}
#include "c7_sm1_frame.inc"
int main(void)
{
    uint8_t output[8];
    cyclic = true;
    assert(!sm1_read_packet(0x08000001, output, sizeof(output)));
    assert(!copies);
    cyclic = false;
    assert(sm1_read_packet(0x08000001, output, sizeof(output)) == 4);
    assert(copies == 1);
    assert(!sm1_read_packet(0x08000001, output, 3));
    assert(copies == 1);

    I2S i2s = {272};
    IPodClassicSM1State s = {.i2s = &i2s};
    engine_done_timer = &done;
    memset(mem + 0x100 + 2 * 4608, 0x5c, 128);
    for (token = 1; token <= 4096; token++) {
        int before = idx ^ 1;
        uint8_t other[4608];
        memcpy(other, mem + 0x100 + before * 4608, 4608);
        done.when = 0;
        sm1_engine_frame(&s, 0x08000001);
        assert(done.when == 9000);
        assert(sm1_engine_r16(0x2203ff2a) == 0);
        assert(sm1_engine_r16(0x22038002) == 2);
        unsigned pitch = sm1_engine_r16(0x22038004);
        assert(pitch == 2304);
        assert(sm1_engine_r16(0x2203800a + 4 * idx) == 1);
        assert(sm1_engine_r16(0x2203800c + 4 * idx) == 2304);
        for (unsigned k = 0; k < 2304; k++) {
            assert(sm1_engine_r16(0x22038100 + 2 * (idx * pitch + k)) == token + k);
        }
        assert(!memcmp(other, mem + 0x100 + before * 4608, 4608));
        sm1_engine_w16(0x2203800a + 4 * idx, 0);
        idx ^= 1;
        sm1_engine_desc_update(&s);
        assert(sm1_engine_r16(0x2203ff2a) == 2);
    }
    for (int i = 0; i < 128; i++) {
        assert(mem[0x100 + 2 * 4608 + i] == 0x5c);
    }
    puts("SM1: 4096 alternating PCM blocks, exact stride, status, owner and adjacent guard OK");
    /* 44.1 -> 48 -> lossless -> AAC -> lossless -> MP3. */
    rate = 48000;
    sm1_stream_reset();
    sm1_engine_frame(&s, 0x08000001);
    assert(c7_sm1_clock == 48000 && mp3starts == 2);
    sm1_engine_w16(0x2203800a, 0);

    mode = 1;
    payload = 16388;
    sm1_engine_w16(0x2203ff04, 16);
    sm1_engine_w16(0x2203ff06, 40);
    sm1_engine_w16(0x2203ff08, 14);
    sm1_engine_w16(0x2203ff0a, 10);
    memset(mem + 0x4100, 0x96, 1024);
    for (unsigned k = 0; k < 4; k++) {
        rate = (k & 1) ? 44100 : 48000;
        output_frames = k == 3 ? 189 : 4096;
        done.when = 0;
        sm1_engine_frame(&s, 0x08000001);
        assert(done.when == 9000 && c7_sm1_clock == rate);
        assert(sm1_engine_r16(0x2203ff2a) == 0);
        assert(sm1_engine_r16(0x2203ff2c) == 8192);
        assert(sm1_engine_r16(0x22038002) == 1);
        assert(sm1_engine_r16(0x22038004) == 8192);
        assert(sm1_engine_r16(0x2203800a) == 1);
        assert(sm1_engine_r16(0x2203800c) == 2 * output_frames);
        for (int j = 0; j < 2 * output_frames; j++) {
            assert(sm1_engine_r16(0x22038100 + j * 2) == j + token);
        }
        for (unsigned j = 0; j < 1024; j++) {
            assert(mem[0x4100 + j] == 0x96);
        }
        sm1_engine_w16(0x2203800a, 0);
        sm1_engine_desc_update(&s);
        assert(sm1_engine_r16(0x2203ff2a) == 2);
        token++;
    }
    /* Rejected payload, oversized final record, impossible decoder length.
     * Complete the mailbox, without publishing a partial/old slot. */
    for (int k = 0; k < 3; k++) {
        done.when = 0;
        output_frames = k == 0 ? -1 : k == 1 ? 4096 : 4097;
        payload = k == 1 ? C7_ALAC_MAX_AU + 1 : 16388;
        sm1_engine_frame(&s, 0x08000001);
        assert(done.when == 9000 && sm1_engine_r16(0x2203ff2a) == 2);
        assert(!sm1_engine_r16(0x2203800a));
        assert(sm1_engine_r16(0x22038100) == token - 1);
    }
    mode = 2;
    payload = 4;
    sm1_engine_w16(0x2203ff06, 3);
    sm1_engine_frame(&s, 0x08000001);
    assert(!c7_sm1_clock && sm1_engine_r16(0x22038004) == 2304);
    assert(sm1_engine_r16(0x22038002) == 2 && sm1_engine_r16(0x2203800c) == 1880);
    sm1_engine_w16(0x2203800a, 0);
    sm1_engine_w16(0x2203ff06, 40);
    mode = 1;
    payload = 16388;
    output_frames = 4096;
    sm1_engine_frame(&s, 0x08000001);
    assert(sm1_engine_r16(0x2203800c) == 8192 && c7_sm1_clock == 44100);
    sm1_engine_w16(0x2203800a, 0);
    mode = 0;
    payload = 4;
    sm1_engine_frame(&s, 0x08000001);
    assert(c7_sm1_clock == 44100 && mp3starts == 3 && resets >= 5);
    assert(sm1_engine_r16(0x22038004) == 2304);
    assert(sm1_engine_r16(0x22038002) == 2 && sm1_engine_r16(0x2203800c) == 2304);
    puts("SM1: MP3, ALAC and AAC transitions, clocks, 16 KiB guard and rejection OK");
    return 0;
}
