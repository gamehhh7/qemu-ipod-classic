/* PCF50633/35 UM rev06 section8.15: BCD calendar; an alarm field's
 * all-one reset value disables that comparison. Linux rtc-pcf50633 also
 * uses weekday7 to disable weekday comparison. Only the real PMU nIRQ
 * path is driven, through INT1 status and the existing mask logic. */
static const uint8_t rtc_field_mask[7] = {0x7f, 0x7f, 0x3f, 7, 0x3f, 0x1f, 0xff};

#include "c7_alarm.h"
static unsigned rtc_unbcd(uint8_t n)
{
    return (n >> 4) * 10 + (n & 15);
}

static time_t pmu_rtc_now(IPodClassicPMUState *s)
{
    int64_t now = qemu_clock_get_ns(rtc_clock);
    return s->rtc_epoch + (now - s->rtc_base_ns) / NANOSECONDS_PER_SECOND;
}

static void pmu_rtc_calendar(IPodClassicPMUState *s, uint8_t out[7])
{
    time_t epoch = pmu_rtc_now(s);
    struct tm tm;
    gmtime_r(&epoch, &tm);
    out[0] = rtc_bcd(tm.tm_sec);
    out[1] = rtc_bcd(tm.tm_min);
    out[2] = rtc_bcd(tm.tm_hour);
    out[3] = (tm.tm_wday + s->rtc_weekday_offset) % 7;
    out[4] = rtc_bcd(tm.tm_mday);
    out[5] = rtc_bcd(tm.tm_mon + 1);
    out[6] = rtc_bcd(tm.tm_year % 100);
}

static void pmu_rtc_arm(IPodClassicPMUState *s, uint8_t addr)
{
    uint8_t slot[20], offset[8];
    s->rtc_alarm_match = false;
    s->rtc_user_deadline = 0;
    if (addr != 0x66 || s->reg[0x66] == 0xaa ||
        g_strcmp0(getenv("CLASSIC7_ALARM_204"), "1")) {
        return;
    }
    /* The 2.0.4 user-alarm routine (0810a138) submits slot 3 to the RTC
     * scheduler. Inspect only that record and its time base, once at the
     * final year write. No guest memory or register values are changed. */
    cpu_physical_memory_read(0x08a66328, slot, sizeof(slot));
    cpu_physical_memory_read(0x089caa98, offset, sizeof(offset));
    s->rtc_user_deadline = c7_alarm_due(s->reg + 0x60, slot,
                                        (int32_t)ldl_le_p(offset), ldl_le_p(offset + 4));
    if (s->rtc_user_deadline && pmu_trace_on()) {
        fprintf(stderr, "PMURTC user alarm due=%" PRId64 "\n", s->rtc_user_deadline);
    }
}

static void pmu_rtc_commit(IPodClassicPMUState *s)
{
    uint8_t *r = s->reg + 0x59;
    struct tm tm = {0}, checked;
    time_t epoch;
    if (!s->rtc_writing) {
        return;
    }
    s->rtc_writing = false;
    for (unsigned i = 0; i < 7; i++) {
        if ((r[i] & 15) > 9 || (r[i] >> 4) > 9) {
            return;
        }
    }
    tm.tm_sec = rtc_unbcd(r[0]);
    tm.tm_min = rtc_unbcd(r[1]);
    tm.tm_hour = rtc_unbcd(r[2]);
    tm.tm_mday = rtc_unbcd(r[4]);
    tm.tm_mon = rtc_unbcd(r[5]) - 1;
    tm.tm_year = rtc_unbcd(r[6]) + 100;
    if (tm.tm_sec > 59 || tm.tm_min > 59 || tm.tm_hour > 23 || r[3] > 6 || tm.tm_mday < 1 ||
        tm.tm_mday > 31 || tm.tm_mon < 0 || tm.tm_mon > 11) {
        return;
    }
    epoch = mktimegm(&tm);
    gmtime_r(&epoch, &checked);
    if (checked.tm_sec != rtc_unbcd(r[0]) || checked.tm_min != rtc_unbcd(r[1]) ||
        checked.tm_hour != rtc_unbcd(r[2]) || checked.tm_mday != rtc_unbcd(r[4]) ||
        checked.tm_mon != rtc_unbcd(r[5]) - 1 || checked.tm_year != rtc_unbcd(r[6]) + 100) {
        return;
    }
    s->rtc_epoch = epoch;
    s->rtc_base_ns = qemu_clock_get_ns(rtc_clock);
    if (pmu_trace_on()) {
        fprintf(stderr, "PMURTC write %04d-%02d-%02d %02d:%02d:%02d\n",
                checked.tm_year + 1900, checked.tm_mon + 1, checked.tm_mday,
                checked.tm_hour, checked.tm_min, checked.tm_sec);
    }
    s->rtc_weekday_offset = (r[3] + 7 - checked.tm_wday) % 7;
    s->rtc_alarm_match = false;
}

