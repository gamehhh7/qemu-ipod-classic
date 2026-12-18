"""Subset of ipod-host-protocol.h supported by the Windows native host."""

from enum import IntEnum, IntFlag


class Op(IntEnum):
    HELLO = 0x01
    OPEN = 0x02
    CLOSE = 0x0E
    NATIVE_INFO = 0x10
    QUERY_EP0 = 0x12
    PEER_SETUP = 0x30
    PEER_POLL = 0x31
    PEER_ACK = 0x32
    PEER_STATUS = 0x33
    BULK_OUT = 0x34
    BULK_IN = 0x35
    BULK_ACK = 0x36
    LINK_SNAPSHOT = 0x37
    RESET_PULSE = 0x38
    EP_SNAPSHOT = 0x3A
    BATCH_OUT = 0x3B
    BATCH_IN = 0x3C


class Capability(IntFlag):
    STATUS_COMMIT = 1 << 0
    HCD = 1 << 1
    OBSERVATION_ONLY = 1 << 2
    SYNTHETIC_RAM = 1 << 3
    OWNER_REGISTERED = 1 << 4
    ENUMERATION = 1 << 5
    NATIVE_CONTROLLER = 1 << 6
    BUS_RESET_EVENTS = 1 << 7
    NATIVE_PEER = 1 << 8
    BULK_OUT_BATCH = 1 << 9
    BULK_IN_BATCH = 1 << 10
    BATCH_64K = 1 << 11


def supports_native(caps):
    required = Capability.NATIVE_CONTROLLER | Capability.BUS_RESET_EVENTS | Capability.NATIVE_PEER
    incompatible = (
        Capability.STATUS_COMMIT
        | Capability.HCD
        | Capability.ENUMERATION
        | Capability.SYNTHETIC_RAM
    )
    return caps & required == required and not caps & incompatible
