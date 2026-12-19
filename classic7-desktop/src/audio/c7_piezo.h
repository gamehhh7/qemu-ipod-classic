/*
 * S5L8702 piezo drive, in sample time. No library or song knowledge here.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef CLASSIC7_PIEZO_H
#define CLASSIC7_PIEZO_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#define C7_PIEZO_RATE 48000
#define C7_PIEZO_QUEUE 16

typedef struct C7Pulse {
    double phase, step;
    uint32_t length, position;
} C7Pulse;

typedef struct C7PiezoQueue {
    C7Pulse pulses[C7_PIEZO_QUEUE];
    unsigned head, count;
} C7PiezoQueue;

typedef struct C7AlarmGate {
    int64_t until_ms;
    bool muted;
} C7AlarmGate;

/* A long custom sequence keeps driving A/F after the alarm dialog has
 * closed. Follow that sequence through its timed rests. The 2 ms wheel
 * acknowledgement is independent and must never extend the mute. */
static inline bool c7_alarm_drive(C7AlarmGate *g, int64_t now_ms, unsigned duration_ms)
{
    if (now_ms >= g->until_ms || duration_ms == 2) {
        return true;
    }
    g->until_ms = now_ms + duration_ms + 150;
    return !g->muted;
}

/* Timer A changes polarity at each match. Timer F times the gate, including
 * rests (F enabled with A stopped). Both rates already include PRE and CS. */
static inline bool c7_pulse_decode(C7Pulse *pulse, uint32_t a_hz, uint32_t half,
                                   uint32_t f_hz, uint32_t ticks)
{
    const double tau = 6.283185307179586;
    double hz = half ? a_hz / (2.0 * half) : 0.0;
    if (!ticks || !f_hz || (uint64_t)ticks > (uint64_t)f_hz * 60 ||
        (a_hz && (!half || hz < 20 || hz > 20000))) {
        return false;
    }
    *pulse = (C7Pulse) {
        .step = hz * tau / C7_PIEZO_RATE,
        .length = ((uint64_t)ticks * C7_PIEZO_RATE + f_hz / 2) / f_hz,
    };
    return pulse->length != 0;
}

static inline bool c7_pulse_push(C7PiezoQueue *q, C7Pulse pulse)
{
    if (!pulse.length || q->count == C7_PIEZO_QUEUE) {
        return false;
    }
    q->pulses[(q->head + q->count) % C7_PIEZO_QUEUE] = pulse;
    q->count++;
    return true;
}

/* A square drive with a finite-bandwidth diaphragm. Keep the first few odd
 * harmonics, dropping each before Nyquist. A short edge envelope softens
 * transients without hiding the 2 ms mechanical wheel tick. */
static inline int16_t c7_pulse_sample(C7Pulse *p)
{
    const double pi = 3.141592653589793;
    uint32_t k = p->position++;
    if (!p->step) {
        return 0;
    }
    double s = sin(p->phase);
    double s2 = s * s;
    double out = s;
    if (3 * p->step < pi) {
        out += 0.40 * s * (3 - 4 * s2);
    }
    if (5 * p->step < pi) {
        out += 0.28 * s * (5 - s2 * (20 - 16 * s2));
    }
    p->phase += p->step;
    if (p->phase >= 2 * pi) {
        p->phase -= 2 * pi;
    }
    unsigned edge = p->length < 480 ? 12 : 96;
    if (k < edge) {
        out *= (double)k / edge;
    }
    if (p->length - k <= edge) {
        out *= (double)(p->length - k - 1) / edge;
    }
    return (int16_t)(out * 5100);
}

static inline unsigned c7_pulse_render(C7PiezoQueue *q, int16_t *dest, unsigned frames)
{
    unsigned n = 0;
    while (q->count && n < frames) {
        C7Pulse *p = &q->pulses[q->head];
        while (p->position < p->length && n < frames) {
            dest[n++] = c7_pulse_sample(p);
        }
        if (p->position == p->length) {
            q->head = (q->head + 1) % C7_PIEZO_QUEUE;
            q->count--;
        }
    }
    return n;
}
#endif
