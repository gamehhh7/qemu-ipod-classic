/*
 * One controller transfer per token. The loop is transport coalescing only:
 * IRQ masks, endpoint rearming, DMA, data toggle and ACK are still handled by
 * native_bulk.inc. Caller holds the BQL and checks the lease on every tick.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef CLASSIC7_BULK_BATCH_H
#define CLASSIC7_BULK_BATCH_H

#define C7_BATCH_LIMIT 65536u
#define C7_IN_HEADER 24u
#define C7_SLICE_PACKETS 12u
#define C7_TOKEN_NS 10000
#define C7_NAK_NS 125000

typedef struct C7BulkBatch {
    bool in;
    unsigned ep, size, at, slots;
    uint64_t first, last;
    /* Reserve space for the reply envelope. ACK clears the controller buffer. */
    uint8_t buf[C7_IN_HEADER + C7_BATCH_LIMIT];
} C7BulkBatch;

static unsigned c7_batch_budget(const C7BulkBatch *b)
{
    unsigned left = b->size - b->at;
    unsigned packets = (left + IPOD_BULK_MAX_PACKET - 1) / IPOD_BULK_MAX_PACKET;
    unsigned limit = b->slots && b->slots < C7_SLICE_PACKETS ? b->slots : C7_SLICE_PACKETS;
    return packets < limit ? packets : limit;
}

static int c7_batch_receive(C7BulkBatch *b, IPodClassicUSBState *controller, unsigned *size)
{
    IPodBulkPacket *p = NULL;
    int rc = ipod_classic_usb_bulk_in(controller, b->ep, &p);
    if (rc != IPOD_BULK_OK) {
        return rc;
    }
    if (!p || !p->nonce || (b->last && p->nonce != b->last + 1)) {
        return IPOD_BULK_STALE;
    }
    if (p->length > IPOD_BULK_MAX_PACKET || p->length > b->size - b->at) {
        return IPOD_BULK_SIZE;
    }
    uint64_t nonce = p->nonce;
    *size = p->length;
    memcpy(b->buf + C7_IN_HEADER + b->at, p->bytes, *size);
    rc = ipod_classic_usb_bulk_ack(controller, b->ep, nonce);
    if (rc == IPOD_BULK_OK) {
        if (!b->first) {
            b->first = nonce;
        }
        b->last = nonce;
    }
    return rc;
}

/* Return OK on a full transfer or the first short IN (including a ZLP).
 * WAIT with *nak false means the prepaid slice ended, with no failed token. */
static int c7_batch_slice(C7BulkBatch *b, IPodClassicUSBState *controller, uint64_t *sequence,
                          bool *nak)
{
    unsigned budget = c7_batch_budget(b);
    *nak = false;
    while (budget--) {
        unsigned n;
        int rc;
        if (b->in) {
            rc = c7_batch_receive(b, controller, &n);
        } else {
            unsigned left = b->size - b->at;
            n = left < IPOD_BULK_MAX_PACKET ? left : IPOD_BULK_MAX_PACKET;
            rc = ipod_classic_usb_bulk_out(controller, b->ep, b->buf + b->at, n);
            if (rc == IPOD_BULK_OK) {
                ++*sequence;
            }
        }
        if (rc != IPOD_BULK_OK) {
            *nak = rc == IPOD_BULK_WAIT;
            return rc;
        }
        b->at += n;
        if (n < IPOD_BULK_MAX_PACKET || b->at == b->size) {
            return IPOD_BULK_OK;
        }
    }
    return IPOD_BULK_WAIT;
}
#endif
