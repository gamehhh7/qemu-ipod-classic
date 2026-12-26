/*
 * The retail firmware uses a pair of timers for the board's piezo, separate
 * from the headphone I2S stream. Render only a bounded amount ahead. WinMM
 * stays off the timer MMIO path and never changes any mixer volume.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "c7_piezo.h"
#include "c7_click.h"
#include "sysemu/runstate.h"
#include <windows.h>
#include <mmsystem.h>

#define C7_WAVE_BUFFERS 6
#define C7_WAVE_FRAMES (C7_PIEZO_RATE / 100)
#define C7_WAVE_COLD_FRAMES (5 * C7_WAVE_FRAMES)
#define C7_WAVE_IDLE_MS 5000

typedef struct C7Piezo {
    C7PiezoQueue queue;
    C7AlarmGate alarm;
    QEMUTimer *pump;
    VMChangeStateEntry *listener;
    HWAVEOUT out;
    WAVEHDR headers[C7_WAVE_BUFFERS];
    int16_t pcm[C7_WAVE_BUFFERS][C7_WAVE_COLD_FRAMES];
    int64_t gate_end, release_after, retry_after;
    unsigned prepared;
    bool cancel, trace;
} C7Piezo;

/* Keep the public parent layout and the migrated timer fields unchanged. */
typedef struct C7TimerDevice {
    IPodClassicTimerState timers;
    C7Piezo buzzer;
} C7TimerDevice;

static C7Piezo *c7_piezo(IPodClassicTimerState *s)
{
    return &container_of(s, C7TimerDevice, timers)->buzzer;
}

static void c7_wave_close(C7Piezo *b)
{
    if (b->out) {
        waveOutReset(b->out);
        while (b->prepared) {
            waveOutUnprepareHeader(b->out, &b->headers[--b->prepared], sizeof(WAVEHDR));
        }
        waveOutClose(b->out);
        b->out = NULL;
    }
}

static MMRESULT c7_wave_open(C7Piezo *b)
{
    WAVEFORMATEX format = {
        .wFormatTag = WAVE_FORMAT_PCM, .nChannels = 1,
        .nSamplesPerSec = C7_PIEZO_RATE, .nAvgBytesPerSec = 2 * C7_PIEZO_RATE,
        .nBlockAlign = 2, .wBitsPerSample = 16,
    };
    HWAVEOUT out;
    MMRESULT ret = waveOutOpen(&out, WAVE_MAPPER, &format, 0, 0, CALLBACK_NULL);
    if (ret != MMSYSERR_NOERROR) {
        return ret;
    }
    b->out = out;
    for (unsigned i = 0; i < C7_WAVE_BUFFERS; i++) {
        WAVEHDR *h = &b->headers[i];
        *h = (WAVEHDR) {
            .lpData = (LPSTR)b->pcm[i], .dwBufferLength = sizeof(b->pcm[i]),
        };
        ret = waveOutPrepareHeader(b->out, h, sizeof(*h));
        if (ret != MMSYSERR_NOERROR) {
            return ret;
        }
        b->prepared++;
    }
    return MMSYSERR_NOERROR;
}

/* Called by the main loop under the QEMU lock. Only WinMM reads queued PCM.
 * A prepared buffer is reusable once the driver clears WHDR_INQUEUE. */
