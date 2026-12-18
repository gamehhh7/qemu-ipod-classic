"""Move ordinary SQLite WAL checkpoint work off the emulated ATA path.

The writer still commits every command with synchronous=FULL. A separate
connection can copy committed pages back to the database while later commands
run. It never owns a sector transaction or changes the point of acknowledgement.
"""

import sqlite3
import sys
import threading
from contextlib import closing

# Approximate 2 MiB of 512-byte sector changes, with a synchronous SQLite
# fallback after 4096 pages (16 MiB at the standard 4 KiB page size).
SECTOR_INTERVAL = 4096
FALLBACK_PAGES = 4096
QUIET_SECONDS = 1.0


class Checkpointer:
    def __init__(self, path, writer):
        self.path = path
        self.wake = threading.Event()
        self.stopping = threading.Event()
        self.last_changes = writer.total_changes
        self.next_at = self.last_changes + SECTOR_INTERVAL
        self.thread = threading.Thread(target=self.run, name="classic7-checkpoint", daemon=True)
        self.thread.start()
        try:
            writer.execute(f"PRAGMA wal_autocheckpoint={FALLBACK_PAGES}").fetchone()
        except BaseException:
            self.close()
            raise

    def committed(self, total_changes):
        # Multiple requests coalesce while a checkpoint is already in progress.
        if total_changes == self.last_changes:
            return
        self.last_changes = total_changes
        self.wake.set()

    def run(self):
        try:
            with closing(
                sqlite3.connect(
                    self.path.as_uri() + "?mode=rw", uri=True, timeout=0, isolation_level=None
                )
            ) as db:
                db.execute("PRAGMA synchronous=FULL")
                while True:
                    self.wake.wait()
                    self.wake.clear()
                    if self.stopping.is_set():
                        return
                    # On slower disks a concurrent copy can starve the writer's
                    # next durable flush. Wait for a quiet period after a burst.
                    if self.last_changes < self.next_at:
                        continue
                    while self.wake.wait(QUIET_SECONDS):
                        if self.stopping.is_set():
                            return
                        self.wake.clear()
                    if self.stopping.is_set():
                        return
                    before = self.last_changes
                    # A partial checkpoint can continue on the next signal.
                    busy, frames, done = db.execute("PRAGMA wal_checkpoint(PASSIVE)").fetchone()
                    if not busy and done == frames:
                        self.next_at = before + SECTOR_INTERVAL
        except sqlite3.Error as exc:
            # An unavailable worker cannot turn a durable commit into a failed
            # guest command. The writer still has its SQLite checkpoint policy.
            print(f"Background WAL checkpoint stopped: {exc}", file=sys.stderr, flush=True)

    def close(self):
        self.stopping.set()
        self.wake.set()
        self.thread.join()
