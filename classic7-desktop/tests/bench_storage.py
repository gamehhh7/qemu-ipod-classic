"""Real R3 loopback, generated media only. No user disk, USB or firmware launch."""

import base64
import ctypes
import json
import os
import socket
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from collections import deque
from pathlib import Path


class Counters(ctypes.Structure):
    _fields_ = [("cb", ctypes.c_uint32), ("faults", ctypes.c_uint32)] + [
        (n, ctypes.c_size_t)
        for n in ("peak_rss", "rss", "a", "b", "c", "d", "pagefile", "peak", "private")
    ]


def private(proc):
    mem = Counters()
    mem.cb = ctypes.sizeof(mem)
    if not ctypes.windll.psapi.GetProcessMemoryInfo(
        ctypes.c_void_p(int(proc._handle)), ctypes.byref(mem), mem.cb
    ):
        raise ctypes.WinError()
    return mem.private


def bench(root, folder, count=160, sectors=128):
    image = folder / "seed.img"
    data = bytes((i * 101 + i // 512) % 256 for i in range(sectors * 512))
    image.write_bytes(b"A" * 512 + data + b"Z" * 512)
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]
    env = dict(
        os.environ,
        CLASSIC7_OVERLAY=str(folder / "cow.sqlite3"),
        HIGH_LBA_IPC_LOG=str(folder / "guest-ipc.jsonl"),
        CLASSIC7_DIAGNOSTICS="0",
        CLASSIC7_PROFILE_COMMANDS="0",
    )
    env.pop("CLASSIC7_VIRTUAL_DISK_JSON", None)
    errors = deque(maxlen=5)
    ready = threading.Event()
    proc = subprocess.Popen(
        [
            sys.executable,
            "-u",
            "-B",
            str(root / "storage/backend_persistent.py"),
            "--tcp",
            f"127.0.0.1:{port}",
            "--image",
            str(image),
            "--firmware-profile",
            "stock15",
        ],
        env=env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        text=True,
    )

    def drain():
        for line in proc.stderr:
            errors.append(line)
            if "IPC server (text protocol)" in line:
                ready.set()
        ready.set()

    thr = threading.Thread(target=drain)
    thr.start()
    result = {}
    try:
        if not ready.wait(20):
            raise RuntimeError("timeout")
        with (
            socket.create_connection(("127.0.0.1", port), timeout=15) as sock,
            sock.makefile("rwb") as io,
        ):
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

            def cmd(s):
                io.write(s + b"\n")
                io.flush()
                line = io.readline()
                if not line:
                    raise EOFError()
                return line

            read = ("TASKFILE 200 0 %d 1 0 0 0 0 0 64 0 -" % sectors).encode()
            write = ("TASKFILE 202 0 %d 1 0 0 0 0 0 64 %d " % (sectors, len(data))).encode()
            if base64.b64decode(cmd(read).split()[8]) != data:
                raise ValueError("base read")
            newdata = bytes(255 - i for i in data)
            if not cmd(write + b"-").startswith(b"RESULT 88 "):
                raise ValueError("WRITE begin")
            if not cmd(write + base64.b64encode(newdata)).startswith(b"RESULT 80 "):
                raise ValueError("WRITE data")
            expected = cmd(read)
            if base64.b64decode(expected.split()[8]) != newdata:
                raise ValueError("wrong data")
            for _ in range(16):
                if cmd(read) != expected:
                    raise ValueError("warmup")
            start = private(proc)
            t0 = time.perf_counter()
            samples = []
            for _ in range(count):
                t = time.perf_counter()
                if cmd(read) != expected:
                    raise ValueError("different result")
                samples.append(time.perf_counter() - t)
            result = dict(
                reads=count,
                bytes_per_read=len(data),
                elapsed_s=time.perf_counter() - t0,
                median_ms=statistics.median(samples) * 1000,
                p95_ms=sorted(samples)[int(0.95 * len(samples))] * 1000,
                private_growth=private(proc) - start,
            )
            if cmd(b"SHUTDOWN").strip() != b"BYE":
                raise ValueError("shutdown")
        if proc.wait(timeout=5):
            raise RuntimeError("exit")
        result["log_bytes"] = (folder / "guest-ipc.jsonl").stat().st_size
        return result
    except Exception:
        print("".join(errors)[-1300:], file=sys.stderr)
        raise
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        thr.join(3)
        proc.stderr.close()


if __name__ == "__main__":
    import argparse

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reads", type=int, default=256)
    parser.add_argument("--sectors", type=int, default=128)
    parser.add_argument("--temp", type=Path)
    args = parser.parse_args()
    if not 1 <= args.reads <= 100000 or not 1 <= args.sectors <= 255:
        parser.error("Expected 1..100000 reads of 1..255 sectors")
    with tempfile.TemporaryDirectory(dir=args.temp) as tmp:
        print(
            json.dumps(
                bench(Path(__file__).resolve().parents[1], Path(tmp), args.reads, args.sectors)
            )
        )