static void c7_wave_pump(void *opaque)
{
    C7Piezo *b = opaque;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    MMRESULT ret;
    unsigned busy = 0, ticks = 0;

    if (b->cancel) {
        if (b->out) {
            waveOutReset(b->out);
        }
        b->cancel = false;
    }
    bool cold = !b->out;
    if (cold) {
        if (!b->queue.count || now < b->retry_after) {
            c7_pulse_clear(&b->queue);
            return;
        }
        ret = c7_wave_open(b);
        if (ret != MMSYSERR_NOERROR) {
            goto failed;
        }
    }
    for (unsigned i = 0; i < C7_WAVE_BUFFERS; i++) {
        if (b->headers[i].dwFlags & WHDR_INQUEUE) {
            busy++;
        }
    }
    if (!busy && !b->queue.count) {
        /* Never restart the device just to replay a late decay. */
        c7_pulse_clear(&b->queue);
        c7_wave_close(b);
        return;
    }
    /* Cold shared-mode sessions lost up to 70 ms in process loopback.
     * Two 50 ms silent blocks protect the first edge. On a warm device
     * the two shorter blocks suffice. Never pad contiguous commands. */
    if (!busy) {
        ret = waveOutPause(b->out);
        if (ret != MMSYSERR_NOERROR) {
            goto failed;
        }
    }
    /* The last PCM packet can be queued tens of ms before the guest
     * requests the next note. Only emit an unaccompanied decay after the
     * expected gate boundary. Otherwise the next drive or timed rest
     * consumes it in place, without inserting frames between notes. */
    bool release = now >= b->release_after;
    for (unsigned i = 0; i < C7_WAVE_BUFFERS; i++) {
        if (!b->queue.count && !(release && b->queue.body.left)) {
            break;
        }
        WAVEHDR *h = &b->headers[i];
        if (h->dwFlags & WHDR_INQUEUE) {
            continue;
        }
        unsigned n;
        if (!busy && i < 2) {
            n = cold ? C7_WAVE_COLD_FRAMES : C7_WAVE_FRAMES;
            memset(b->pcm[i], 0, n * sizeof(int16_t));
        } else if (b->queue.count) {
            C7Pulse *p = &b->queue.pulses[b->queue.head];
            bool tick = !p->position && c7_pulse_is_tick(p);
            unsigned left = p->length - p->position;
            n = c7_pulse_render(&b->queue, b->pcm[i], MIN(left, C7_WAVE_FRAMES));
            /* A 2 ms packet may finish before a delayed timer callback.
             * Submit the wheel stroke and its decay in the same packet. */
            if (tick) {
                ticks++;
                n += c7_pulse_drain(&b->queue, b->pcm[i] + n, C7_WAVE_COLD_FRAMES - n);
            }
        } else {
            n = c7_pulse_drain(&b->queue, b->pcm[i], C7_WAVE_FRAMES);
        }
        h->dwBufferLength = n * sizeof(int16_t);
        ret = waveOutWrite(b->out, h, sizeof(*h));
        if (ret != MMSYSERR_NOERROR) {
            goto failed;
        }
    }
    if (!busy) {
        ret = waveOutRestart(b->out);
        if (ret != MMSYSERR_NOERROR) {
            goto failed;
        }
    }
    /* Leave the headphone fallback untouched on WinMM errors or when
     * the piezo is disabled. Pair only successfully submitted strokes. */
    if (ticks) {
        c7_i2s_tick_submitted(ticks);
    }
    /* No polling while idle. The next edge can always bring this forward. */
    int64_t next = now + (b->queue.count ? 6 : C7_WAVE_IDLE_MS);
    if (!b->queue.count && b->queue.body.left) {
        next = MAX(now + 3, b->release_after);
    }
    timer_mod(b->pump, next);
    return;

failed:
    fprintf(stderr, "C7PIEZO WinMM error %u, retrying on a later drive\n", (unsigned)ret);
    c7_wave_close(b);
    c7_pulse_clear(&b->queue);
    b->retry_after = now + 3000;
}

static void c7_piezo_stop(C7Piezo *b)
{
    if (b->pump) {
        timer_del(b->pump);
        c7_wave_close(b);
    }
    c7_pulse_clear(&b->queue);
    b->gate_end = 0;
    b->alarm = (C7AlarmGate){0};
    b->cancel = false;
}

static void c7_piezo_cancel(C7Piezo *b)
{
    c7_pulse_clear(&b->queue);
    b->gate_end = 0;
    if (b->pump) {
        b->cancel = true;
        timer_mod(b->pump, qemu_clock_get_ms(QEMU_CLOCK_REALTIME));
    }
}

