"""Bounded in-memory summaries and JSONL for one virtual USB session."""

import json
import threading
from collections import Counter


class BoundedRecords:
    def __init__(
        self,
        sink,
        raw_limit=512,
        semantic_limit=20000,
        byte_limit=16 * 1024 * 1024,
        raw_stream_limit=None,
    ):
        self.sink = sink
        self.raw_limit = raw_limit
        self.semantic_limit = semantic_limit
        self.byte_limit = byte_limit
        self.raw_stream_limit = raw_stream_limit
        self.lock = threading.Lock()
        self.rows = []
        self.counts = Counter()
        self.total = self.bytes = self.stream_dropped = 0
        self.raw = self.semantic = 0
        self.raw_dropped = self.semantic_dropped = 0
        self.raw_stream_seen = self.raw_stream_skipped = 0
        self.write_error = None

    def add(self, kind, **kw):
        with self.lock:
            self.total += 1
            self.counts[kind] += 1
            raw = kind in ("request", "response")
            retain = self.raw < self.raw_limit if raw else self.semantic < self.semantic_limit
            if retain:
                self.rows.append({"kind": kind, **kw})
                if raw:
                    self.raw += 1
                else:
                    self.semantic += 1
            elif raw:
                self.raw_dropped += 1
            else:
                self.semantic_dropped += 1

            if raw:
                self.raw_stream_seen += 1
                if (
                    self.raw_stream_limit is not None
                    and self.raw_stream_seen > self.raw_stream_limit
                ):
                    self.raw_stream_skipped += 1
                    return
            if self.write_error is not None or self.bytes >= self.byte_limit:
                self.stream_dropped += 1
                return
            row = self.rows[-1] if retain else {"kind": kind, **kw}
            # ensure_ascii gives a one-to-one byte count. The file is opened
            # with explicit LF newlines to avoid Windows CRLF expansion.
            line = json.dumps(row, ensure_ascii=True, separators=(",", ":")) + "\n"
            if self.bytes + len(line) > self.byte_limit:
                self.stream_dropped += 1
                return
            try:
                self.sink.write(line)
                self.bytes += len(line)
            except OSError as exc:
                self.write_error = str(exc)
                self.stream_dropped += 1

    def snapshot(self):
        with self.lock:
            try:
                self.sink.flush()
            except OSError as exc:
                self.write_error = str(exc)
            return list(self.rows), dict(
                total_records=self.total,
                counts=dict(self.counts),
                raw_retained=self.raw,
                semantic_retained=self.semantic,
                raw_dropped_from_summary=self.raw_dropped,
                semantic_dropped_from_summary=self.semantic_dropped,
                stream_bytes=self.bytes,
                stream_byte_limit=self.byte_limit,
                stream_dropped=self.stream_dropped,
                raw_stream_skipped_by_daily_policy=self.raw_stream_skipped,
                stream_error=self.write_error,
                capacity_never_changes_USB_effects=True,
                all_stream_records_retained=not (
                    self.stream_dropped or self.raw_stream_skipped or self.write_error
                ),
            )
