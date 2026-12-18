/*
 * Host presentation compensation for the single Classic LCD.
 * The DAC backend has a safety buffer, while the host display is immediate.
 * Preserve the posted video plane as pixels before its guest buffer is reused.
 * Neither DMA, the guest's panel IRQ, nor the UI and subtitle layers wait here.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define C7_HISTORY 32
#define C7_CAPACITY 20
#define C7_PIXELS (320u * 240u)
typedef struct C7VideoTag {
    uint32_t plane[3];
    unsigned serial;
} C7VideoTag;
typedef struct C7Picture {
    int64_t posted, when;
    unsigned serial;
    uint32_t yaddr;
    uint16_t pixels[C7_PIXELS];
} C7Picture;
typedef struct C7Presentation {
    C7VideoTag dma[C7_HISTORY];
    C7Picture *frame;
    unsigned head, count, last;
    uint32_t rect[6];
} C7Presentation;
static C7Presentation panel;
static int64_t c7_last_changed;
bool c7_video_playing(void);
bool c7_video_playing(void)
{
    return panel.count && qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) - c7_last_changed < 350000;
}
int64_t c7_speaker_queue_us(void);
void c7_video_decoded(const uint32_t *planes, unsigned serial);

void c7_video_decoded(const uint32_t *planes, unsigned serial)
{
    C7VideoTag *f = &panel.dma[serial % C7_HISTORY];
    for (unsigned k = 0; k < 3; k++) {
        f->plane[k] = planes[k] & 0x7fffffff;
    }
    f->serial = serial;
}

static unsigned c7_video_id(const uint32_t *r)
{
    unsigned latest = 0;
    for (unsigned i = 0; i < C7_HISTORY; i++) {
        const C7VideoTag *f = panel.dma + i;
        if (f->serial > latest && f->plane[0] == (r[0x38 / 4] & 0x7fffffff) &&
            f->plane[1] == (r[0x3c / 4] & 0x7fffffff) &&
            f->plane[2] == (r[0x44 / 4] & 0x7fffffff)) {
            latest = f->serial;
        }
    }
    return latest;
}

static void c7_video_flush(void)
{
    g_clear_pointer(&panel.frame, g_free);
    panel.head = panel.count = panel.last = 0;
}

/*
 * Frame selection still comes from the guest. The asynchronous console
 * poll and the 60 Hz panel quantize the timestamp twice. While the PCM
 * buffer gives us enough look-ahead, centre a seven-frame mean on the
 * original target times. A linear cadence has zero phase shift. Never
 * adjust a time by more than one panel interval. Leave pauses, skipped
 * pictures, irregular rate changes and seek boundaries alone.
 */
static void c7_video_cadence(void)
{
    enum { N = 7 };
    if (panel.count < N) {
        return;
    }
    C7Picture *window[N];
    int64_t sum = 0;
    for (unsigned i = 0; i < N; i++) {
        unsigned j = (panel.head + panel.count - N + i) % C7_CAPACITY;
        window[i] = &panel.frame[j];
        if (i && (window[i]->serial != window[i - 1]->serial + 1 ||
                  window[i]->posted <= window[i - 1]->posted ||
                  window[i]->posted - window[i - 1]->posted > 85000)) {
            return;
        }
        sum += window[i]->posted;
    }
    C7Picture *target = window[N / 2];
    int64_t delta = sum / N - target->posted;
    int64_t corrected = target->posted + CLAMP(delta, -16667, 16667);
    if (corrected > window[N / 2 - 1]->when && corrected < window[N / 2 + 1]->posted) {
        target->when = corrected;
    }
}

static bool c7_present_due(uint16_t *fb, uint32_t mode, int64_t now)
{
    /* Keep the first frame visible while priming and the last when paused. */
    while (panel.count > 1) {
        unsigned next = (panel.head + 1) % C7_CAPACITY;
        if (panel.frame[next].when > now) {
            break;
        }
        panel.head = next;
        panel.count--;
        /* A slightly late host refresh can have two adjacent frames due.
         * Show each on its own poll. Only discard if the host has fallen
         * over six panel intervals behind the speaker. A short stall
         * can be caught up in a few adjacent 10 ms host refreshes. */
        if (now - panel.frame[next].when < 100000) {
            break;
        }
    }
    C7Picture *front = &panel.frame[panel.head];
    memcpy(fb, front->pixels, C7_PIXELS * sizeof(*fb));
    return true;
}

