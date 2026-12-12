/*
 * Keep the usual amount of PCM ahead of the DAC, followed by silence.
 * A normal DirectSound circular buffer repeats old content if the host
 * deschedules the I/O thread for a full lap. Keep a longer physical ring
 * without making it a longer playback queue. Erase only consumed samples.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
void c7_audio_pause_ns(int64_t elapsed, int64_t played);
size_t c7_dsound_window(HWVoiceOut *hw);
size_t c7_dsound_window(HWVoiceOut *hw)
{
    DSoundVoiceOut *ds = (DSoundVoiceOut *)hw;
    return ds->window ? ds->window : hw->size_emul;
}

static void c7_clear_consumed(DSoundVoiceOut *ds, size_t start, size_t count)
{
    LPVOID p1 = NULL, p2 = NULL;
    DWORD n1 = 0, n2 = 0;
    struct audio_pcm_info *info = &ds->hw.info;
    if (!count || dsound_lock_out(ds->dsound_buffer, info, start, count, &p1,
                                   &p2, &n1, &n2, false, ds->s)) {
        return;
    }
    if (p1 && n1) {
        audio_pcm_info_clear_buf(info, p1, n1 / info->bytes_per_frame);
    }
    if (p2 && n2) {
        audio_pcm_info_clear_buf(info, p2, n2 / info->bytes_per_frame);
    }
    dsound_unlock_out(ds->dsound_buffer, p1, p2, n1, n2);
}

#include "c7_tail.inc"

static size_t c7_cursor_free(DSoundVoiceOut *ds, DWORD play, DWORD safe)
{
    HWVoiceOut *hw = &ds->hw;
    size_t size = hw->size_emul;
    size_t sec = hw->info.freq * hw->info.bytes_per_frame;
    int64_t lap_ns = (int64_t)size * INT64_C(1000000000) / (int64_t)sec;
    size_t ahead = audio_ring_dist(hw->pos_emul, play, size);
    size_t reserve = audio_ring_dist(safe, play, size);
    size_t moved = audio_ring_dist(play, ds->observed_play, size);
    size_t prior = audio_ring_dist(hw->pos_emul, ds->observed_play, size);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL_RT);
    int64_t elapsed = now - ds->observed_time;
    if (ds->first_time) {
        ds->first_time = false;
        ds->lead_in = 0;
        hw->pos_emul = safe;
        ahead = reserve;
    } else {
        if (elapsed > 80000000) {
            /* A stopped sound device and a stalled VM do not necessarily
             * spend the same amount of time. Use the hardware play cursor
             * to account for real consumption, capped by PCM available. */
            int64_t valid = prior > reserve ? prior - reserve : 0;
            int64_t advanced = elapsed >= lap_ns ?
                               valid : MIN(valid, (int64_t)moved);
            c7_audio_pause_ns(elapsed, advanced * INT64_C(1000000000) / sec);
        }
        size_t clear = elapsed >= lap_ns ? size - reserve :
                       MIN(moved, size - reserve);
        if (clear) {
            c7_clear_consumed(ds, (play + size - clear) % size, clear);
        }
        /* Do not write into the driver's locked span or mistake a lapped
         * play cursor for a large queue of ready samples. */
        if (ahead < reserve || moved > prior || elapsed >= lap_ns) {
            size_t ramp = c7_guard_size(ds);
            /* If some data has already been requested on this poll,
             * the earliest writable frame may have advanced too. */
            ds->lead_in = reserve + ramp < ds->window ? ramp : 0;
            hw->pos_emul = (safe + ds->lead_in) % size;
            ahead = reserve + ds->lead_in;
        }
    }
    ds->observed_play = play;
    ds->observed_time = now;
    return ahead < ds->window ? ds->window - ahead : 0;
}
