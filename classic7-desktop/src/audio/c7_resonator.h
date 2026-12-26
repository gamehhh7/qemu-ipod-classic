/*
 * Acoustic response of a Classic 7 piezo in its enclosure, at 48 kHz.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef CLASSIC7_RESONATOR_H
#define CLASSIC7_RESONATOR_H

#include <stdbool.h>
#include <stdint.h>

#define C7_PIEZO_RATE 48000
#define C7_PIEZO_DECAY (C7_PIEZO_RATE * 12 / 1000)

/* Parallel damped modes. Each has a common denominator 1 - a1*z^-1 -
 * a2*z^-2 and two numerators b0 + b1*z^-1, one for each edge polarity.
 * A separate return stroke lets even harmonics through. Poles are inside
 * the unit circle. These are filter coefficients, not PCM samples.
 *
 * Fit to the spectrum and decay of isolated wheel clicks and the relative
 * partials of the two stock alert tones. See docs/DEVICE-NOTES.md. */
typedef struct C7PiezoMode {
    double a1, a2, rise0, rise1, fall0, fall1;
} C7PiezoMode;

static const C7PiezoMode c7_piezo_modes[] = {
    {  1.8210110937, -0.8779125134,    /* 1820 Hz */
      0.0138193771, -0.0234164826, -0.0117488585,  0.0202328846 },
    {  1.7993218596, -0.9151635539,    /* 2650 Hz */
      -0.0445136570,  0.0217759444,  0.0154371748,  0.0020591665 },
    {  1.7358011385, -0.9200444146,    /* 3360 Hz */
      -0.0451033857,  0.0396491469,  0.0117037961,  0.0146554734 },
    {  1.6574380456, -0.9184810430,    /* 4020 Hz */
      -0.0965268782,  0.0651349826, -0.0408962387, -0.0229104810 },
    {  1.6374356988, -0.9798799613,    /* 4560 Hz */
      -0.0837987541,  0.2369252271, -0.2809657904,  0.3115703451 },
    {  1.5764866752, -0.9547590287,    /* 4830 Hz */
      1.9022353380, -1.3211314904, -0.6592591852,  0.1788821477 },
    {  1.5561097353, -0.9696072392,    /* 5040 Hz */
      0.4601973888, -0.6993650412,  0.0293013690,  0.4736295272 },
    {  1.5087604839, -0.9575256423,    /* 5275 Hz */
      -1.4255552616,  0.8708802484,  1.3244603537, -1.2980666272 },
    {  1.4414891293, -0.9473254751,    /* 5630 Hz */
      -0.6896392675,  0.7410232176, -0.3568685532,  0.0620851639 },
    {  1.3481498665, -0.9306806485,    /* 6090 Hz */
      0.0537044537,  0.1160866963, -0.1457571318,  0.1773085696 },
    {  1.2683254273, -0.9168553557,    /* 6470 Hz */
      0.0617285026, -0.0879726699,  0.0811905002,  0.0397227674 },
    {  0.7496343408, -0.8907061172,    /* 8880 Hz */
      -0.0304787641,  0.0227873905,  0.0156827957,  0.0401395875 },
};

#define C7_PIEZO_MODES (sizeof(c7_piezo_modes) / sizeof(c7_piezo_modes[0]))

typedef struct C7PiezoForce {
    double rise, fall;
} C7PiezoForce;

typedef struct C7Resonator {
    double z1[C7_PIEZO_MODES], z2[C7_PIEZO_MODES];
    C7PiezoForce force[4];
    unsigned left;
} C7Resonator;

/* Place the edge at a fractional sample using four-point Lagrange
 * interpolation. All modes see the same one-frame nominal delay. Rounding
 * every edge to a sample would cause audible spurs around the resonance. */
static inline void c7_resonator_edge(C7Resonator *r, double u, double level, bool fall)
{
    double weight[4] = {
        -u * (u - 1) * (u - 2) / 6,
        (u + 1) * (u - 1) * (u - 2) / 2,
        -(u + 1) * u * (u - 2) / 2,
        (u + 1) * u * (u - 1) / 6,
    };
    for (unsigned i = 0; i < 4; i++) {
        if (fall) {
            r->force[i].fall += level * weight[i];
        } else {
            r->force[i].rise += level * weight[i];
        }
    }
    r->left = C7_PIEZO_DECAY;
}

static inline int16_t c7_resonator_sample(C7Resonator *r)
{
    if (!r->left) {
        return 0;
    }
    C7PiezoForce f = r->force[0];
    r->force[0] = r->force[1];
    r->force[1] = r->force[2];
    r->force[2] = r->force[3];
    r->force[3] = (C7PiezoForce){0};

    double out = 0;
    for (unsigned i = 0; i < C7_PIEZO_MODES; i++) {
        const C7PiezoMode *m = &c7_piezo_modes[i];
        double y = r->z1[i] + f.rise * m->rise0 + f.fall * m->fall0;
        r->z1[i] = r->z2[i] + m->a1 * y + f.rise * m->rise1 + f.fall * m->fall1;
        r->z2[i] = m->a2 * y;
        out += y;
    }
    /* The short taper also clears any residual state before a long rest. */
    if (!--r->left) {
        *r = (C7Resonator){0};
        return 0;
    }
    if (r->left < 24) {
        out *= r->left / 24.0;
    }
    out *= 3900.0;
    return (int16_t)(out > INT16_MAX ? INT16_MAX : out < INT16_MIN ? INT16_MIN : out);
}

#endif
