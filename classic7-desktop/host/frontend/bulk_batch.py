"""Validate the controller's bounded bulk packet replies before exposing data."""

import struct

MPS = 512
LEGACY_BATCH = 16 * 1024
MAX_BATCH = 64 * 1024
OK, WAIT, STALL = range(3)
IN_REPLY = struct.Struct("<iIQQ")
OUT_REPLY = struct.Struct("<iIQ")


def accepted_in(raw, requested):
    """Validate data length and the ACK range, including a terminating zero packet."""
    if len(raw) < IN_REPLY.size:
        raise RuntimeError("truncated batch IN reply")
    rc, n, first, last = IN_REPLY.unpack_from(raw)
    if n > requested or len(raw) != IN_REPLY.size + n:
        raise RuntimeError("batch IN length mismatch")
    if rc != OK and (n == requested or n % MPS):
        raise RuntimeError("invalid batch IN prefix")
    # An OK shorter than requested ended with a short packet. This includes
    # the ACK of a zero-length packet following one or more full packets.
    packets = n // MPS + (rc == OK and n < requested)
    if packets:
        if not first or last != first + packets - 1:
            raise RuntimeError("batch IN ACK range mismatch")
    elif first or last:
        raise RuntimeError("batch IN ACK without a packet")
    return rc, memoryview(raw)[IN_REPLY.size :]


def accepted_out(raw, requested, previous):
    if len(raw) != OUT_REPLY.size:
        raise RuntimeError("batch OUT reply lost or refused, no replay")
    rc, n, last = OUT_REPLY.unpack(raw)
    if n > requested or (n % MPS and n != requested) or last != previous + (n + MPS - 1) // MPS:
        raise RuntimeError("batch OUT accepted-prefix identity")
    if (rc == OK) != (n == requested):
        raise RuntimeError("inconsistent batch OUT completion")
    return rc, n, last
