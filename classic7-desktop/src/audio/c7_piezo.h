/*
 * S5L8702 piezo drive, in sample time. No library or song knowledge here.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef CLASSIC7_PIEZO_H
#define CLASSIC7_PIEZO_H

#include "c7_resonator.h"
#include <stdbool.h>
#include <stdint.h>

#define C7_PIEZO_QUEUE 16

typedef struct C7Pulse {
    uint64_t period, next_edge;
    uint32_t rate, length, position;
    double level;
    bool falling;
} C7Pulse;

typedef struct C7PiezoQueue {
    C7Pulse pulses[C7_PIEZO_QUEUE];
    unsigned head, count;
    C7Resonator body;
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

static inline bool c7_pulse_is_tick(const C7Pulse *p)
{
    /* One complete 500 Hz cycle in the 2 ms acknowledgement gate. */
    return p->rate && p->length == C7_PIEZO_RATE / 500 &&
           2 * p->period == (uint64_t)p->rate * p->length;
}

/* Timer A changes polarity at each match. Timer F times the gate, including
 * rests (F enabled with A stopped). Both rates already include PRE and CS. */
static inline bool c7_pulse_decode(C7Pulse *pulse, uint32_t a_hz, uint32_t half,
                                   uint32_t f_hz, uint32_t ticks)
{
    double hz = half ? a_hz / (2.0 * half) : 0.0;
    if (!ticks || !f_hz || (uint64_t)ticks > (uint64_t)f_hz * 60 ||
        (a_hz && (!half || hz < 20 || hz > 20000))) {
        return false;
    }
    *pulse = (C7Pulse) {
        .rate = a_hz,
        .period = (uint64_t)half * C7_PIEZO_RATE,
        /* Bound energy when many strokes arrive within one ring-down. */
        .level = hz > 620 ? 620 / hz : 1,
        .length = ((uint64_t)ticks * C7_PIEZO_RATE + f_hz / 2) / f_hz,
    };
    /* Relative level of one complete 2 ms wheel cycle in the same take
     * as the alarm. Other short notes keep their normal drive. */
    if (c7_pulse_is_tick(pulse)) {
        pulse->level = 0.56;
    }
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

/* next_edge is in units of 1/rate of a frame. The decoder guarantees
 * at most one transition per output frame. An idle F gate advances only
 * the resonator, so ringing overlaps a rest without changing its length. */
static inline int16_t c7_pulse_sample(C7Pulse *p, C7Resonator *body)
{
    if (p->rate) {
        if (p->next_edge < p->rate) {
            double fraction = (double)p->next_edge / p->rate;
            c7_resonator_edge(body, fraction, p->level, p->falling);
            p->falling = !p->falling;
            p->next_edge += p->period;
        }
        p->next_edge -= p->rate;
    }
    p->position++;
    return c7_resonator_sample(body);
}

static inline void c7_pulse_clear(C7PiezoQueue *q)
{
    q->head = q->count = 0;
    q->body = (C7Resonator){0};
}

static inline unsigned c7_pulse_drain(C7PiezoQueue *q, int16_t *dest, unsigned frames)
{
    unsigned n = 0;
    while (!q->count && q->body.left && n < frames) {
        dest[n++] = c7_resonator_sample(&q->body);
    }
    return n;
}

static inline unsigned c7_pulse_render(C7PiezoQueue *q, int16_t *dest, unsigned frames)
{
    unsigned n = 0;
    while (q->count && n < frames) {
        C7Pulse *p = &q->pulses[q->head];
        while (p->position < p->length && n < frames) {
            dest[n++] = c7_pulse_sample(p, &q->body);
        }
        if (p->position == p->length) {
            q->head = (q->head + 1) % C7_PIEZO_QUEUE;
            q->count--;
        }
    }
    return n;
}
#endif
