/*
 * S5L8702 catch-up budget. Called from icount_adjust under vm_clock_lock.
 * Do not wait for a DirectSound poll to spot a large host stall. CPU and
 * DMA timers can run several times before that poll. At high shift the ARM
 * audio task would miss its refill interrupt and DMA the previous block.
 *
 * A slowly accumulating deficit during an expensive guest operation is
 * different. Keep the usual adaptive range there, especially at game load.
 * Times and relative offsets below are nanoseconds.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
static bool c7_recovery_budget(int64_t guest, int64_t previous, int64_t offset,
                               int64_t *anchor)
{
    if (offset < -40000000 && previous > offset + 40000000) {
        *anchor = guest;
    }
    if (*anchor < 0 || guest < *anchor || guest - *anchor >= 300000000 ||
        offset >= -2000000) {
        *anchor = -1;
        return false;
    }
    return true;
}

/* A late sound poll can follow several DMA deadlines. Any guest time
 * already spent on the backlog is included in the wall/guest offset.
 * Subtract consumed PCM just once, from the observed wall interval. */
static int64_t c7_unplayed_pause(int64_t elapsed, int64_t played,
                                 int64_t lag)
{
    int64_t missing = elapsed - played;

    return missing < lag ? missing : lag;
}
