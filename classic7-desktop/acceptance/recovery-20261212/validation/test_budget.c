/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "c7_budget.inc"

int main(void)
{
    int64_t anchor = -1;
    int64_t t = 1000000000;

    /* Slow game loads must not trigger a permanent instruction limit. */
    for (int i = 1; i <= 250; ++i) {
        t += 4000000;
        assert(!c7_recovery_budget(t, -(i - 1) * 2000000, -i * 2000000, &anchor));
    }
    assert(!c7_recovery_budget(t, 0, -40000000, &anchor));
    assert(c7_recovery_budget(t, -5000000, -1815000000, &anchor));
    assert(c7_recovery_budget(t + 100000000, -1815000000, -70000000, &anchor));
    assert(!c7_recovery_budget(t + 154000000, -70000000, -1900000, &anchor));
    assert(!c7_recovery_budget(t + 155000000, -1900000, -10000000, &anchor));
    assert(c7_recovery_budget(t, 0, -150000000, &anchor));
    assert(c7_recovery_budget(t + 299999999, -90000000, -80000000, &anchor));
    assert(!c7_recovery_budget(t + 300000000, -80000000, -80000000, &anchor));
    assert(c7_recovery_budget(t, 0, -120000000, &anchor));
    assert(!c7_recovery_budget(t - 1, -120000000, -110000000, &anchor));
    /* 1815 ms between polls, 150 ms of queued sound, 116 ms already
     * executed by the guest. Only 34 ms of catch-up is still due. */
    assert(c7_unplayed_pause(1815000000, 150000000, 1699000000) == 1665000000);
    assert(c7_unplayed_pause(1815000000, 150000000, 1815000000) == 1665000000);
    assert(c7_unplayed_pause(1815000000, 150000000, 1200000000) == 1200000000);
    assert(c7_unplayed_pause(3100000000LL, 0, 3100000000LL) == 3100000000LL);
    assert(c7_unplayed_pause(180000000, 180000000, 150000000) == 0);
    assert(c7_unplayed_pause(100000000, 100000000, -12000000) <= 0);
    puts("Clock PASS: late audio poll, resync, repeated stall, slow load, expiry");
    return 0;
}
