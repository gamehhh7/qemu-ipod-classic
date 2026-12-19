/* Planar 4:2:0 input (slot 5) of the S5L8702 display compositor. Like
 * the other layers it is scanned from guest memory, not directly from AVC.
 * Controller registers are the only inputs and UI layers stay above it.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
static inline unsigned c7_pix8(int v)
{
    return v <= 0 ? 0 : v >= 255 ? 255 : v;
}

static inline int c7_sample(const uint8_t *p, unsigned stride, unsigned fx, unsigned fy,
                            unsigned xlast, unsigned ylast)
{
    unsigned x = fx >> 12, y = fy >> 12;
    unsigned dx = (fx >> 4) & 255, dy = (fy >> 4) & 255;
    unsigned inc = x < xlast;
    p += y * stride + x;
    int a = (p[0] << 8) + (p[inc] - p[0]) * (int)dx;
    p += y < ylast ? stride : 0;
    int b = (p[0] << 8) + (p[inc] - p[0]) * (int)dx;
    return ((a << 8) + (b - a) * (int)dy + 32768) >> 16;
}

static inline uint16_t c7_yuv565(int luma, int cb, int cr)
{
    int b = 298 * (luma - 16) + 128;
    int u = cb - 128, v = cr - 128;
    return disp_rgb565(c7_pix8((b + 409 * v) >> 8),
                       c7_pix8((b - 100 * u - 208 * v) >> 8),
                       c7_pix8((b + 516 * u) >> 8));
}

/* At integer luma coordinates, chroma positions are integers or half-samples.
 * Replicate boundary samples exactly as in the fractional bilinear path. */
static inline unsigned c7_half_sample(const uint8_t *p, unsigned right, unsigned below)
{
    return (p[0] + p[right] + p[below] + p[below + right] + 2) >> 2;
}

static void c7_integer_row(uint16_t *dst, const C7DispPlane a[3], unsigned width,
                           unsigned y, unsigned sx, unsigned step, unsigned ex, unsigned ey,
                           unsigned p, unsigned cp)
{
    const uint8_t *luma = a[0].p + y * p;
    const uint8_t *u = a[1].p + (y >> 1) * cp;
    const uint8_t *v = a[2].p + (y >> 1) * cp;
    /* Aligned 2:1 downscales address existing Y, U and V samples directly. */
    if (step == 2 && !((sx | y) & 1) && width && sx + (width - 1) * 2 <= ex) {
        for (unsigned x = 0; x < width; ++x) {
            unsigned cx = (sx >> 1) + x;
            dst[x] = c7_yuv565(luma[sx + x * 2], u[cx], v[cx]);
        }
        return;
    }
    unsigned below = (y & 1) && y < ey ? cp : 0;
    unsigned x = 0;
    if (step == 1 && !(sx & 1) && sx < ex) {
        /* Each luma pair shares one chroma column. Keep the vertical
         * sums unrounded until horizontal interpolation is complete. The
         * edge and any clamped pixels use the ordinary sampler below. */
        unsigned pairs = MIN(width / 2, (ex - sx) / 2);
        for (unsigned i = 0; i < pairs; ++i) {
            unsigned col = (sx >> 1) + i;
            unsigned u0 = u[col] + u[col + below], v0 = v[col] + v[col + below];
            unsigned u1 = u[col + 1] + u[col + 1 + below];
            unsigned v1 = v[col + 1] + v[col + 1 + below];
            dst[2 * i] = c7_yuv565(luma[sx + 2 * i], (u0 + 1) >> 1, (v0 + 1) >> 1);
            dst[2 * i + 1] = c7_yuv565(luma[sx + 2 * i + 1], (u0 + u1 + 2) >> 2,
                                       (v0 + v1 + 2) >> 2);
        }
        x = 2 * pairs;
    }
    for (; x < width; ++x) {
        unsigned ix = MIN(sx + x * step, ex);
        unsigned cx = ix >> 1;
        unsigned right = (ix & 1) && ix < ex;
        dst[x] = c7_yuv565(luma[ix], c7_half_sample(u + cx, right, below),
                            c7_half_sample(v + cx, right, below));
    }
}

static bool c7_sample_video(IPodClassicDispState *s, uint16_t *fb, unsigned width, unsigned height)
{
    uint32_t *r = s->reg;
    uint32_t mode = r[8 / 4];
    unsigned p = r[0x2c / 4] & 65535, cp = r[0x2c / 4] >> 16;
    unsigned sx = r[0x30 / 4] >> 16, sy = r[0x30 / 4] & 65535;
    unsigned ex = r[0x34 / 4] >> 16, ey = r[0x34 / 4] & 65535;
    unsigned step_x = r[0x4c / 4] & 65535, step_y = r[0x4c / 4] >> 16;
    unsigned dx = r[0x50 / 4] >> 16, dy = r[0x50 / 4] & 65535;
    unsigned dw = r[0x54 / 4] >> 16, dh = r[0x54 / 4] & 65535;
    C7DispPlane a[3] = {0};
    bool drew = false;
    /* The exact-fit path writes the exclusive window end, e.g. 320,240
     * at unity and 640,480 at 2:1. Cropped scaling uses a last-source
     * coordinate. Normalize before checking the Y and chroma DMA spans. */
    if (dw && step_x && ex > sx && (ex - sx) * 4096u == dw * step_x) {
        ex--;
    }
    if (dh && step_y && ey > sy && (ey - sy) * 4096u == dh * step_y) {
        ey--;
    }
    if (!(mode & 0x80) || r[0x40 / 4] || !p || !cp || p > 4096 || cp > 2048 || sx > ex || sy > ey ||
        ex >= p || ey >= 2048 || !step_x || !step_y || !dw || !dh || dx >= width || dy >= height) {
        return false;
    }
    if (!c7_plane_read(a, r[0x38 / 4], p, ex + 1, ey + 1) ||
        !c7_plane_read(a + 1, r[0x3c / 4], cp, (ex >> 1) + 1, (ey >> 1) + 1) ||
        !c7_plane_read(a + 2, r[0x44 / 4], cp, (ex >> 1) + 1, (ey >> 1) + 1)) {
        goto out;
    }
    if (dw == width - 1 && !dx) {
        dw++;
    }
    dw = MIN(dw, width - dx);
    dh = MIN(dh, height - dy);
    if (!(mode & 0x100) && (dw != width || dh != height)) {
        memset(fb, 0, width * height * sizeof(*fb));
    }
    for (unsigned y = 0; y < dh; y++) {
        uint16_t *dst = fb + (y + dy) * width + dx;
        unsigned fy = MIN((sy << 12) + y * step_y, ey << 12);
        if (!((step_x | step_y) & 4095)) {
            c7_integer_row(dst, a, dw, fy >> 12, sx, step_x >> 12, ex, ey, p, cp);
            continue;
        }
        for (unsigned x = 0; x < dw; x++) {
            unsigned fx = MIN((sx << 12) + x * step_x, ex << 12);
            int l = c7_sample(a[0].p, p, fx, fy, ex, ey);
            int u = c7_sample(a[1].p, cp, fx >> 1, fy >> 1, ex >> 1, ey >> 1);
            int v = c7_sample(a[2].p, cp, fx >> 1, fy >> 1, ex >> 1, ey >> 1);
            dst[x] = c7_yuv565(l, u, v);
        }
    }
    drew = true;
out:
    for (unsigned i = 0; i < 3; i++) {
        c7_plane_release(&a[i]);
    }
    return drew;
}
