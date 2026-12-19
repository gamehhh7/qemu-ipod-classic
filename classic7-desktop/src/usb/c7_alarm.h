/*
 * Compatibility for the clock application in classic 2.0.4.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef CLASSIC7_ALARM_H
#define CLASSIC7_ALARM_H
#include <stdint.h>
#include <time.h>

static inline uint8_t rtc_bcd(unsigned n)
{
    return (n / 10) * 16 + n % 10;
}

/* The user-alarm dispatcher adds 60 seconds before programming slot 3.
 * Only that exact active slot, with a complete matching PCF calendar and
 * the firmware's own UTC offset, qualifies. Timers, masked alarms, other
 * clients and other layouts must retain the ordinary RTC comparison. */
static inline int64_t c7_alarm_due(const uint8_t reg[7], const uint8_t slot[20],
                                   int32_t days, uint32_t seconds)
{
    struct tm local = {0}, utc;
    int year = slot[0] | (slot[1] << 8);
    if (slot[11] != 1 || slot[14] != 1 || slot[15] != 1 ||
        slot[16] != 10 || slot[17] || slot[18] || slot[19] ||
        year < 2000 || year > 2099 || slot[2] < 1 || slot[2] > 12 ||
        slot[3] < 1 || slot[3] > 31 || slot[8] >= 24 || slot[9] >= 60 ||
        slot[10] >= 60 || days < -36525 || days > 36525 || seconds >= 86400 ||
        reg[3] != 7) {
        return 0;
    }
    local.tm_year = year - 1900;
    local.tm_mon = slot[2] - 1;
    local.tm_mday = slot[3];
    local.tm_hour = slot[8];
    local.tm_min = slot[9];
    local.tm_sec = slot[10]; /* A snooze retains the second of the button press. */
    time_t civil = mktimegm(&local);
    if (!gmtime_r(&civil, &utc) || utc.tm_year + 1900 != year ||
        utc.tm_mon + 1 != slot[2] || utc.tm_mday != slot[3]) {
        return 0;
    }
    time_t programmed = civil - (int64_t)days * 86400 - seconds;
    if (programmed < 60 || !gmtime_r(&programmed, &utc) ||
        utc.tm_year < 100 || utc.tm_year >= 200 ||
        reg[0] != rtc_bcd(utc.tm_sec) || reg[1] != rtc_bcd(utc.tm_min) ||
        reg[2] != rtc_bcd(utc.tm_hour) || reg[4] != rtc_bcd(utc.tm_mday) ||
        reg[5] != rtc_bcd(utc.tm_mon + 1) || reg[6] != rtc_bcd(utc.tm_year % 100)) {
        return 0;
    }
    return programmed - 60;
}
#endif
