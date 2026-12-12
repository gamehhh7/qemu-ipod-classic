/*
 * Only the unused DirectSound guard area is shaped. Ordinary playback
 * overwrites the short tail with real samples before the DAC reaches it.
 * After a true underrun, leave a short lead-in before the next real sample.
 * No guest sample or data in the mixer's queue is changed or discarded.
 */
static size_t c7_guard_size(DSoundVoiceOut *ds)
{
    const struct audio_pcm_info *i = &ds->hw.info;
    if (!ds->window || !i->is_signed || i->is_float || i->swap_endianness ||
        i->nchannels != 2 || i->bytes_per_frame != 4) {
        return 0;
    }
    return (i->freq / 400) * 4;   /* about 2.5 ms at the negotiated rate */
}

static void c7_guard_edge(DSoundVoiceOut *ds, size_t at, size_t bytes,
                          const int16_t stereo[2], bool into_pcm)
{
    LPVOID part[2] = { NULL, NULL };
    DWORD n[2] = { 0, 0 };
    int frames = bytes / 4;
    int step = 0;
    if (!bytes || dsound_lock_out(ds->dsound_buffer, &ds->hw.info,
                                  at, bytes, &part[0], &part[1],
                                  &n[0], &n[1], false, ds->s)) {
        return;
    }
    for (int k = 0; k < 2; k++) {
        int16_t *out = part[k];
        for (DWORD j = 0; out && j < n[k] / 4; j++, step++) {
            int factor = into_pcm ? step + 1 : frames - step;
            *out++ = stereo[0] * factor / (frames + 1);
            *out++ = stereo[1] * factor / (frames + 1);
        }
    }
    dsound_unlock_out(ds->dsound_buffer, part[0], part[1], n[0], n[1]);
}