"""Lifecycle checks with synthetic clocks, partial log writes and a fake USBip CLI."""

import io
import struct
import subprocess
import tempfile
import threading
import time
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

import desktop_host
from bounded_records import BoundedRecords
from controller_wire import HEADER, MAGIC, VERSION, Wire
from host_trace import HostTrace
from reset_producer import Producer, StableReceiver, read_state
from windows_session import WindowsSession


def state(now, asserted=0, released=0, receiver=1):
    return (0, struct.pack("<8I4Q", 2, 1, 0, 0, 0, 0, receiver, 1, now, asserted, released, now))


class SessionTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)

    def test_local_dock_echoes_only_its_request_and_releases_the_session(self):
        commands = (
            '{"cable":true,"save_preferences":true,"dock_id":"first"}\n'
            '{"cable":true,"save_preferences":true,"dock_id":"retry"}\n'
            '{"cable":true,"save_preferences":true}\n'
        )
        output = io.StringIO()
        owners = [Mock(thread=None) for _ in range(3)]
        for owner, ok in zip(owners, (True, False, True), strict=True):
            owner.result = {"status": "qualified_modeled_reset_input_observed" if ok else "failed"}
        with (
            patch("sys.stdin", io.StringIO(commands)),
            patch("sys.stdout", output),
            patch("sys.argv", ["host", str(self.root), "49150"]),
            patch("desktop_host.Producer", side_effect=owners),
            patch("desktop_host.WindowsSession") as windows,
        ):
            desktop_host.main()
        windows.assert_not_called()
        self.assertEqual(
            output.getvalue().splitlines(),
            ["C7_DOCK_OK first", "C7_DOCK_FAILED retry", "C7_DOCK_OK"],
        )
        for owner in owners:
            owner.stop.assert_called_once()
            owner.journal.sink.close.assert_called_once()

    def test_tail_tracks_only_complete_records(self):
        path = self.root / "log"
        trace = HostTrace(path)
        first = b"\xef\xbb\xbfnative-host: listening on 127.0.0.1:4608 identity=0x11 mode=native"
        path.write_bytes(first)
        trace.refresh()
        self.assertIsNone(trace.port)
        with path.open("ab") as f:
            f.write(b"\nHOSTBUS token=5 seq=2 vns=39\nHOSTBUS seq=3")
        trace.refresh()
        trace.refresh()
        self.assertEqual((trace.port, trace.latest_vns, len(trace.hostbus)), (4608, 39, 1))
        with path.open("ab") as f:
            f.write(b" token=5 vns=43\nunrelated vns=11\n")
        trace.refresh()
        self.assertEqual((trace.latest_vns, len(trace.hostbus)), (43, 2))
        path.write_bytes(b"oops")
        with self.assertRaisesRegex(RuntimeError, "truncated"):
            trace.refresh()

    def test_log_size_limit(self):
        path = self.root / "log"
        path.write_bytes(bytes(65537))
        with self.assertRaisesRegex(RuntimeError, "line exceeds"):
            HostTrace(path).refresh()

    def test_qualified_time_must_be_contiguous(self):
        stable = StableReceiver()
        wire = Mock()
        for ns, valid, expected in [
            (1, 1, False),
            (100000000, 1, False),
            (100000001, 1, True),
            (200000000, 0, False),
            (333000000, 1, False),
            (123000000, 1, False),
            (124000000, 1, False),
            (224000000, 1, True),
        ]:
            wire.call.return_value = state(ns, receiver=valid)
            self.assertEqual(stable.update(read_state(wire)), expected)

    def producer(self):
        p = Producer(self.root)
        self.addCleanup(p.journal.sink.close)
        return p

    def test_reset_pulse_needs_recovery_and_never_repeats(self):
        p = self.producer()
        wire = Mock()
        wire.call.side_effect = [
            state(101),
            (0, struct.pack("<IIQQQ", 0, 1, 1, 102, 60000000)),
            state(61000102, 102, 60000102),
            state(70000102, 102, 60000102),
            state(71000102, 102, 60000102),
        ]
        self.assertTrue(p._reset_port(wire, 42, 100))
        self.assertEqual(p.result["actual_pulse_ns"], 60000000)
        self.assertEqual(p.result["actual_recovery_ns"], 11000000)
        self.assertEqual(
            [x.args for x in wire.call.call_args_list if x.args[0] == 0x38],
            [(0x38, struct.pack("<QQQQ", 42, 100, 1, 60000000))],
        )

    def test_lost_reset_reply_is_terminal(self):
        p = self.producer()
        wire = Mock()
        wire.call.side_effect = [state(101), (1, b"")]
        with self.assertRaisesRegex(RuntimeError, "no retry"):
            p._reset_port(wire, 42, 100)
        self.assertEqual(wire.call.call_count, 2)

    def test_detach_only_owned_port_with_unwritable_diagnostics(self):
        s = WindowsSession(self.root / "missing", threading.Event())
        s.cli = self.root / "fake.exe"
        s.cli.touch()
        listener = dict(host="127.0.0.1", busid="1-1", one_import_only=True, port=45117)
        mock_results = [
            subprocess.CompletedProcess([], 0, "8\n", ""),
            subprocess.CompletedProcess([], 0, "", ""),
        ]
        with (
            patch("subprocess.run", side_effect=mock_results) as run,
            patch("sys.stderr", io.StringIO()),
            patch("sys.stdout", io.StringIO()),
        ):
            s.open(listener)
            self.assertEqual(s.port, 8)
            with self.assertRaisesRegex(RuntimeError, "already owns"):
                s.open(listener)
            self.assertEqual(s.port, 8)
            s.close()
            s.close()
            self.assertEqual(run.call_count, 2)
            self.assertEqual(run.call_args.args[0][1:], ["detach", "--port", "8"])

    def test_bad_listener_never_executes_the_driver(self):
        session = WindowsSession(self.root, threading.Event())
        listener = dict(host="127.0.0.1", busid="1-1", one_import_only=True, port=45117)
        with patch("subprocess.run") as run:
            for value in (0, -1, True, 65536, "45117"):
                with self.assertRaisesRegex(RuntimeError, "non-owned"):
                    session.open(dict(listener, port=value))
            session.close()
            run.assert_not_called()

    def test_failed_import_cannot_trigger_detach(self):
        with patch("subprocess.run") as run:
            s = WindowsSession(self.root, threading.Event())
            s.cli = self.root / "fake.exe"
            s.cli.touch()
            run.return_value = subprocess.CompletedProcess([], 0, "bad", "")
            with self.assertRaisesRegex(RuntimeError, "import failed"):
                s.open(dict(host="127.0.0.1", busid="1-1", one_import_only=True, port=45117))
            s.close()
            self.assertEqual(run.call_count, 1)

    def test_logging_failure_cannot_prevent_completion(self):
        sink = Mock()
        sink.write.side_effect = OSError("no disk space")
        journal = BoundedRecords(sink)
        journal.add("request")
        journal.add("native_URB_result", actual=13)
        rows, info = journal.snapshot()
        self.assertEqual(rows[-1]["actual"], 13)
        self.assertEqual(info["stream_dropped"], 2)
        self.assertIn("no disk space", info["stream_error"])

    def test_oversized_batch_reply_is_rejected_before_reading_data(self):
        sock = Mock()
        sock.recv.return_value = HEADER.pack(MAGIC, VERSION, 0x3C, 0, 0, 24 + 1025)
        wire = Wire(sock, Mock(), time.monotonic() + 5)
        with self.assertRaisesRegex(RuntimeError, "envelope"):
            wire.call(0x3C, struct.pack("<QQII", 1, 1, 3, 1024))
        self.assertEqual(sock.recv.call_count, 1)

    def test_batch_bounds_checked_before_send(self):
        sock = Mock()
        wire = Wire(sock, Mock(), time.monotonic() + 5)
        for op, body in (
            [(0x3C, b""), (0x3B, bytes(32))]
            + [
                (0x3C, struct.pack("<QQII", 1, 2, ep, n))
                for ep, n in [(0, 1024), (16, 1024), (3, 512), (3, 513), (3, 1025), (3, 66048)]
            ]
            + [
                (0x3B, struct.pack("<QQIIQ", 1, 2, 3, 1024, seq) + bytes(n))
                for seq, n in [(0, 1024), (1, 1025), (1, 1023)]
            ]
        ):
            with self.assertRaises(ValueError):
                wire.call(op, body)
        sock.sendall.assert_not_called()

    def test_fragmented_reply_and_deadline(self):
        sock = Mock()
        header = HEADER.pack(MAGIC, VERSION, 0x37, 0, 0, 4)
        sock.recv.side_effect = [header[:5], header[5:], b"a", b"bc", b"d"]
        wire = Wire(sock, Mock(), time.monotonic() + 2)
        self.assertEqual(wire.call(0x37), (0, b"abcd"))
        wire.deadline = time.monotonic() - 1
        with self.assertRaises(TimeoutError):
            wire.call(0x37)
        sock.sendall.assert_called_once()
