/* DirectSound buffer arithmetic regression, with an in-memory DirectSound
 * ring and a simulated cursor. Does not open a sound device.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define QEMU_CLOCK_VIRTUAL_RT 0
#define MIN(a, b) ((a) < (b) ? (a) : (b))
enum { B10 = 441 * 4, LEAD = 20 * B10, RESERVE = 3 * B10, CAP = 40 * LEAD };
typedef uint32_t DWORD;
typedef void *LPVOID;
struct audio_pcm_info {
    int is_signed, is_float, swap_endianness, nchannels, bytes_per_frame, freq;
};
typedef struct HWVoiceOut {
    struct audio_pcm_info info;
    size_t pos_emul, size_emul;
} HWVoiceOut;
typedef struct DSoundVoiceOut {
    HWVoiceOut hw;
    void *dsound_buffer;
    bool first_time;
    DWORD window, observed_play;
    size_t lead_in;
    int64_t observed_time;
    void *s;
} DSoundVoiceOut;
static uint8_t ring[CAP];
static int64_t now, stall, advance;
static int64_t qemu_clock_get_ns(int unused)
{
    return now;
}
static size_t audio_ring_dist(size_t a, size_t b, size_t n)
{
    return (a + n - b) % n;
}
static int dsound_lock_out(void *buf, struct audio_pcm_info *info, DWORD at, DWORD bytes, LPVOID *p,
                           LPVOID *q, DWORD *n, DWORD *m, bool entire, void *dev)
{
    assert(buf == ring && at < CAP && bytes < CAP && at % 4 == 0 && bytes % 4 == 0);
    *n = MIN(CAP - at, bytes);
    *m = bytes - *n;
    *p = ring + at;
    *q = *m ? ring : NULL;
    return 0;
}
static int dsound_unlock_out(void *buf, void *p, void *q, DWORD n, DWORD m)
{
    return 0;
}
static void audio_pcm_info_clear_buf(struct audio_pcm_info *i, void *out, int frames)
{
    memset(out, 0, frames * i->bytes_per_frame);
}
void c7_audio_pause_ns(int64_t elapsed, int64_t played)
{
    stall = elapsed;
    advance = played;
}
#include <c7_dsound.inc>

static DSoundVoiceOut voice;
static int16_t sample(size_t position, unsigned c)
{
    int16_t z;
    memcpy(&z, ring + ((position + 2 * c) % CAP), 2);
    return z;
}
static size_t cursor(unsigned elapsed, unsigned consumed)
{
    now += (int64_t)elapsed * 10000000;
    unsigned play = (voice.observed_play + consumed * B10) % CAP;
    return c7_cursor_free(&voice, play, (play + RESERVE) % CAP);
}
static void reset(void)
{
    voice = (DSoundVoiceOut){.hw = {.info = {1, 0, 0, 2, 4, 44100}, .size_emul = CAP},
                             .window = LEAD,
                             .first_time = true,
                             .dsound_buffer = ring};
    now = 0;
    advance = 0;
    stall = 0;
    memset(ring, 0, sizeof(ring));
    assert(c7_dsound_window(&voice.hw) == LEAD);
    assert(cursor(0, 0) == LEAD - RESERVE && voice.hw.pos_emul == RESERVE);
}
static void push(size_t n)
{
    HWVoiceOut *h = &voice.hw;
    assert(n && n < LEAD && !(n % 4));
    const int16_t stereo[] = {24560, -16789};
    if (voice.lead_in) {
        size_t start = (h->pos_emul + CAP - voice.lead_in) % CAP;
        c7_guard_edge(&voice, start, voice.lead_in, stereo, true);
        voice.lead_in = 0;
    }
    for (size_t k = 0; k < n; k += 4) {
        memcpy(ring + (h->pos_emul + k) % CAP, stereo, 4);
    }
    h->pos_emul = (h->pos_emul + n) % CAP;
    c7_guard_edge(&voice, h->pos_emul, c7_guard_size(&voice), stereo, false);
}
static void steady(void)
{
    reset();
    push(LEAD - RESERVE);
    for (int i = 0; i < 4000; i++) {
        if (i >= 3) {
            for (size_t k = 0; k < B10; k += 4) {
                assert(sample(voice.observed_play + k, 0) == 24560);
                assert(sample(voice.observed_play + k, 1) == -16789);
            }
        }
        size_t n = cursor(1, 1);
        assert(n == B10 && !voice.lead_in);
        push(n);
        assert(cursor(0, 0) == 0);
        assert(sample(voice.observed_play + CAP - 4, 0) == 0);
    }
    assert(!stall);
}
static void recovery(unsigned elapsed)
{
    reset();
    push(LEAD - RESERVE);
    size_t g = c7_guard_size(&voice);
    assert(g == 440);
    for (size_t i = 0; i < g; i += 4) {
        assert(sample(LEAD + i, 0) < sample(LEAD + i - 4, 0));
        assert(sample(LEAD + i, 1) > sample(LEAD + i - 4, 1));
    }
    for (size_t i = LEAD + g; i < CAP; i += 4) {
        assert(!sample(i, 0) && !sample(i, 1));
    }
    size_t n = cursor(elapsed, elapsed);
    assert(stall == (int64_t)elapsed * 10000000);
    assert(advance == (int64_t)MIN(17u, elapsed) * 10000000);
    if (elapsed <= 17) {
        assert(!voice.lead_in && n == elapsed * B10);
    } else {
        if (voice.lead_in != g || n != LEAD - RESERVE - g) {
            fprintf(stderr, "delay=%u ms ahead=%zu room=%zu guard=%zu\n", elapsed * 10,
                    audio_ring_dist(voice.hw.pos_emul, voice.observed_play, CAP), n, voice.lead_in);
        }
        assert(voice.lead_in == g && n == LEAD - RESERVE - g);
        unsigned first = voice.hw.pos_emul;
        assert(first == (voice.observed_play + RESERVE + g) % CAP);
        push(n);
        for (size_t k = 4; k <= g; k += 4) {
            assert(sample(first + CAP - k, 0) < sample(first + CAP - k + 4, 0));
            assert(sample(first + CAP - k, 1) > sample(first + CAP - k + 4, 1));
        }
        assert(sample(first, 0) == 24560 && sample(first, 1) == -16789);
        assert(cursor(0, 0) == 0);
    }
}
int main(void)
{
    steady();
    for (unsigned k = 9; k <= 239; k++) {
        recovery(k);
    }
    recovery(240);
    recovery(247);
    recovery(480);
    recovery(785);
    recovery(798);
    recovery(799);
    recovery(800);
    recovery(807);
    recovery(1600);
    reset();
    push(LEAD - RESERVE);
    assert(cursor(81, 1) == B10 && advance == 10000000 && stall == 810000000);
    memset(ring, 0, sizeof(ring));
    int16_t wave[] = {32767, -32768};
    c7_guard_edge(&voice, CAP - 4, 440, wave, false);
    assert(sample(CAP - 4, 0) > sample(0, 0) && sample(0, 0) > sample(432, 0));
    assert(!sample(436, 0) && !sample(436, 1));
    voice.hw.info.nchannels = 1;
    assert(!c7_guard_size(&voice));
    puts("DirectSound PASS: 4000 writes, 240 stalled or delayed callbacks, frozen cursor, "
         "cross-wrap ramps");
    return 0;
}
