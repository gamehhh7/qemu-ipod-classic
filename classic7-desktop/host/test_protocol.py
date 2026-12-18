"""Both ends of the internal controller protocol must agree before shipping."""

import re
import unittest
from pathlib import Path

from controller_ops import Capability, Op, supports_native
from controller_wire import HEADER, MAGIC, VERSION
from frontend.bulk_batch import IN_REPLY, MAX_BATCH, MPS


class ProtocolTests(unittest.TestCase):
    def test_ops_and_feature_bits_match_engine(self):
        src = Path(__file__).resolve().parents[1] / "src"
        wire = (src / "include/hw/usb/ipod-host-protocol.h").read_text(encoding="utf-8")
        ops = {
            name: int(value, 16)
            for name, value in re.findall(r"\bIPOD_HOST_OP_(\w+)\s*=\s*(0x[\da-fA-F]+)", wire)
        }
        caps = {
            name: 1 << int(n)
            for name, n in re.findall(r"\bIPOD_HOST_CAP_(\w+)\s*=\s*1u\s*<<\s*(\d+)", wire)
        }
        for values, table in [(Op, ops), (Capability, caps)]:
            self.assertEqual(len(values), len(values.__members__))
            for item in values:
                self.assertEqual(table[item.name], item.value)
        batch = (src / "usb/bulk_batch.h").read_text(encoding="utf-8")
        for name, expected in [
            ("IPOD_HOST_PROTO_MAGIC", MAGIC),
            ("IPOD_HOST_PROTO_VERSION", VERSION),
            ("IPOD_HOST_PROTO_HEADER_SIZE", HEADER.size),
            ("C7_IN_HEADER", IN_REPLY.size),
            ("C7_BATCH_LIMIT", MAX_BATCH),
        ]:
            value = re.search(r"#define\s+" + name + r"\s+((?:0x)?[\da-fA-F]+)u?", wire + batch)[1]
            self.assertEqual(int(value, 0), expected)
        self.assertEqual(MAX_BATCH % MPS, 0)

    def test_independent_negotiation_and_unknown_bits(self):
        required = (
            Capability.NATIVE_CONTROLLER | Capability.BUS_RESET_EVENTS | Capability.NATIVE_PEER
        )
        for extra in (0, Capability.BULK_IN_BATCH, Capability.BULK_OUT_BATCH, 1 << 29):
            self.assertTrue(supports_native(int(required | extra)))
        for incompatible in (
            Capability.STATUS_COMMIT,
            Capability.HCD,
            Capability.ENUMERATION,
            Capability.SYNTHETIC_RAM,
        ):
            self.assertFalse(supports_native(int(required | incompatible)))
        for bit in (
            Capability.NATIVE_CONTROLLER,
            Capability.BUS_RESET_EVENTS,
            Capability.NATIVE_PEER,
        ):
            self.assertFalse(supports_native(int(required ^ bit)))
