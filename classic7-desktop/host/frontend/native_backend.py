"""Native controller-backed URBs. No SCSI emulator or descriptor database.

The caller supplies the already qualified/reset bus lease and current actual
guest device/configuration bytes. All control/bulk payloads cross native DMA.
"""

import hashlib
import json
import os
import struct
import threading
import time
from contextlib import contextmanager
from dataclasses import dataclass, field

from bulk_batch import (
    LEGACY_BATCH,
    MAX_BATCH,
    OK,
    STALL,
    WAIT,
    accepted_in,
    accepted_out,
)
from control_walk import ActualControlStall, ControlWalk
from controller_ops import Op
from usbip_codec import GuestExport, bulk_endpoints
from windows_timing import precise_wait

# EP_SNAPSHOT v1, identity at bytes 0..11 and endpoint IRQ at 24..27.
ENDPOINT_IRQ = struct.Struct("<3I12xI20x")


@dataclass(frozen=True)
class Completion:
    status: int
    actual: int
    data: bytes = b""


@dataclass
class Accepted:
    """Prefix confirmed by the controller, including outcomes before an error."""

    sent: int = 0
    received: bytearray = field(default_factory=bytearray)

    @property
    def count(self):
        return self.sent + len(self.received)


class Cancelled(Exception):
    pass


class Stalled(Exception):
    pass


class PacketOverflow(Exception):
    pass


class NativeRequestTimeout(TimeoutError):
    pass


class StopPair:
    def __init__(self, global_stop, local):
        self.global_stop = global_stop
        self.local = local

    def is_set(self):
        return self.global_stop.is_set() or self.local.is_set()

    def wait(self, duration):
        if duration <= 0:
            return self.is_set()
        if duration <= 0.01:
            precise_wait(self.local, duration)
            return self.is_set()
        until = time.monotonic() + duration
        while not self.is_set() and time.monotonic() < until:
            self.local.wait(min(0.01, max(0, until - time.monotonic())))
        return self.is_set()


class LockedWire:
    def __init__(self, wire):
        self.wire = wire
        self.lock = threading.Lock()
        self.timing = bool(os.environ.get("CLASSIC7_USB_TIMING_FILE"))
        self.stats = {}

    def call(self, op, payload=b""):
        started = time.perf_counter() if self.timing else 0
        with self.lock:
            self.wire.deadline = time.monotonic() + 2
            if not self.timing:
                return self.wire.call(op, payload)
            acquired = time.perf_counter()
            try:
                return self.wire.call(op, payload)
            finally:
                elapsed = time.perf_counter() - acquired
                row = self.stats.setdefault(
                    str(op), dict(calls=0, rpc_s=0, lock_wait_s=0, max_rpc_s=0)
                )
                row["calls"] += 1
                row["rpc_s"] += elapsed
                row["lock_wait_s"] += acquired - started
                row["max_rpc_s"] = max(row["max_rpc_s"], elapsed)

    def timing_snapshot(self):
        with self.lock:
            return {k: dict(v) for k, v in self.stats.items()}