static void pmu_rtc_tick(void *opaque)
{
    IPodClassicPMUState *s = opaque;
    uint8_t current[7];
    bool match = true, enabled = false;
    pmu_rtc_calendar(s, current);
    for (unsigned i = 0; i < 7; i++) {
        unsigned a = s->reg[0x60 + i] & rtc_field_mask[i];
        if (a != rtc_field_mask[i]) {
            enabled = true;
            if (a != current[i]) {
                match = false;
            }
        }
    }
    match &= enabled;
    if (s->rtc_user_deadline) {
        /* Allow a short host scheduling stall without missing the edge. */
        int64_t late = pmu_rtc_now(s) - s->rtc_user_deadline;
        match = late >= 0 && late < 60;
    }
    s->reg[PCF5063X_REG_INT1] |= 0x80; /* SECOND latches even while masked */
    if (match && !s->rtc_alarm_match) {
        s->reg[PCF5063X_REG_INT1] |= 0x40;
        if (s->rtc_user_deadline) {
            qemu_set_irq(s->alarm_gate, 1);
        }
        if (s->reg[0x0d] & 0x10) {
            pmu_leave_warm_standby(s);
        }
        fprintf(stderr, "PMURTC alarm matched calendar=%02x:%02x:%02x mask1=%02x\n", current[2],
                current[1], current[0], s->reg[PCF5063X_REG_INT1M]);
    }
    s->rtc_alarm_match = match;
    pmu_update_irq(s);
    int64_t now = qemu_clock_get_ns(rtc_clock);
    int64_t elapsed = now - s->rtc_base_ns;
    timer_mod(s->rtc_timer, now + NANOSECONDS_PER_SECOND - (elapsed % NANOSECONDS_PER_SECOND));
}

static void pmu_rtc_start(IPodClassicPMUState *s)
{
    if (!s->rtc_initialized) {
        struct tm tm;
        qemu_get_timedate(&tm, 0);
        s->rtc_epoch = mktimegm(&tm);
        if (pmu_trace_on()) {
            fprintf(stderr, "PMURTC start %04d-%02d-%02d %02d:%02d:%02d\n",
                    tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                    tm.tm_hour, tm.tm_min, tm.tm_sec);
        }
        s->rtc_base_ns = qemu_clock_get_ns(rtc_clock);
        s->rtc_base_ns -= s->rtc_base_ns % NANOSECONDS_PER_SECOND;
        s->rtc_weekday_offset = 0;
        s->rtc_initialized = true;
    }
    s->rtc_writing = false;
    s->rtc_alarm_match = false;
    s->rtc_user_deadline = 0;
    int64_t now = qemu_clock_get_ns(rtc_clock);
    timer_mod(s->rtc_timer, now + NANOSECONDS_PER_SECOND -
              (now - s->rtc_base_ns) % NANOSECONDS_PER_SECOND);
}