static void c7_piezo_alarm(void *opaque, int n, int level)
{
    C7Piezo *b = c7_piezo(opaque);
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
    if (level) {
        b->alarm = (C7AlarmGate){ .until_ms = now + 5000 };
    } else if (now < b->alarm.until_ms && !b->alarm.muted) {
        b->alarm.muted = true;
        c7_piezo_cancel(b);
        if (b->trace) {
            fprintf(stderr, "C7PIEZO alarm silenced by click wheel\n");
        }
    }
}

static void c7_piezo_runstate(void *opaque, bool running, RunState state)
{
    if (!running) {
        c7_piezo_stop(opaque);
    }
}

static void c7_piezo_init(IPodClassicTimerState *s)
{
    C7Piezo *b = c7_piezo(s);
    const char *enabled = getenv("CLASSIC7_PIEZO");
    qdev_init_gpio_in_named(DEVICE(s), c7_piezo_alarm, "alarm-gate", 1);
    b->trace = getenv("C7_PIEZO_TRACE") != NULL;
    if (enabled && !strcmp(enabled, "1")) {
        b->pump = timer_new_ms(QEMU_CLOCK_REALTIME, c7_wave_pump, b);
        b->listener = qemu_add_vm_change_state_handler(c7_piezo_runstate, b);
    }
}

static void c7_timer_finalize(Object *obj)
{
    C7Piezo *b = c7_piezo(IPOD_CLASSIC_TIMER(obj));
    if (b->pump) {
        qemu_del_vm_change_state_handler(b->listener);
        c7_piezo_stop(b);
        timer_free(b->pump);
    }
}

static void c7_piezo_command(IPodClassicTimerState *s, unsigned index)
{
    C7Piezo *b = c7_piezo(s);
    IPodClassicTimerChannel *a = &s->chan[0], *f = &s->chan[5];
    if ((!b->pump && !b->trace) || (index != 0 && index != 5)) {
        return;
    }
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (!(s->chan[index].cmd & S5L8702_TIMER_CMD_EN)) {
        /* An early stop (dismiss/snooze) must cut the unplayed tail. An
         * ordinary IRQ at gate expiry leaves already timed PCM in flight. */
        if (b->gate_end > now + 500000) {
            c7_piezo_cancel(b);
        }
        b->gate_end = 0;
        return;
    }
    /* Match the retailOS interval-mode pairing, never the kernel tick,
     * free-running counter, or another client's bare timer interrupt. */
    if (index != 5 || (f->con & 0x7fff) != 0x1240 || f->pre != 749 ||
        (a->con & 0x7fff) != 0x0040 || a->pre || !a->data0 || a->data0 > 65535) {
        return;
    }
    bool drive = a->cmd & S5L8702_TIMER_CMD_EN;
    C7Pulse pulse;
    uint32_t rate = drive ? chan_freq(a) : 0;
    uint32_t gate = chan_freq(f);
    if (!c7_pulse_decode(&pulse, rate, a->data0, gate, f->data0)) {
        return;
    }
    if (!c7_alarm_drive(&b->alarm, now / 1000000, f->data0)) {
        return;
    }
    if (b->trace) {
        fprintf(stderr, "C7PIEZO %.3f Hz %u frames host_ms=%" PRId64 "\n",
                rate / (2.0 * a->data0), pulse.length, qemu_clock_get_ms(QEMU_CLOCK_REALTIME));
    }
    if (b->pump && (drive || b->out || b->queue.count) && c7_pulse_push(&b->queue, pulse)) {
        int64_t host_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
        b->gate_end = now + (int64_t)f->data0 * NANOSECONDS_PER_SECOND / gate;
        b->release_after = host_ms + (uint64_t)f->data0 * 1000 / gate + 8;
        timer_mod(b->pump, host_ms);
    }
}
