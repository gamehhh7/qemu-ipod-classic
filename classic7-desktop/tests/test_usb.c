/* Exercise the same slice used by the native USB server. No physical bus. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "hw/arm/ipod_classic/ipod_native_bulk.h"

struct IPodClassicUSBState {
    IPodBulkPacket packet;
    unsigned calls, acked, out, total;
    unsigned stop_at, corrupt_at, last_packet;
    int result, ack_error;
};

#include "../src/usb/bulk_batch.h"

int ipod_classic_usb_bulk_in(IPodClassicUSBState *s, unsigned ep, IPodBulkPacket **result)
{
    assert(ep == 3);
    ++s->calls;
    if (s->stop_at == s->calls) {
        return s->result;
    }
    IPodBulkPacket *p = &s->packet;
    p->length = s->calls == s->last_packet ? s->total % 512 : 512;
    p->nonce = 101 + s->acked + (s->corrupt_at == s->calls);
    memset(p->bytes, s->acked, sizeof(p->bytes));
    *result = p;
    return IPOD_BULK_OK;
}

int ipod_classic_usb_bulk_ack(IPodClassicUSBState *s, unsigned ep, uint64_t nonce)
{
    assert(ep == 3 && nonce == s->packet.nonce);
    if (s->ack_error && s->acked == 1) {
        return s->ack_error;
    }
    ++s->acked;
    memset(&s->packet, 0, sizeof(s->packet));
    return IPOD_BULK_OK;
}

int ipod_classic_usb_bulk_out(IPodClassicUSBState *s, unsigned ep, const uint8_t *p, size_t n)
{
    assert(ep == 2);
    if (++s->calls == s->stop_at) {
        return s->result;
    }
    for (size_t i = 0; i < n; ++i) {
        assert(p[i] == (uint8_t)(s->out + i));
    }
    s->out += n;
    return IPOD_BULK_OK;
}

static void transfer(bool in, unsigned size, unsigned pause)
{
    C7BulkBatch b = {.ep = in ? 3 : 2, .in = in, .size = in ? C7_BATCH_LIMIT : size};
    b.slots = pause % (C7_SLICE_PACKETS + 1);
    IPodClassicUSBState s = {
        .total = size,
        .last_packet = size / 512 + 1 + (pause && pause <= size / 512 + 1),
        .stop_at = pause,
        .result = IPOD_BULK_WAIT,
    };
    if (!in) {
        for (unsigned i = 0; i < size; ++i) {
            b.buf[i] = (uint8_t)i;
        }
    }
    uint64_t seq = 7;
    int rc;
    do {
        unsigned before = b.at;
        bool nak;
        rc = c7_batch_slice(&b, &s, &seq, &nak);
        assert(b.at - before <= C7_SLICE_PACKETS * 512);
        assert(s.calls <= C7_BATCH_LIMIT / 512 + 1);
        if (nak) {
            assert(s.calls == pause && rc == IPOD_BULK_WAIT);
            assert(b.at == (pause - 1) * 512);
        }
    } while (rc == IPOD_BULK_WAIT);
    assert(rc == IPOD_BULK_OK && b.at == size);
    if (in) {
        assert(s.acked == (size == C7_BATCH_LIMIT ? size / 512 : size / 512 + 1));
        assert(seq == 7 && b.first == 101 && b.last == 100 + s.acked);
        for (unsigned i = 0; i < size; ++i) {
            assert(b.buf[C7_IN_HEADER + i] == i / 512);
        }
    } else {
        assert(s.out == size && seq == 7 + (size + 511) / 512);
    }
}

int main(void)
{
    unsigned cases = 0;
    for (unsigned n = 0; n <= C7_BATCH_LIMIT; n += n < 16384 ? 128 : 4096) {
        for (unsigned pause = 0; pause <= 32; ++pause) {
            transfer(true, n, pause);
            ++cases;
            if (n >= 512) {
                transfer(false, n, pause);
                ++cases;
            }
        }
    }
    transfer(false, 513, 2);
    transfer(true, 513, 1);
    transfer(true, 16383, 0);
    uint64_t seq = 0;
    bool nak;
    for (int kind = 0; kind < 4; ++kind) {
        C7BulkBatch b = {.in = true, .ep = 3, .size = 4096};
        IPodClassicUSBState s = {0};
        int error = IPOD_BULK_STALE;
        if (kind == 0) {
            s.corrupt_at = 2;
        } else if (kind == 1) {
            s.ack_error = error;
        } else {
            s.stop_at = 2;
            error = s.result = kind == 2 ? IPOD_BULK_STALL : IPOD_BULK_DMA;
        }
        assert(c7_batch_slice(&b, &s, &seq, &nak) == error);
        assert(b.at == 512 && s.acked == 1 && b.first == 101 && b.last == 101 && !nak);
    }
    printf("USB PASS: %u transfers, short/ZLP, NAK, STALL, invalid ACK and DMA failure\n", cases + 3);
    return 0;
}
