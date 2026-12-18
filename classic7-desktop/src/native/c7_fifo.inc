/* One little-endian stereo frame is the smallest published unit.
 * Both indices wrap modulo 2^32. The ring capacity is a power of two and
 * the write index is always frame-aligned, so a frame cannot straddle it.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
_Static_assert(sizeof(i2s_live.buf) >= 4 && !(sizeof(i2s_live.buf) & (sizeof(i2s_live.buf) - 1)),
               "invalid PCM ring capacity");

static uint32_t i2s_live_used(void)
{
    return i2s_live.wr - i2s_live.rd;
}

static inline void i2s_push_frame(uint32_t frame)
{
    c7_audio_input_bytes += 4;
    if (i2s_live_used() > sizeof(i2s_live.buf) - 4) {
        c7_audio_overflow_bytes += 4;
        return;
    }
    uint32_t offset = i2s_live.wr & I2S_LIVE_MASK;
    uint32_t le = cpu_to_le32(frame);
    memcpy(i2s_live.buf + offset, &le, sizeof(le));
    i2s_live.heard_pcm |= frame != 0;
    i2s_live.wr += 4;
}

static void i2s_live_enqueue(uint32_t value, unsigned size)
{
    /* PL080 normally writes consecutive halfwords. Keep other access
     * widths byte-exact even after a partial 8-bit or 24-bit write. */
    if (size == 2 && !(i2s_live.partial_bytes & 1)) {
        if (!i2s_live.partial_bytes) {
            i2s_live.partial_frame = (uint16_t)value;
            i2s_live.partial_bytes = 2;
        } else {
            i2s_push_frame(i2s_live.partial_frame | (value << 16));
            i2s_live.partial_frame = 0;
            i2s_live.partial_bytes = 0;
        }
        return;
    }
    if (size == 4 && !i2s_live.partial_bytes) {
        i2s_push_frame(value);
        return;
    }
    for (unsigned i = 0; i < size; i++) {
        i2s_live.partial_frame |= ((value >> (8 * i)) & 0xffu) << (8 * i2s_live.partial_bytes++);
        if (i2s_live.partial_bytes == 4) {
            i2s_push_frame(i2s_live.partial_frame);
            i2s_live.partial_frame = 0;
            i2s_live.partial_bytes = 0;
        }
    }
}