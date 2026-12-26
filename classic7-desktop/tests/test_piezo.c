/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "../src/audio/c7_piezo.h"

static C7Pulse drive(uint32_t half, uint32_t ticks)
{
    C7Pulse p;
    assert(c7_pulse_decode(&p, 6000000, half, 1000, ticks));
    assert(p.length == ticks * 48);
    return p;
}

/* Count timer cycles at the drive. Acoustic zero crossings depend on
 * the resonant modes rather than on the programmed fundamental. */
static void test_drive(uint32_t half, uint32_t ticks, unsigned expected)
{
    C7Pulse p = drive(half, ticks);
    C7Resonator body = {0};
    unsigned cycles = 0, peak = 0;
    while (p.position < p.length) {
        bool was_falling = p.falling;
        int s = c7_pulse_sample(&p, &body);
        unsigned magnitude = s < 0 ? -s : s;
        if (magnitude > peak) {
            peak = magnitude;
        }
        cycles += was_falling && !p.falling;
    }
    uint64_t edges = 2ULL * cycles + p.falling;
    assert(cycles >= expected && cycles <= expected + 1);
    assert(edges * p.period == (uint64_t)p.length * p.rate + p.next_edge);
    assert(p.next_edge < p.period && peak > 0 && peak < 16000);
}

static double amplitude(const int16_t *s, unsigned n, double hz)
{
    const double tau = 6.283185307179586;
    double re = 0, im = 0;
    for (unsigned i = 0; i < n; i++) {
        double phase = tau * hz * i / C7_PIEZO_RATE;
        re += s[i] * cos(phase);
        im += s[i] * sin(phase);
    }
    return 2 * sqrt(re * re + im * im) / n;
}

static void test_tone(unsigned half, unsigned harmonic, unsigned even)
{
    C7PiezoQueue q = {0};
    int16_t pcm[7200];
    assert(c7_pulse_push(&q, drive(half, 150)));
    assert(c7_pulse_render(&q, pcm, 7200) == 7200);
    double hz = 3000000.0 / half;
    double main = amplitude(pcm + 1200, 6000, hz * harmonic);
    double side = amplitude(pcm + 1200, 6000, hz * even);
    assert(main > 3000 && main < 4400);
    assert(side > 0.13 * main && side < 0.36 * main);
    assert(amplitude(pcm + 1200, 6000, hz) < 0.03 * main);
    assert(amplitude(pcm + 1200, 6000, hz * harmonic + 100) < 0.04 * main);
}

static void test_wheel(void)
{
    C7PiezoQueue q = {0};
    C7Pulse click = drive(6000, 2);
    int16_t pcm[96 + C7_PIEZO_DECAY];
    assert(c7_pulse_push(&q, click));
    assert(!c7_pulse_drain(&q, pcm, 64));
    assert(c7_pulse_render(&q, pcm, 96) == 96);
    unsigned tail = c7_pulse_drain(&q, pcm + 96, C7_PIEZO_DECAY);
    assert(tail > 48 && tail <= C7_PIEZO_DECAY);
    assert(!pcm[95 + tail] && !q.body.left);
    assert(!c7_pulse_drain(&q, pcm, 64));

    double sum = 0, early = 0, late = 0;
    for (unsigned i = 0; i < 96 + tail; i++) {
        double e = (double)pcm[i] * pcm[i];
        sum += e;
        if (i < 96) {
            early += e;
        } else if (i >= 240) {
            late += e;
        }
    }
    assert(sum > 0 && early > 0.80 * sum && early < 0.97 * sum && late < 0.02 * sum);
    double high = amplitude(pcm, 96 + tail, 5280);
    assert(high > 1.1 * amplitude(pcm, 96 + tail, 4550));
    assert(high > 8 * amplitude(pcm, 96 + tail, 500));

    /* A timed rest absorbs exactly the same tail without extra frames. */
    int16_t other[96 + 960];
    C7Pulse rest;
    assert(c7_pulse_decode(&rest, 0, 6000, 1000, 20));
    assert(c7_pulse_push(&q, click) && c7_pulse_push(&q, rest));
    assert(c7_pulse_render(&q, other, 1056) == 1056);
    assert(!memcmp(pcm, other, (96 + tail) * sizeof(*pcm)));
    for (unsigned i = 96 + tail; i < 1056; i++) {
        assert(!other[i]);
    }

    assert(c7_pulse_push(&q, click));
    assert(c7_pulse_render(&q, other, 54) == 54 && q.body.left);
    c7_pulse_clear(&q);
    assert(!q.count && !q.body.left && !c7_pulse_drain(&q, other, 32));
    assert(c7_pulse_push(&q, click));
    assert(c7_pulse_render(&q, other, 96) == 96);
    assert(!memcmp(pcm, other, 96 * sizeof(*pcm)));
}

static void test_stream(void)
{
    C7PiezoQueue one = {0}, split = {0};
    int16_t a[28800], b[28800];
    C7Pulse first = drive(5555, 200), second = drive(4437, 400);
    assert(c7_pulse_push(&one, first) && c7_pulse_push(&one, second));
    assert(c7_pulse_render(&one, a, 28800) == 28800);
    assert(c7_pulse_push(&split, first));
    unsigned n = 0;
    while (split.count) {
        n += c7_pulse_render(&split, b + n, 127);
    }
    assert(n == 9600 && split.body.left);
    assert(c7_pulse_push(&split, second));
    while (split.count) {
        n += c7_pulse_render(&split, b + n, 480);
    }
    assert(n == 28800 && !memcmp(a, b, sizeof(a)));
}

int main(void)
{
    C7PiezoQueue q = {0};
    C7Pulse p;
    int16_t pcm[2051] = {0};
    test_tone(5555, 9, 10);
    test_tone(4437, 7, 8);
    test_wheel();
    test_stream();
    test_drive(150, 40, 800);
    test_drive(150000, 100, 2);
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
    puts("Piezo: drive, measured harmonics, wheel decay, rests, cancellation and queue passed");
    return 0;
}
