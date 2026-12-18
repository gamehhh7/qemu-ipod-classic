"""Framed, single-owner desktop connection to the QEMU USB controller."""

import struct
import time

from controller_ops import Op
from frontend.bulk_batch import IN_REPLY, MAX_BATCH, MPS

MAGIC = 0x58445049
VERSION = 2
PORT = 45117
IDENTITY = 0x1C3300C0DE
HEADER = struct.Struct("<IHHHHI")
ALLOWED = frozenset(Op)


def reply_limit(op, payload):
    """Reject malformed batch requests before any bytes reach the controller."""
    if op not in ALLOWED:
        raise ValueError("USB operation is outside the native protocol")
    if op not in (Op.BATCH_IN, Op.BATCH_OUT):
        return 1024
    if len(payload) < 24:
        raise ValueError("batch request envelope")
    ep, count = struct.unpack_from("<II", payload, 16)
    if not (1 <= ep <= 15 and MPS < count <= MAX_BATCH):
        raise ValueError("batch endpoint or capacity")
    if op == Op.BATCH_IN:
        if len(payload) != 24 or count % MPS:
            raise ValueError("batch IN request envelope")
        return IN_REPLY.size + count
    if len(payload) != count + 32 or not struct.unpack_from("<Q", payload, 24)[0]:
        raise ValueError("batch OUT request envelope")
    return 1024


class Wire:
    def __init__(self, sock, record, deadline):
        self.sock = sock
        self.record = record
        self.deadline = deadline

    def timeout(self):
        remaining = self.deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError("producer deadline")
        self.sock.settimeout(min(2.0, remaining))

    def exact(self, n):
        if not n:
            return b""
        self.timeout()
        first = self.sock.recv(n)
        if not first:
            raise EOFError("peer disconnected")
        if len(first) == n:
            return first
        parts = bytearray(first)
        while len(parts) < n:
            self.timeout()
            chunk = self.sock.recv(n - len(parts))
            if not chunk:
                raise EOFError("peer disconnected")
            parts.extend(chunk)
        return bytes(parts)

    def call(self, op, payload=b""):
        limit = reply_limit(op, payload)
        self.record("request", op=op, bytes=len(payload))
        self.timeout()
        self.sock.sendall(HEADER.pack(MAGIC, VERSION, op, 0, 0, len(payload)) + payload)
        magic, version, rop, status, flags, length = HEADER.unpack(self.exact(HEADER.size))
        if (magic, version, rop, flags) != (MAGIC, VERSION, op, 0) or length > limit:
            raise RuntimeError("bad v2 response envelope")
        data = self.exact(length)
        self.record("response", op=op, status=status, bytes=length)
        return status, data


def native_info_eligibility(data):
    if len(data) != 48:
        raise ValueError("NATIVE_INFO length")
    raw = list(data[16:20])
    info = dict(zip(("vbus", "reset_line", "host_mode", "dma_enabled"), raw, strict=True))
    reasons = []
    for name, expected in (("vbus", 1), ("reset_line", 0), ("host_mode", 0)):
        if info[name] != expected:
            reasons.append(name + " expected" + str(expected) + " actual" + str(info[name]))
    # DMA belongs to packet ingress, not external bus-reset input qualification.
    return {**info, "raw4": raw, "raw_payload_hex": data.hex()}, reasons
