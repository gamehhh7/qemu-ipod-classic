/* RGB565 and straight-alpha BGRA scanout for the Classic LCD.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
static inline void c7_layer_run(uint16_t *dst, const uint8_t *src, unsigned pixels,
                                unsigned bytes_per_pixel, bool alpha)
{
    if (bytes_per_pixel == 2) {
#if G_BYTE_ORDER == G_LITTLE_ENDIAN
        memcpy(dst, src, pixels * sizeof(*dst));
#else
        for (unsigned x = 0; x < pixels; ++x) {
            dst[x] = src[2 * x] | (src[2 * x + 1] << 8);
        }
#endif
        return;
    }
    if (!alpha) {
        for (unsigned x = 0; x < pixels; ++x, src += 4) {
            dst[x] = disp_rgb565(src[2], src[1], src[0]);
        }
        return;
    }
    for (unsigned x = 0; x < pixels; ++x, src += 4) {
        unsigned a = src[3];
        uint16_t d = dst[x];
        unsigned dr = (d >> 8) & 0xf8;
        unsigned dg = (d >> 3) & 0xfc;
        unsigned db = (d << 3) & 0xf8;
        dst[x] = disp_rgb565((src[2] * a + dr * (255 - a)) / 255,
                             (src[1] * a + dg * (255 - a)) / 255,
                             (src[0] * a + db * (255 - a)) / 255);
    }
}

static void c7_layer_row(uint16_t *dst, const uint8_t *src, unsigned pixels,
                         unsigned bytes_per_pixel, bool alpha)
{
    if (!alpha || bytes_per_pixel != 4) {
        c7_layer_run(dst, src, pixels, bytes_per_pixel, false);
        return;
    }
    /* Skip transparent stretches of the UI; fully opaque tiles need only
     * conversion. Mixed tiles and clipped tails retain exact /255 blending. */
    enum { TILE = 32 };
    while (pixels >= TILE) {
        unsigned any = 0, all = 255;
        for (unsigned i = 3; i < TILE * 4; i += 4) {
            any |= src[i];
            all &= src[i];
        }
        if (any) {
            c7_layer_run(dst, src, TILE, 4, all != 255);
        }
        dst += TILE;
        src += TILE * 4;
        pixels -= TILE;
    }
    if (pixels) {
        c7_layer_run(dst, src, pixels, 4, true);
    }
}

/* Map only the complete visible SDRAM span and never keep it across scanouts.
 * Non-contiguous RAM and other addresses retain the row-based bus fallback. */
static bool c7_mapped_layer(uint16_t *dst, unsigned pitch, uint32_t addr,
                            unsigned stride, unsigned w, unsigned h, unsigned bpp, bool alpha)
{
    C7DispPlane plane = {0};
    if (!c7_plane_read(&plane, addr, stride, w * bpp, h)) {
        return false;
    }
#if G_BYTE_ORDER == G_LITTLE_ENDIAN
    if (bpp == 2 && pitch == w && stride == w * 2) {
        memcpy(dst, plane.p, plane.size);
        c7_plane_release(&plane);
        return true;
    }
#endif
    for (unsigned y = 0; y < h; ++y) {
        c7_layer_row(dst + y * pitch, plane.p + y * stride, w, bpp, alpha);
    }
    c7_plane_release(&plane);
    return true;
}
