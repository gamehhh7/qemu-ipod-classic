/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdio.h>
#include "../src/audio/c7_piezo.h"

static void test_drive(uint32_t half, uint32_t ticks, unsigned expected)
{
    C7PiezoQueue q = {0};
    C7Pulse note;
    int16_t pcm[480];
    unsigned crossings = 0, frames = 0, peak = 0;
    int previous = 0;

    assert(c7_pulse_decode(&note, 6000000, half, 1000, ticks));
    assert(note.length == ticks * 48);
    assert(c7_pulse_push(&q, note));
    while (q.count) {
        unsigned n = c7_pulse_render(&q, pcm, 480);
        assert(n > 0 && n <= 480);
        for (unsigned i = 0; i < n; i++) {
            int s = pcm[i];
            unsigned magnitude = s < 0 ? -s : s;
            if (magnitude > peak) {
                peak = magnitude;
            }
            if (s > 0 && previous <= 0) {
                crossings++;
            }
            previous = s;
        }
        frames += n;
    }
    assert(frames == note.length && previous == 0);
    assert(peak >= 4000 && peak < 9000);
    assert(crossings >= expected && crossings <= expected + 1);
}

int main(void)
{
    C7PiezoQueue q = {0};
    C7Pulse p;
    int16_t pcm[2051] = {0};
    test_drive(5555, 200, 108);
    test_drive(4437, 400, 270);
    test_drive(6000, 2, 1);
    test_drive(5110, 1334, 783);
    assert(!c7_pulse_decode(&p, 6000000, 0, 1000, 200));
    assert(!c7_pulse_decode(&p, 6000000, 2, 1000, 200));
    assert(!c7_pulse_decode(&p, 6000000, 6000, 0, 200));
    assert(!c7_pulse_decode(&p, 6000000, 6000, 1000, 0));
    assert(!c7_pulse_decode(&p, 6000000, 6000, 1000, UINT32_MAX));
    assert(c7_pulse_decode(&p, 0, 5736, 1000, 41));
    assert(c7_pulse_push(&q, p));
    assert(c7_pulse_decode(&p, 6000000, 5110, 1000, 269));
    assert(c7_pulse_push(&q, p));
    assert(c7_pulse_render(&q, pcm, 2051) == 2051);
    for (unsigned i = 0; i < 41 * 48; i++) {
        assert(!pcm[i]);
    }
    assert(pcm[2016] && q.count == 1);
    for (unsigned i = 1; i < C7_PIEZO_QUEUE; i++) {
        assert(c7_pulse_push(&q, p));
    }
    assert(!c7_pulse_push(&q, p));
    while (q.count) {
        assert(c7_pulse_render(&q, pcm, 2051));
    }
    assert(!c7_pulse_render(&q, pcm, 2051));
    C7AlarmGate gate = { .until_ms = 5100 };
    assert(c7_alarm_drive(&gate, 200, 440));
    gate.muted = true;
    assert(!c7_alarm_drive(&gate, 640, 120));
    assert(c7_alarm_drive(&gate, 700, 2));
    assert(!c7_alarm_drive(&gate, 760, 1300));
    assert(c7_alarm_drive(&gate, 2211, 200));
    puts("Piezo: timer divisors, duration, rests, wheel pulse and bounded queue passed");
    return 0;
}