/* On natural end-of-stream the firmware has already switched to the
 * next screen while its last samples are queued in DirectSound. Finish
 * only the pictures it actually posted. An explicit MENU press cancels
 * this short host-side drain, without changing guest frames or IRQs. */
static int64_t c7_exit_until;
void c7_video_user_exit(void);
void c7_video_user_exit(void)
{
    if (panel.count) {
        c7_exit_until = qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + 500000;
    }
}

static bool c7_video_tail(IPodClassicDispState *s, uint16_t *fb, unsigned width, unsigned height)
{
    if (!panel.count || width != 320 || height != 240 ||
        ((s->reg[8 / 4] & 0x180) == 0x80 && c7_video_id(s->reg))) {
        return false;
    }
    int64_t now = qemu_clock_get_us(QEMU_CLOCK_VIRTUAL);
    unsigned last = (panel.head + panel.count - 1) % C7_CAPACITY;
    int64_t remain = panel.frame[last].when - now;
    if (now < c7_exit_until || remain > 500000 || remain < -33333) {
        return false;
    }
    return c7_present_due(fb, s->reg[8 / 4], now);
}

static bool c7_disp_video(IPodClassicDispState *s, uint16_t *fb, unsigned width, unsigned height)
{
    const uint32_t *r = s->reg;
    uint32_t mode = r[8 / 4];
    bool movie = (mode & 0x180) == 0x80 && !r[0x40 / 4] && width == 320 && height == 240;
    unsigned id = movie ? c7_video_id(r) : 0;
    int64_t delay = id ? c7_speaker_queue_us() : 0;
    if (!id && !fb) {
        return false;
    }
    if (!id || (delay <= 0 && !panel.count)) {
        if (panel.frame) {
            c7_video_flush();
        }
        return fb && c7_sample_video(s, fb, width, height);
    }
    int64_t now = qemu_clock_get_us(QEMU_CLOCK_VIRTUAL);
    uint32_t rect[] = {r[0x2c / 4], r[0x30 / 4], r[0x34 / 4],
                       r[0x4c / 4], r[0x50 / 4], r[0x54 / 4]};
    if (memcmp(panel.rect, rect, sizeof(rect))) {
        /* A crop or resize is a user operation, visible straight away. */
        panel.head = panel.count = panel.last = 0;
        memcpy(panel.rect, rect, sizeof(rect));
    }
    if (!panel.frame) {
        panel.frame = g_new(C7Picture, C7_CAPACITY);
    }
    if (id != panel.last) {
        if (panel.count == C7_CAPACITY) {
            panel.head = (panel.head + 1) % C7_CAPACITY;
            panel.count--;
        }
        C7Picture *slot = &panel.frame[(panel.head + panel.count) % C7_CAPACITY];
        if (!c7_sample_video(s, slot->pixels, width, height)) {
            c7_video_flush();
            return false;
        }
        slot->yaddr = r[0x38 / 4] & 0x7fffffff;
        slot->serial = id;
        slot->posted = slot->when = now + CLAMP(delay, 0, 500000);
        panel.last = id;
        c7_last_changed = now;
        panel.count++;
        c7_video_cadence();
    }
    if (!fb) {
        return true;
    }
    return c7_present_due(fb, mode, now);
}

/* A host refresh can straddle two guest panel intervals. Latch the selected
 * video plane on the guest scan edge as well, before the firmware recycles
 * it. The asynchronous frontend only presents the accumulated pictures.
 * Do not invent a picture which the firmware didn't select for display. */
void c7_video_scan(IPodClassicDispState *s);
void c7_video_scan(IPodClassicDispState *s)
{
    if (s && (s->reg[8 / 4] & 0x180) == 0x80) {
        c7_disp_video(s, NULL, 320, 240);
    }
}
