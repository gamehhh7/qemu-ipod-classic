/*
 * Panel scan timing. The retail display driver at 081447fc obtains the TE
 * pin and active edge from 083602c0 (55, rising), then registers 080cc210.
 * Route the same electrical signal into PDAT and the edge controller, as
 * for other external GPIO devices. Only guest configuration of the EIC
 * and VIC can turn it into a CPU interrupt. Timing is an approximation.
 */
typedef struct C7Panel {
    IPodClassicMachineState *board;
    qemu_irq gpio, eic;
    QEMUTimer *scan;
    int64_t edge;
    bool high;
    unsigned count;
} C7Panel;

static void c7_panel_set(C7Panel *s, bool high)
{
    s->high = high;
    qemu_set_irq(s->gpio, high);
    qemu_set_irq(s->eic, high);
}

void c7_video_scan(IPodClassicDispState *s);
static void c7_panel_scan(void *opaque)
{
    C7Panel *s = opaque;
    IPodClassicLCDState *lcd = s->board->lcd;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    const int64_t period = 1000000000LL / 60;
    const int64_t vblank = 600000;
    bool running = !s->board->warm_standby && lcd->display_on && lcd->fr_geom &&
                   (lcd->con_reg & 0x80000000) && !c7_peripheral_gated(1);
    if (!running) {
        if (s->high) {
            c7_panel_set(s, false);
        }
        s->edge = now + period;
    } else if (s->high) {
        c7_panel_set(s, false);
        s->edge += period;
        if (s->edge <= now) {
            s->edge = now + period;
        }
    } else {
        c7_video_scan(s->board->disp);
        c7_panel_set(s, true);
        if (++s->count <= 3 && getenv("C7TRACEAV")) {
            fprintf(stderr, "PANELSCAN n=%u vns=%" PRId64 " ctl=%08x\n", s->count, now,
                    lcd->con_reg);
        }
    }
    timer_mod(s->scan, s->high ? now + vblank : s->edge);
}
static void c7_panel_reset(void *opaque)
{
    C7Panel *s = opaque;
    c7_panel_set(s, false);
    s->edge = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000000LL / 60;
    timer_mod(s->scan, s->edge);
}
static void c7_panel_init(IPodClassicMachineState *board, DeviceState *gpio, DeviceState *eic)
{
    C7Panel *s = g_new0(C7Panel, 1);
    s->board = board;
    s->gpio = qdev_get_gpio_in_named(gpio, "pin", 55);
    s->eic = qdev_get_gpio_in_named(eic, "gpio", 55);
    s->scan = timer_new_ns(QEMU_CLOCK_VIRTUAL, c7_panel_scan, s);
    qemu_register_reset(c7_panel_reset, s);
}