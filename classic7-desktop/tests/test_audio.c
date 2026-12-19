/* Generated AAC-LC and ALAC elements, no files or player. Test the SM1 block
 * and stateful filter as the shipping peripheral.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdint.h>
#include <stdio.h>
#include <assert.h>
#include <string.h>
#include <c7_dec.h>
static const uint8_t sce[] = {0x01, 0x18, 0x20, 0x07};
static const uint8_t cpe[] = {0x21, 0x10, 0x04, 0x60, 0x8c, 0x1c};
static void check(int in, int out, int channels)
{
    const uint8_t *data = channels == 1 ? sce : cpe;
    size_t len = channels == 1 ? sizeof(sce) : sizeof(cpe);
    int16_t pcm[2306];
    int total = 0;
    c7_aac_reset();
    for (int i = 0; i < 120; i++) {
        pcm[2304] = 1234;
        pcm[2305] = -1234;
        assert(c7_aac_channels(data, len) == channels);
        int bytes = c7_aac_decode(data, len, in, out, channels, pcm, 2304 * 2);
        assert(bytes > 0 && bytes <= 2304 * 2 && !(bytes % (2 * channels)));
        assert(pcm[2304] == 1234 && pcm[2305] == -1234);
        for (int j = 0; j < bytes / 2; j++) {
            assert(pcm[j] == 0);
        }
        total += bytes / (2 * channels);
    }
    int expected = (int)(120LL * 1024 * out / in);
    assert(total >= expected - 64 && total <= expected + 1);
    if (in == out) {
        assert(total == expected);
    }
}
/* Synthesize ALAC escape elements, MSB first. This covers the largest
 * legal packet, negative samples, a partial last frame and channel order
 * without a media fixture or a second codec linked into the device. */
static uint8_t raw[C7_ALAC_MAX_AU];
static unsigned bitpos;
static void bits(uint32_t v, unsigned k)
{
    while (k--) {
        assert(bitpos / 8 < sizeof(raw));
        raw[bitpos / 8] |= ((v >> k) & 1) << (7 - bitpos % 8);
        bitpos++;
    }
}

static int16_t expected(unsigned i)
{
    return (int16_t)((i * 2101 + 51) & 65535);
}

static void alac_case(unsigned hz, unsigned nch, unsigned depth, unsigned samples)
{
    C7AlacConfig cfg = {hz, nch, depth, 40, 10, 14};
    int16_t pcm[C7_ALAC_FRAMES * 2 + 2];
    unsigned count = samples * nch;
    size_t size = count * sizeof(*pcm);
    memset(raw, 0, sizeof(raw));
    bitpos = 0;
    bits(nch - 1, 3); /* SCE or CPE */
    bits(0, 16);
    bits(samples != C7_ALAC_FRAMES, 1);
    bits(0, 2);
    bits(1, 1); /* uncompressed */
    if (samples != C7_ALAC_FRAMES) {
        bits(samples, 32);
    }
    for (unsigned i = 0; i < count; i++) {
        bits((uint32_t)(uint16_t)expected(i) << (depth - 16), depth);
    }
    bits(7, 3);
    size_t len = (bitpos + 7) / 8;
    pcm[count] = 124;
    pcm[count + 1] = -352;
    assert(c7_alac_decode(raw, len, &cfg, pcm, size - 1) < 0);
    assert(c7_alac_decode(raw, len, &cfg, pcm, size) == (int)samples);
    for (unsigned i = 0; i < count; i++) {
        assert(pcm[i] == expected(i));
    }
    assert(pcm[count] == 124 && pcm[count + 1] == -352);
    assert(c7_alac_decode(raw, len / 2, &cfg, pcm, size) < 0);
    assert(c7_alac_decode(raw, len, &cfg, pcm, size) == (int)samples);
    assert(c7_alac_decode(raw, C7_ALAC_MAX_AU + 1, &cfg, pcm, size) < 0);
    assert(c7_alac_decode(NULL, len, &cfg, pcm, size) < 0);
    cfg.channels = 3;
    assert(c7_alac_decode(raw, len, &cfg, pcm, size) < 0);
    cfg.channels = nch;
    cfg.hz = 0;
    assert(c7_alac_decode(raw, len, &cfg, pcm, size) < 0);
}

int main(void)
{
    int16_t pcm[2304];
    const uint8_t leading[] = {0xc0, 0x00, 0x00}; /* FIL count 0, SCE */
    assert(c7_aac_channels(leading, sizeof(leading)) == 1);
    check(44100, 44100, 2);
    check(48000, 44117, 2);
    check(32000, 32000, 1);
    check(48000, 44117, 1);
    check(44100, 44100, 1);
    assert(c7_aac_decode(NULL, sizeof(cpe), 44100, 44100, 2, pcm, sizeof(pcm)) < 0);
    assert(c7_aac_decode(cpe, 0, 44100, 44100, 2, pcm, sizeof(pcm)) < 0);
    assert(c7_aac_decode(cpe, sizeof(cpe), 12345, 44100, 2, pcm, sizeof(pcm)) < 0);
    assert(c7_aac_decode(cpe, sizeof(cpe), 44100, 44100, 3, pcm, sizeof(pcm)) < 0);
    assert(c7_aac_decode(cpe, sizeof(cpe), 44100, 44100, 2, pcm, 100) < 0);
    c7_aac_reset();
    puts("AAC-LC: 600 mono/stereo blocks, output bounds, phase, reset, invalid inputs OK");
    alac_case(44100, 2, 16, 4096);
    alac_case(48000, 2, 16, 4096);
    alac_case(48000, 2, 16, 189);
    alac_case(44100, 1, 16, 4096);
    alac_case(44100, 2, 20, 405);
    alac_case(48000, 2, 24, 4096);
    alac_case(48000, 1, 24, 1);
    c7_alac_reset();
    puts("ALAC: rate changes, mono/stereo, 16/20/24 bits, tail, bounds and recovery OK");
    return 0;
}
