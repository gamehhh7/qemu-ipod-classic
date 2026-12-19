/* SPDX-License-Identifier: GPL-2.0-or-later */
#define _POSIX_C_SOURCE 200809L
#include <unistd.h>
#include <assert.h>
#include <stdio.h>
#include <time.h>

#ifdef _WIN32
#define mktimegm _mkgmtime
#else
#define mktimegm timegm
#endif
#include "../src/usb/c7_alarm.h"

int main(void)
{
    uint8_t reg[7] = { 0, 1, 0x16, 7, 0x19, 0x12, 0x26 };
    uint8_t slot[20] = { 0xea, 7, 12, 20, 0, 0, 0, 0, 0, 1, 0, 1, 0, 0, 1, 1, 10 };
    /* 2026-12-20 00:00 local, 16:00 UTC the preceding evening. */
    assert(c7_alarm_due(reg, slot, 0, 28800) == 1797696000);
    for (unsigned i = 0; i < 7; i++) {
        uint8_t tmp = reg[i];
        reg[i] = 0xff;
        assert(!c7_alarm_due(reg, slot, 0, 28800));
        reg[i] = tmp;
    }
    assert(!c7_alarm_due(reg, slot, 0, 0));
    assert(!c7_alarm_due(reg, slot, 0, 86400));
    assert(!c7_alarm_due(reg, slot, -1, 28800));
    slot[16] = 11; /* another client */
    assert(!c7_alarm_due(reg, slot, 0, 28800));
    slot[16] = 10;
    slot[14] = 0; /* unarmed */
    assert(!c7_alarm_due(reg, slot, 0, 28800));
    slot[14] = 1;
    reg[0] = 0x12;
    reg[1] = 0x10;
    slot[10] = 12;
    slot[9] = 10;
    assert(c7_alarm_due(reg, slot, 0, 28800) == 1797696552);
    slot[2] = 2;
    slot[3] = 30;
    assert(!c7_alarm_due(reg, slot, 0, 28800));
    puts("Alarm: midnight, snooze, date, enabled flag, offset and masked fields passed");
    return 0;
}
