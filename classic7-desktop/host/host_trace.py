"""Stream only the native-listener fact and the bus edges needed at close."""

import re
from pathlib import Path

MAX_LOG_BYTES = 16 * 1024 * 1024
LISTENER = re.compile(rb"^native-host: listening on 127\.0\.0\.1:(\d+)\b")
VNS = re.compile(rb"\bvns=(\d+)\b")


class HostTrace:
    def __init__(self, path):
        self.path = Path(path)
        self.offset = self.line = 0
        self.latest_vns = None
        self.port = None
        self.hostbus = []

    def refresh(self):
        if not self.path.exists():
            return
        size = self.path.stat().st_size
        if size > MAX_LOG_BYTES:
            raise RuntimeError("QEMU log exceeds configured limit")
        if size < self.offset:
            raise RuntimeError("log truncated/replaced")
        with self.path.open("rb") as f:
            f.seek(self.offset)
            while self.offset < size:
                raw = f.readline(min(65537, size - self.offset))
                if len(raw) > 65536:
                    raise RuntimeError("QEMU log line exceeds limit")
                if not raw.endswith(b"\n"):
                    break
                self.consume(raw.removeprefix(b"\xef\xbb\xbf") if self.offset == 0 else raw)
                self.offset += len(raw)
                self.line += 1

    def consume(self, raw):
        if b"vns=" in raw:
            match = VNS.search(raw)
            if match:
                self.latest_vns = max(self.latest_vns or 0, int(match[1]))
        if raw.startswith(b"native-host:"):
            listener = LISTENER.match(raw)
            if listener and b"mode=native" in raw:
                self.port = int(listener[1])
        if raw.startswith(b"HOSTBUS "):
            fields = dict(re.findall(r"(\w+)=([^\s]+)", raw.decode("utf8", errors="replace")))
            if "seq" in fields and "token" in fields:
                self.hostbus.append({**fields, "line": self.line})
