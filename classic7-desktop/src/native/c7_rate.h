/* S5L8702 audio clock selection. SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef C7_RATE_H
#define C7_RATE_H

static inline uint32_t c7_pcm_rate(uint32_t divider, uint32_t decoded)
{
    /* revB firmware shares this divider across the 44.1 and 48 kHz families. */
    if (divider == 272 && decoded) {
        return decoded;
    }
    /* Unprogrammed or invalid divider. Never pass zero to the DMA scheduler. */
    if (!divider || divider > S5L8702_I2S_MCLK_HZ) {
        return 44100;
    }
    return S5L8702_I2S_MCLK_HZ / divider;
}
#endif