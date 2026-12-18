/* Bounded read-only Classic SDRAM mapping, including its uncached alias.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
typedef struct C7DispPlane {
    hwaddr size;
    uint8_t *p;
} C7DispPlane;

static void c7_plane_release(C7DispPlane *a)
{
    if (a->p) {
        cpu_physical_memory_unmap(a->p, a->size, false, a->size);
        a->p = NULL;
    }
}

static bool c7_plane_read(C7DispPlane *a, uint32_t addr, uint32_t stride, unsigned width,
                          unsigned height)
{
    hwaddr bytes;
    addr &= 0x7fffffff;
    if (!width || !height || width > stride || addr < 0x08000000 || addr >= 0x0c000000) {
        return false;
    }
    bytes = (hwaddr)(height - 1) * stride + width;
    if (bytes > 0x0c000000 - addr) {
        return false;
    }
    a->size = bytes;
    a->p = cpu_physical_memory_map(addr, &a->size, false);
    if (!a->p || a->size != bytes) {
        c7_plane_release(a);
        return false;
    }
    return true;
}
