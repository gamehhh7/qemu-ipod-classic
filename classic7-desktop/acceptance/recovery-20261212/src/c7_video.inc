/* Planar 4:2:0 input (slot 5) of the S5L8702 display compositor. Like
 * the other layers it is scanned from guest memory, not directly from AVC.
 * Controller registers are the only inputs and UI layers stay above it.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
typedef struct C7DispPlane {
    hwaddr size;
    uint8_t *p;
} C7DispPlane;

static bool c7_plane_read(C7DispPlane *a, uint32_t addr, uint32_t stride,
                          unsigned width, unsigned height)
{
    hwaddr bytes;
    addr &= 0x7fffffff;
    if (!width || !height || width > stride || addr < 0x08000000 ||
        addr >= 0x0c000000) {
        return false;
    }
    bytes = (hwaddr)(height-1)*stride + width;
    if (bytes > 0x0c000000 - addr) {
        return false;
    }
    a->size = bytes;
    a->p = cpu_physical_memory_map(addr, &a->size, false);
    return a->p && a->size == bytes;
}

static inline unsigned c7_pix8(int v)
{
    return v <= 0 ? 0 : v >= 255 ? 255 : v;
}

static inline int c7_sample(const uint8_t *p, unsigned stride,
                            unsigned fx, unsigned fy, unsigned xlast, unsigned ylast)
{
    unsigned x = fx >> 12, y = fy >> 12;
    unsigned dx = (fx >> 4) & 255, dy = (fy >> 4) & 255;
    unsigned inc = x < xlast;
    p += y*stride + x;
    int a = (p[0] << 8) + (p[inc] - p[0]) * (int)dx;
    p += y < ylast ? stride : 0;
    int b = (p[0] << 8) + (p[inc] - p[0]) * (int)dx;
    return ((a << 8) + (b - a) * (int)dy + 32768) >> 16;
}

static bool c7_sample_video(IPodClassicDispState *s, uint16_t *fb,
                          unsigned width, unsigned height)
{
    uint32_t *r = s->reg;
    uint32_t mode = r[8/4];
    unsigned p = r[0x2c/4] & 65535, cp = r[0x2c/4] >> 16;
    unsigned sx = r[0x30/4] >> 16, sy = r[0x30/4] & 65535;
    unsigned ex = r[0x34/4] >> 16, ey = r[0x34/4] & 65535;
    unsigned step_x = r[0x4c/4] & 65535, step_y = r[0x4c/4] >> 16;
    unsigned dx = r[0x50/4] >> 16, dy = r[0x50/4] & 65535;
    unsigned dw = r[0x54/4] >> 16, dh = r[0x54/4] & 65535;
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
    if (!(mode & 0x80) || r[0x40/4] || !p || !cp || p > 4096 || cp > 2048 ||
        sx > ex || sy > ey || ex >= p || ey >= 2048 || !step_x || !step_y ||
        !dw || !dh || dx >= width || dy >= height) {
        return false;
    }
    if (!c7_plane_read(a, r[0x38/4], p, ex+1, ey+1) ||
        !c7_plane_read(a+1, r[0x3c/4], cp, (ex>>1)+1, (ey>>1)+1) ||
        !c7_plane_read(a+2, r[0x44/4], cp, (ex>>1)+1, (ey>>1)+1)) {
        goto out;
    }
    if (dw == width - 1 && !dx) {
        dw++;
    }
    dw = MIN(dw, width - dx);
    dh = MIN(dh, height - dy);
    if (!(mode & 0x100)) {
        memset(fb, 0, width*height*sizeof(*fb));
    }
    for (unsigned y = 0; y < dh; y++) {
        uint16_t *dst = fb + (y+dy)*width + dx;
        unsigned fy = MIN((sy << 12) + y*step_y, ey << 12);
        for (unsigned x = 0; x < dw; x++) {
            unsigned fx = MIN((sx << 12) + x*step_x, ex << 12);
            int l = c7_sample(a[0].p, p, fx, fy, ex, ey) - 16;
            int u = c7_sample(a[1].p, cp, fx>>1, fy>>1, ex>>1, ey>>1) - 128;
            int v = c7_sample(a[2].p, cp, fx>>1, fy>>1, ex>>1, ey>>1) - 128;
            int b = 298*l+128;
            dst[x] = disp_rgb565(c7_pix8((b + 409*v) >> 8),
                                 c7_pix8((b - 100*u - 208*v) >> 8),
                                 c7_pix8((b + 516*u) >> 8));
        }
    }
    drew = true;
out:
    for (unsigned i = 0; i < 3; i++) {
        if (a[i].p) {
            cpu_physical_memory_unmap(a[i].p, a[i].size, false, a[i].size);
        }
    }
    return drew;
}