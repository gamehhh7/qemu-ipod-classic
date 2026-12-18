"""One actual native reset, current BQL receiver facts, no timestamp lottery.
Every phase is bounded; a failed/late pulse is never extended or retried.
No guest arm, RAM, PC, UI, IRQ, descriptor or completion synthesis.
"""

import json
import os
import socket
import struct
import sys
import threading
import time
from pathlib import Path

from bounded_records import BoundedRecords
from controller_ops import Capability, Op, supports_native
from controller_wire import (
    IDENTITY,
    PORT,
    Wire,
    native_info_eligibility,
)
from host_cadence import HostCadence
from host_trace import HostTrace
from identity_walk import IdentityWalk

sys.path.insert(0, str(Path(__file__).resolve().parent / "frontend"))
from native_backend import NativeBackend
from usbip_server import LoopbackServer


def read_state(wire):
    status, raw = wire.call(Op.LINK_SNAPSHOT)
    if status or len(raw) != 64:
        raise RuntimeError("atomic state envelope")
    values = struct.unpack("<8I4Q", raw)
    row = dict(
        zip(
            (
                "version",
                "vbus",
                "reset",
                "host_mode",
                "dctl",
                "pcgcctl",
                "receiver_available",
                "soft_qualified",
                "vns",
                "asserted_ns",
                "released_ns",
                "last_ns",
            ),
            values,
            strict=True,
        )
    )
    row["raw_hex"] = raw.hex()
    if row["version"] != 2:
        raise RuntimeError("atomic state version")
    return row


def eligible(row):
    return (
        row["vbus"] == 1
        and row["reset"] == 0
        and row["host_mode"] == 0
        and row["receiver_available"] == 1
        and row["soft_qualified"] == 1
        and not row["dctl"] & 2
    )


class StableReceiver:
    """Require100ms continuous qualified virtual bus time before one reset.
    Ineligible receiver or backwards time breaks the interval; it never
    changes the guest or manufactures an attach indication.
    """

    def __init__(self):
        self.start = None
        self.last = None

    def update(self, row):
        now = row["vns"]
        if not eligible(row) or (self.last is not None and now < self.last):
            self.start = None
            self.last = now
            return False
        self.last = now
        if self.start is None:
            self.start = now
        return now - self.start >= 100_000_000