class NativeBackend:
    def __init__(
        self,
        wire,
        serial,
        token,
        stop,
        device,
        configuration,
        record,
        initial_out_sequence=0,
        configuration_value=None,
        control_cadence=None,
        batch_out=False,
        batch_in=False,
        large_batch=False,
    ):
        self.wire = LockedWire(wire)
        self.prefix = struct.pack("<QQ", serial, token)
        self.serial = serial
        self.token = token
        self.stop = stop
        self.record = record
        self.batch_limit = MAX_BATCH if large_batch else LEGACY_BATCH
        self.batch_in = bool(batch_in) and os.environ.get("CLASSIC7_USB_BATCH_IN") != "0"
        self.batch_out = bool(batch_out) and os.environ.get("CLASSIC7_USB_BATCH_OUT") != "0"
        self.diagnostics = os.environ.get("CLASSIC7_DIAGNOSTICS") == "1"
        self.timing_path = os.environ.get("CLASSIC7_USB_TIMING_FILE")
        self.timing_lock = threading.Lock()
        self.timing_rows = 0
        self.nak_retries = 0
        self.nak_wait_s = 0
        self.bus_gate = threading.Lock()
        self.control_cadence = control_cadence
        self.device = device
        self.configuration = configuration
        self.ep_in, self.ep_out, self.mps = bulk_endpoints(configuration)
        self.locks = {
            0: threading.Lock(),
            self.ep_in | 128: threading.Lock(),
            self.ep_out: threading.Lock(),
        }
        if (
            type(initial_out_sequence) is not int
            or not 0 <= initial_out_sequence < 0xFFFFFFFFFFFFFFFF
        ):
            raise ValueError("actual accepted OUT sequence handoff")
        self.out_seq = initial_out_sequence
        self.fault = False
        # This export is an explicitly emulated high-speed bus. Confirm actual
        # guest DCFG requests HS and actual selected descriptor uses512B bulk.
        st, raw = self.wire.call(Op.QUERY_EP0)
        if st or len(raw) != 64 or struct.unpack_from("<I", raw, 36)[0] & 3 or self.mps != 512:
            raise RuntimeError(
                "explicit modeled high-speed export unsupported by current guest registers/descriptors"
            )
        self.export = GuestExport(
            "/classic7/native/session-" + str(serial),
            "1-1",
            1,
            1,
            3,
            device,
            configuration,
            configuration_value,
        )
        self.export.encode(True)

    def live(self):
        return not self.fault and not self.stop.is_set()

    def check(self, cancel):
        if not self.live():
            raise EOFError("native lease disconnected")
        if cancel.is_set():
            raise Cancelled()

    def snapshot(self):
        if not self.live():
            return None
        st, raw = self.wire.call(Op.LINK_SNAPSHOT)
        if st or len(raw) != 64:
            raise RuntimeError("live native controller snapshot")
        version, vbus, reset, host_mode, dctl, clock, receiver, qualified, *_ = struct.unpack(
            "<8I4Q", raw
        )
        if (
            version != 2
            or vbus != 1
            or reset
            or host_mode
            or dctl & 2
            or clock & 3
            or not receiver
            or not qualified
        ):
            return None
        return self.export

    def rpc(self, op, body, cancel):
        self.check(cancel)
        st, raw = self.wire.call(op, self.prefix + body)
        if st or len(raw) < 16:
            raise RuntimeError("actual native bulk refusal " + repr((op, st, raw.hex())))
        rc, n, nonce = struct.unpack_from("<iIQ", raw)
        if n > 512 or len(raw) != (16 + n if op == Op.BULK_IN else 16) or rc not in (0, 1, 2):
            raise RuntimeError("native bulk envelope/state")
        return rc, n, nonce, raw[16:]

    def acquire_bus(self, cancel, until):
        while time.monotonic() < until:
            self.check(cancel)
            if self.bus_gate.acquire(timeout=0.01):
                return
        raise NativeRequestTimeout("native bus arbitration timeout, no replay")

    @contextmanager
    def packet(self, op, body, cancel, until):
        held = False
        try:
            while time.monotonic() < until:
                self.acquire_bus(cancel, until)
                held = True
                answer = self.rpc(op, body, cancel)
                if answer[0] != 1:
                    yield answer
                    return
                # A real NAK consumed no data/sequence. Let pending EP0 recovery
                # execute before polling again, rather than monopolizing bus.
                self.bus_gate.release()
                held = False
                if self.timing_path:
                    self.nak_retries += 1
                wait_started = time.perf_counter() if self.timing_path else 0
                # Poll the real HS endpoint again on the next microframe.
                # A NAK consumes no data or sequence; ACK ownership is unchanged.
                cancelled = cancel.wait(0.000125)
                if self.timing_path:
                    self.nak_wait_s += time.perf_counter() - wait_started
                if cancelled:
                    raise Cancelled()
            raise NativeRequestTimeout(
                "actual endpoint did not arm before bounded native URB timeout"
            )
        finally:
            if held:
                self.bus_gate.release()

    def drain(self, ep, direction, cancel):
        for _ in range(32):
            self.check(cancel)
            st, raw = self.wire.call(
                Op.EP_SNAPSHOT, self.prefix + struct.pack("<II", ep, direction)
            )
            if st or len(raw) != ENDPOINT_IRQ.size:
                raise RuntimeError("endpoint snapshot envelope")
            version, actual_ep, actual_dir, irq = ENDPOINT_IRQ.unpack(raw)
            if (version, actual_ep, actual_dir) != (1, ep, direction):
                raise RuntimeError("endpoint snapshot identity")
            if not irq & 1:
                return
            if cancel.wait(0.002):
                raise Cancelled()
        raise NativeRequestTimeout("actual guest bulk completion ISR did not drain")

    def batch_call(self, op, body, stop, until):
        self.acquire_bus(stop, until)
        try:
            self.check(stop)
            status, raw = self.wire.call(op, self.prefix + body)
            if status:
                raise RuntimeError("native batch refused, no replay")
            return raw
        finally:
            self.bus_gate.release()

    def check_batch(self, rc, stop):
        if rc == STALL:
            raise Stalled()
        if rc not in (OK, WAIT):
            raise RuntimeError("controller failure after known prefix")
        self.check(stop)
        if rc == WAIT and stop.wait(0.000125):
            raise Cancelled()

    def control(self, urb, stop, accepted):
        self.acquire_bus(stop, time.monotonic() + 30)
        try:
            walker = ControlWalk(
                self.wire, self.serial, self.token, stop, cadence=self.control_cadence
            )
            accepted.received.extend(walker.control(urb.setup))
        finally:
            self.bus_gate.release()

    def receive(self, urb, stop, data):
        until = time.monotonic() + 30
        while True:
            remaining = urb.length - len(data)
            # Unaligned tails use the ordinary ACK/overflow path.
            capacity = min(self.batch_limit, remaining // self.mps * self.mps)
            if self.batch_in and capacity > self.mps:
                raw = self.batch_call(
                    Op.BATCH_IN, struct.pack("<II", urb.ep, capacity), stop, until
                )
                rc, chunk = accepted_in(raw, capacity)
                data.extend(chunk)
                self.check_batch(rc, stop)
                if rc == OK and (len(chunk) < capacity or len(data) == urb.length):
                    return
                continue

            with self.packet(Op.BULK_IN, struct.pack("<II", urb.ep, 0), stop, until) as packet:
                rc, n, nonce, part = packet
                if rc == STALL:
                    raise Stalled()
                if not nonce or n != len(part):
                    raise RuntimeError("actual IN packet identity")
                # Receive and ACK the full USB packet. A short host buffer
                # is an URB overflow: never report truncated data as success.
                reply = self.rpc(Op.BULK_ACK, struct.pack("<IIQ", urb.ep, 0, nonce), stop)
                if reply[:3] != (OK, 0, nonce):
                    raise RuntimeError("actual IN ACK provenance")
                if n > remaining:
                    self.record(
                        "native_IN_URB_overflow",
                        seq=urb.seq,
                        ep=urb.ep,
                        requested=urb.length,
                        already_accepted=len(data),
                        packet_length=n,
                        nonce=nonce,
                        packet_acked=True,
                        overflow_packet_buffered=0,
                        status=-75,
                    )
                    self.drain(urb.ep, 1, stop)
                    raise PacketOverflow()
                data.extend(part)
            if n < self.mps or len(data) == urb.length:
                return

    def send(self, urb, payload, stop, accepted):
        until = time.monotonic() + 30
        # A zero-length request still needs one real OUT transaction.
        while True:
            at = accepted.sent
            if self.batch_out and urb.length - at > self.mps:
                part = payload[at : at + self.batch_limit]
                body = struct.pack("<IIQ", urb.ep, len(part), self.out_seq + 1) + part
                raw = self.batch_call(Op.BATCH_OUT, body, stop, until)
                rc, n, self.out_seq = accepted_out(raw, len(part), self.out_seq)
                accepted.sent += n
                self.check_batch(rc, stop)
            else:
                part = payload[at : at + self.mps]
                seq = self.out_seq + 1
                body = struct.pack("<IIQ", urb.ep, len(part), seq) + part
                with self.packet(Op.BULK_OUT, body, stop, until) as packet:
                    rc, n, nonce, _ = packet
                    if rc == STALL:
                        raise Stalled()
                    if n != len(part) or nonce != seq:
                        raise RuntimeError("actual OUT acceptance identity")
                    self.out_seq = seq
                    accepted.sent += n
            if accepted.sent == urb.length:
                return

    def abort_lease(self):
        self.fault = True
        self.stop.set()

    def transfer(self, urb, payload, cancel):
        """Return only accepted/ACKed actual packet counts, with real failures.
        Timeout/lost native reply is terminal, never an uncertain OUT replay.
        """
        transfer_start = time.perf_counter() if self.timing_path else 0
        key = 0 if urb.ep == 0 else urb.ep | (128 if urb.direction else 0)
        if key not in self.locks:
            return Completion(-95, 0)
        # Existing native peer structurally excludes all vendor/auth SETUPs.
        # Report bridge EOPNOTSUPP, not a fake device STALL or transport loss.
        if urb.ep == 0 and urb.setup[0] & 0x60 == 0x40:
            self.record(
                "native_unsupported_control_scope",
                seq=urb.seq,
                setup=urb.setup.hex(),
                status=-95,
                device_response=False,
            )
            return Completion(-95, 0)
        # DMA bookkeeping flags are local metadata; ZERO_PACKET is unsupported
        # rather than silently discarding a requested terminating bus packet.
        allowed = 0x1 | 0x4 | 0x80 | 0x100 | 0x200 | 0xFF0000
        if urb.flags & ~allowed:
            return Completion(-95, 0)
        if len(payload) != (0 if urb.direction else urb.length):
            return Completion(-22, 0)
        if not urb.direction and len(payload) == 31 and payload[:4] == b"USBC":
            self.record("native_submitted_CBW", seq=urb.seq, raw_hex=payload.hex())
        if urb.ep == 0 and payload:
            return Completion(-95, 0)
        stop = StopPair(self.stop, cancel)
        accepted = Accepted()
        try:
            with self.locks[key]:
                self.check(stop)
                if urb.ep == 0:
                    self.control(urb, stop, accepted)
                elif urb.direction:
                    self.receive(urb, stop, accepted.received)
                else:
                    self.send(urb, payload, stop, accepted)
            status = -121 if urb.flags & 1 and accepted.count < urb.length else 0
        except (Stalled, ActualControlStall):
            status = -32
        except PacketOverflow:
            status = -75
        except NativeRequestTimeout as exc:
            # Local endpoint waits have an exact accepted count. Keep the
            # lease for host recovery. A wire timeout is terminal below.
            status = -110
            self.record(
                "native_URB_request_timeout",
                seq=urb.seq,
                error=str(exc),
                known_accepted=accepted.count,
                lease_retained=True,
                status=status,
            )
        except Cancelled:
            if urb.ep == 0:
                self.abort_lease()
            status = -104
        except Exception as exc:
            self.abort_lease()
            self.record(
                "native_URB_terminal_fault",
                seq=urb.seq,
                error=f"{type(exc).__name__}: {exc}",
                known_accepted=accepted.count,
            )
            status = -5
        result = Completion(status, accepted.count, bytes(accepted.received))
        digest = None
        if self.diagnostics:
            confirmed = result.data if urb.direction else memoryview(payload)[: accepted.count]
            digest = hashlib.sha256(confirmed).hexdigest()
        self.record(
            "native_URB_result",
            seq=urb.seq,
            ep=urb.ep,
            direction=urb.direction,
            status=status,
            requested=urb.length,
            actual=accepted.count,
            payload_sha256=digest,
        )
        if self.timing_path and self.timing_rows < 4096:
            self.record_timing(urb, result, time.perf_counter() - transfer_start)
        return result

    def record_timing(self, urb, result, elapsed):
        row = dict(
            wall_time=time.time(),
            seq=urb.seq,
            ep=urb.ep,
            direction=urb.direction,
            requested=urb.length,
            actual=result.actual,
            status=result.status,
            transfer_s=elapsed,
            nak_retries_total=self.nak_retries,
            nak_wait_s_total=self.nak_wait_s,
            rpc_cumulative=self.wire.timing_snapshot(),
        )
        with self.timing_lock:
            if self.timing_rows >= 4096 or not self.timing_path:
                return
            try:
                with open(self.timing_path, "a", encoding="utf-8") as sink:
                    sink.write(json.dumps(row) + "\n")
                self.timing_rows += 1
            except OSError as exc:
                self.timing_path = None
                self.record("native_timing_disabled", error=str(exc))
