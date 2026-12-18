"""Native transport tests. These use synthetic packet replies, never a Windows device."""

import os
import struct
import threading
import unittest
from unittest.mock import patch

from bulk_batch import (
    IN_REPLY,
    LEGACY_BATCH,
    MAX_BATCH,
    OK,
    OUT_REPLY,
    STALL,
    WAIT,
    accepted_in,
    accepted_out,
)
from controller_ops import Op
from native_backend import NativeBackend
from test_codec import CONFIG, DEVICE
from test_native_backend import NativeWire
from usbip_codec import Urb


def incoming(rc, data, requested, first=101):
    count = len(data) // 512 + (rc == OK and len(data) < requested)
    return (
        IN_REPLY.pack(rc, len(data), first if count else 0, first + count - 1 if count else 0)
        + data
    )


class BatchWire(NativeWire):
    def __init__(self, answers, tail=()):
        super().__init__(list(tail))
        self.answers = iter(answers)
        self.batches = []

    def call(self, op, raw=b""):
        if op not in (Op.BATCH_IN, Op.BATCH_OUT):
            return super().call(op, raw)
        serial, token, ep, n = struct.unpack_from("<QQII", raw)
        if (serial, token) != (3, 5) or ep != (3 if op == Op.BATCH_IN else 2):
            raise AssertionError("lease or endpoint mismatch")
        if len(raw) != (24 if op == Op.BATCH_IN else n + 32):
            raise AssertionError("request length mismatch")
        self.batches.append((op, n, raw[24:]))
        reply = next(self.answers)
        if isinstance(reply, Exception):
            raise reply
        if callable(reply):
            reply = reply()
        return 0, reply


class BatchTests(unittest.TestCase):
    def device(self, answers, tail=(), large=True):
        self.cancel = threading.Event()
        self.wire = BatchWire(answers, tail)
        with patch.dict(os.environ, CLASSIC7_USB_BATCH_IN="1", CLASSIC7_USB_BATCH_OUT="1"):
            self.backend = NativeBackend(
                self.wire,
                3,
                5,
                threading.Event(),
                DEVICE,
                CONFIG,
                lambda *a, **k: None,
                batch_in=True,
                batch_out=True,
                large_batch=large,
            )

    def receive(self, n, flags=0):
        return self.backend.transfer(Urb(1, 65537, 1, 3, flags, n, bytes(8)), b"", self.cancel)

    def send(self, data):
        return self.backend.transfer(Urb(1, 65537, 0, 2, 0, len(data), bytes(8)), data, self.cancel)

    def test_negotiation_and_tail(self):
        for large, limit in [(False, LEGACY_BATCH), (True, MAX_BATCH)]:
            data = bytes(range(256)) * (limit // 256)
            self.device(
                [incoming(OK, data, limit), incoming(OK, data, limit, 201)], [b"abc"], large
            )
            result = self.receive(2 * limit + 3)
            self.assertEqual((result.status, result.data), (0, data + data + b"abc"))
            self.assertEqual(self.wire.batches, [(Op.BATCH_IN, limit, b"")] * 2)
            self.assertEqual(self.wire.ops.count(Op.BULK_ACK), 1)

    def test_short_and_zero_end_the_request(self):
        for n in [0, 7, 512, 513, 1024]:
            data = b"S" * n
            for flag in [0, 1]:
                self.device([incoming(OK, data, 4096)])
                result = self.receive(4096, flag)
                self.assertEqual(
                    (result.status, result.actual, result.data), (-121 if flag else 0, n, data)
                )
                self.assertTrue(self.backend.live())

    def test_nak_retains_acked_prefix(self):
        self.device(
            [
                incoming(WAIT, b"", 2048),
                incoming(WAIT, b"A" * 512, 2048),
                incoming(OK, b"B" * 1536, 1536, 102),
            ]
        )
        result = self.receive(2048)
        self.assertEqual((result.status, result.data), (0, b"A" * 512 + b"B" * 1536))
        self.assertEqual([b[1] for b in self.wire.batches], [2048, 2048, 1536])

    def test_stall_and_fault_keep_prefix_but_only_fault_disconnects(self):
        for rc, status in [(STALL, -32), (-4, -5)]:
            self.device([incoming(rc, b"A" * 512, 1024)])
            result = self.receive(1024)
            self.assertEqual((result.status, result.actual, result.data), (status, 512, b"A" * 512))
            self.assertEqual(self.backend.live(), rc == STALL)

    def test_cancel_after_ack(self):
        def cancel():
            self.cancel.set()
            return incoming(WAIT, b"Z" * 512, 2048)

        self.device([cancel])
        result = self.receive(2048)
        self.assertEqual((result.status, result.actual, result.data), (-104, 512, b"Z" * 512))
        self.assertEqual(len(self.wire.batches), 1)

    def test_invalid_in_reply_disconnects(self):
        for raw in [
            b"",
            IN_REPLY.pack(0, 513, 4, 4) + bytes(513),
            IN_REPLY.pack(0, 512, 0, 1) + bytes(512),
            IN_REPLY.pack(0, 0, 0, 0),
            IN_REPLY.pack(1, 0, 9, 9),
            IN_REPLY.pack(1, 1, 1, 1) + b"X",
            incoming(OK, bytes(2048), 2048),
            incoming(WAIT, bytes(1024), 2048),
            incoming(OK, bytes(1024), 1024)[:-1],
        ]:
            with self.assertRaises(RuntimeError):
                accepted_in(raw, 1024)
            self.device([raw])
            result = self.receive(1024)
            self.assertEqual((result.status, result.actual, result.data), (-5, 0, b""))
            self.assertFalse(self.backend.live())

    def test_out_nak_progress_and_tail(self):
        data = bytes(range(256)) * 8 + b"!"
        self.device(
            [
                OUT_REPLY.pack(WAIT, 0, 0),
                OUT_REPLY.pack(WAIT, 512, 1),
                OUT_REPLY.pack(OK, len(data) - 512, 5),
            ]
        )
        result = self.send(data)
        self.assertEqual((result.status, result.actual, self.backend.out_seq), (0, len(data), 5))
        self.assertEqual(
            self.wire.batches[-1],
            (Op.BATCH_OUT, len(data) - 512, struct.pack("<Q", 2) + data[512:]),
        )

    def test_lost_out_is_never_replayed(self):
        self.device([OUT_REPLY.pack(WAIT, 512, 1), EOFError("lost")])
        result = self.send(bytes(2048))
        self.assertEqual((result.status, result.actual, self.backend.out_seq), (-5, 512, 1))
        self.assertFalse(self.backend.live())
        self.assertEqual(len(self.wire.batches), 2)

    def test_bad_out_sequence_or_count(self):
        for raw in [
            b"",
            OUT_REPLY.pack(OK, 512, 1),
            OUT_REPLY.pack(WAIT, 1024, 2),
            OUT_REPLY.pack(OK, 1024, 3),
            OUT_REPLY.pack(STALL, 256, 1),
            OUT_REPLY.pack(WAIT, 1536, 3),
        ]:
            with self.assertRaises(RuntimeError):
                accepted_out(raw, 1024, 0)

    def test_overflow_after_batch_keeps_only_confirmed_prefix(self):
        prefix = b"Q" * 1024
        self.device([incoming(OK, prefix, 1024)], [b"tail"])
        result = self.receive(1025)
        self.assertEqual((result.status, result.actual, result.data), (-75, 1024, prefix))
        self.assertEqual(self.wire.ops.count(Op.BULK_ACK), 1)
        self.assertTrue(self.backend.live())