class Producer:
    def __init__(self, run_dir, port=PORT, trigger_timeout=60.0, *, local_dock=None):
        self.run_dir = Path(run_dir)
        self.trace = HostTrace(self.run_dir / "qemu.log")
        self.port = port
        self.trigger_timeout = trigger_timeout
        self.local_dock = local_dock
        self.stop_event = threading.Event()
        self.active_socket = None
        diagnostics = os.environ.get("CLASSIC7_DIAGNOSTICS") == "1"
        stream = (self.run_dir / "HOST-TRACE.jsonl").open(
            "w", encoding="utf-8", newline="\n", buffering=65536
        )
        self.journal = BoundedRecords(
            stream,
            raw_stream_limit=None if diagnostics else 512,
            semantic_limit=20000 if diagnostics else 4096,
            byte_limit=(16 if diagnostics else 2) * 1024 * 1024,
        )
        self.cable_event = threading.Event()
        self.thread = None
        self.cable_fact = None
        self.result = {
            "status": "not_started",
            "physical_attach_claimed": False,
            "attempts": 0,
            "edge_requests": 0,
            "usb_token_transactions": 0,
            "events": [],
            "timing_semantics": "controller virtual time determines reset and recovery",
        }

    def record(self, kind, **kw):
        self.journal.add(kind, wall_monotonic=time.monotonic(), **kw)

    def start(self):
        self.thread = threading.Thread(target=self.run, name="host-reset-producer", daemon=True)
        self.thread.start()

    def cable_connected(self, fact):
        if self.cable_fact is not None:
            raise RuntimeError("duplicate cable notification")
        if fact.get("readback") is not True:
            raise RuntimeError("cable readback missing")
        self.cable_fact = {**fact, "notified_monotonic": time.monotonic()}
        self.cable_event.set()

    def stop(self):
        self.stop_event.set()
        if self.thread:
            self.thread.join(timeout=2.0)
        if self.thread and self.thread.is_alive():
            self.result["stop_incomplete"] = True

    def abort_connection(self):
        sock = self.active_socket
        if sock:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                sock.close()
            except OSError:
                pass

    def persist(self):
        self.result.update(
            finished_wall_monotonic=time.monotonic(),
            last_trace_virtual_ns=self.trace.latest_vns,
            trigger_wait_bound_s=self.trigger_timeout,
        )
        out = dict(self.result)
        out["events"], out["journal_summary"] = self.journal.snapshot()
        (self.run_dir / "HOST-RESET-RESULT.json").write_text(
            json.dumps(out, indent=2) + "\n", encoding="utf8"
        )

    def _wait_for_receiver(self, wire):
        until = time.monotonic() + self.trigger_timeout
        polls = 0
        while not self.stop_event.is_set() and time.monotonic() < until and polls < 181:
            polls += 1
            state = read_state(wire)
            self.result["last_live_state"] = state
            if eligible(state):
                break
            self.stop_event.wait(0.5)
        else:
            self.result.update(status="unsupported_current_receiver", live_polls=polls)
            return False
        stable = StableReceiver()
        debounce = []
        deadline = time.monotonic() + 2.5
        while time.monotonic() < deadline and not self.stop_event.is_set():
            state = read_state(wire)
            debounce.append(state)
            if stable.update(state):
                break
            self.stop_event.wait(0.025)
        else:
            self.result.update(status="unsupported_unstable_receiver_no_reset", debounce=debounce)
            return False
        self.result["debounce"] = {
            "minimum_virtual_ns": 100_000_000,
            "first_qualified_ns": stable.start,
            "last_ns": state["vns"],
            "samples": debounce,
            "basis": "USB2 attach debounce100ms; Linux hub.c HUB_DEBOUNCE_STABLE100",
            "source": "https://github.com/torvalds/linux/blob/master/drivers/usb/core/hub.c",
        }
        self.result.update(live_polls=polls, trigger_live_before_open=state)
        return True

    def _reset_port(self, wire, serial, token):
        state = read_state(wire)
        self.result["trigger_live_before_assert"] = state
        if not eligible(state):
            self.result["status"] = "unsupported_changed_receiver"
            return False
        if self.stop_event.is_set():
            self.result["status"] = "cancelled_before_assert"
            return False
        wire.deadline = time.monotonic() + 4
        self.result["attempts"] = 1
        self.result["pulse_start_requests"] = 1
        self.result["port_model"] = "root_port_target60ms_min50ms_USB2_7.1.7.5"
        st, raw = wire.call(Op.RESET_PULSE, struct.pack("<QQQQ", serial, token, 1, 60_000_000))
        if st or len(raw) != 32:
            raise RuntimeError("timed reset refused/uncertain; no retry")
        a = struct.unpack("<IIQQQ", raw)
        if (a[0], a[1], a[2], a[4]) != (0, 1, 1, 60_000_000):
            raise RuntimeError("timed reset shape")
        self.result["assert_response_vns"] = a[3]
        # Poll facts only. A controller virtual timer supplies one release.
        for _ in range(100):
            state = read_state(wire)
            if state["released_ns"]:
                break
            if self.stop_event.wait(0.002):
                raise RuntimeError("cancel during reset")
        else:
            raise RuntimeError("timed release absent; no compensating pulse")
        self.result["edge_requests"] = 2
        # Wall time is not guest bus time under icount. Schedule the first
        # transaction after the actual USB reset recovery interval, rather
        # than rejecting a healthy bus because wall15ms advanced guest9ms.
        # This is the same pulse, without a compensating reset or gate cut.
        released = state["released_ns"]
        asserted = state["asserted_ns"]
        recovery_deadline = time.monotonic() + 1
        recovery_polls = 0
        while state["vns"] - released < 10_000_000:
            if self.stop_event.wait(0.001):
                raise RuntimeError("cancel during reset recovery")
            if time.monotonic() >= recovery_deadline:
                raise RuntimeError("virtual reset recovery clock stalled; no retry")
            state = read_state(wire)
            recovery_polls += 1
            if (
                state["released_ns"] != released
                or state["asserted_ns"] != asserted
                or not eligible(state)
            ):
                raise RuntimeError("actual bus changed during reset recovery")
        state = read_state(wire)
        self.result["actual_controller_after_reset"] = state
        self.result["recovery_schedule"] = {
            "basis": "actual virtual USB clock",
            "minimum_ns": 10_000_000,
            "polls": recovery_polls,
            "new_reset_sent": False,
        }
        pulse = state["released_ns"] - state["asserted_ns"]
        recovery = state["vns"] - state["released_ns"]
        self.result.update(actual_pulse_ns=pulse, actual_recovery_ns=recovery)
        if not 50_000_000 <= pulse <= 100_000_000 or recovery < 10_000_000 or state["reset"]:
            raise RuntimeError("controller measured pulse/recovery outside bound")
        return True

    def run(self):
        sock = wire = usbip = None
        try:
            self.result.update(
                status="waiting_cable",
                qualification="controller current-state BQL gate; snapshots are facts, OPEN does not indicate attachment",
            )
            while not self.stop_event.is_set() and not self.cable_event.wait(0.05):
                pass
            if self.stop_event.is_set():
                self.result["status"] = "cancelled_no_cable"
                return
            self.result["cable_fact"] = self.cable_fact
            self.trace.refresh()
            if self.trace.port != self.port:
                self.result["status"] = "unsupported_no_listener_evidence"
                return
            sock = socket.create_connection(("127.0.0.1", self.port), timeout=0.5)
            self.active_socket = sock
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            wire = Wire(sock, self.record, time.monotonic() + self.trigger_timeout + 10)
            st, raw = wire.call(Op.HELLO)
            if st or len(raw) != 32:
                raise RuntimeError("HELLO envelope")
            version, caps, identity = struct.unpack_from("<IIQ", raw)
            if version != 2 or identity != IDENTITY or not supports_native(caps):
                raise RuntimeError("mode/capability mismatch")
            st, raw = wire.call(Op.NATIVE_INFO)
            if st:
                raise RuntimeError("native info refused")
            info, reasons = native_info_eligibility(raw)
            self.result["native_info_before_open"] = info
            if reasons:
                raise RuntimeError("native line snapshot refused: " + str(reasons))
            if not self._wait_for_receiver(wire):
                return
            st, raw = wire.call(Op.OPEN, struct.pack("<Q", IDENTITY))
            if st or len(raw) != 32:
                raise RuntimeError("OPEN failed")
            serial, identity, token, min_ns = struct.unpack("<QQQQ", raw)
            if identity != IDENTITY or not serial or not token or min_ns != 10_000_000:
                raise RuntimeError("lease contract")
            self.result["lease"] = {"serial": serial, "token": token, "min_ns": min_ns}
            if not self._reset_port(wire, serial, token):
                return
            wire.deadline = time.monotonic() + 20
            cadence = HostCadence()
            walk = IdentityWalk(wire, serial, token, self.stop_event, cadence=cadence)
            self.result["native_control"] = walk.run()
            self.result["usb_token_transactions"] = sum(
                int(c.get("setup_accepted", False))
                + int(c.get("packet_observed", False))
                + int(c.get("status_out_committed", False))
                for c in self.result["native_control"]["controls"]
            )
            identity = self.result["native_control"]
            ready = identity["status"] == "actual_identity_ready_for_single_Windows_owner"
            if self.local_dock is not None:
                if not ready:
                    raise RuntimeError("Guest USB descriptors not available")
                # A local dock never starts a USB/IP listener or hands ownership
                # to Windows. Use only the device's advertised configuration.
                self.result["local_dock"] = self.local_dock(walk, identity)
            elif ready:
                config = bytes.fromhex(
                    self.result["native_control"]["configuration_descriptor"]["raw_hex"]
                )
                current = self.result["native_control"]["current_configuration"]
                backend = NativeBackend(
                    wire,
                    serial,
                    token,
                    self.stop_event,
                    bytes.fromhex(self.result["native_control"]["device_descriptor"]["raw_hex"]),
                    config,
                    self.record,
                    initial_out_sequence=0,
                    configuration_value=current,
                    control_cadence=cadence,
                    batch_out=bool(caps & Capability.BULK_OUT_BATCH),
                    batch_in=bool(caps & Capability.BULK_IN_BATCH),
                    large_batch=bool(caps & Capability.BATCH_64K),
                )
                usbip = LoopbackServer(
                    backend, self.record, continuous=getattr(self, "desktop_continuous", False)
                )
                tcp_port = usbip.start()
                listener = {
                    "host": "127.0.0.1",
                    "port": tcp_port,
                    "busid": backend.export.busid,
                    "native_session_serial": serial,
                    "actual_device_hex": backend.device.hex(),
                    "actual_configuration_descriptor_hex": config.hex(),
                    "actual_current_configuration": current,
                    "out_sequence_handoff": 0,
                    "preflight_BOT_sent": False,
                    "preflight_SET_CONFIGURATION_sent": False,
                    "one_import_only": True,
                    "physical_device": False,
                    "Windows_success": False,
                }
                (self.run_dir / "USBIP-LISTENER.json").write_text(
                    json.dumps(listener, indent=2), encoding="utf-8"
                )
                self.result.update(
                    USBIP_listener=listener,
                    status="actual_identity_exported_waiting_single_Windows_owner",
                )
                self.persist()
                callback = getattr(self, "on_export", None)
                if callback:
                    callback(listener)
                while not self.stop_event.wait(0.1):
                    pass
            if usbip:
                usbip.close()
                usbip = None
            wire.deadline = time.monotonic() + 2
            st, raw = wire.call(Op.CLOSE)
            if st or len(raw) != 8 or struct.unpack("<Q", raw)[0] != serial:
                raise RuntimeError("CLOSE shape")
            self.result["status"] = "qualified_modeled_reset_input_observed"
            self.result["acceptance_limit"] = (
                "actual controller-derived reset facts/control packets only; UI/USBIP/Windows still require separate observation"
            )
        except Exception as exc:
            self.result.update(status="failed_no_retry", error=f"{type(exc).__name__}: {exc}")
            print("USB: 连接失败：" + str(exc), flush=True)
        finally:
            if usbip:
                usbip.close()
            if sock:
                try:
                    sock.close()  # abort on uncertain input; never compensate or retry
                except OSError:
                    pass
            self.active_socket = None
            try:
                self.trace.refresh()
                token = self.result.get("lease", {}).get("token")
                self.result["raw_log_edges"] = [
                    x for x in self.trace.hostbus if x["token"] == str(token)
                ]
            except Exception as exc:
                self.result["raw_log_error"] = str(exc)
            self.persist()
