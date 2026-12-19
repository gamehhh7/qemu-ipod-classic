"""ATA sector overlay. The base image is read-only, with one writer per overlay.

The FC1307 router describes a contiguous read before requesting individual
sectors. Fetch those rows together, but only for the life of this transaction.
"""

import hashlib
import json
import msvcrt
import os
import sqlite3
import sys
from collections.abc import MutableMapping
from pathlib import Path

from wal_checkpoint import Checkpointer

SECTOR = 512
ZERO = bytes(SECTOR)
MAX_PREFETCH = 256
# Bound the multi-row UPSERT separately from the read window. Larger SQL
# statements are slower in the bundled Windows SQLite (see bench_commit.py).
MAX_WRITE_BATCH = 64
MAX_TRANSFER = 4096
READ_RANGE = "SELECT lba, data FROM sectors WHERE lba >= ? AND lba < ? ORDER BY lba"
UPSERT = " ON CONFLICT(lba) DO UPDATE SET data=excluded.data WHERE data <> excluded.data"


def sector_count(db):
    """Read the exact count without keeping the full overlay mapped.

    SQLite on 64-bit Windows otherwise reads every B-tree page with a
    separate system call. The map is file-backed, bounded and used only for
    this query. Restore the connection's previous setting before ATA I/O.
    No extra index, trigger or stale count cache is stored on the user disk.
    """
    sql = "SELECT count(*) FROM sectors"
    if sys.maxsize <= 2**32:
        return db.execute(sql).fetchone()[0]
    setting = db.execute("PRAGMA mmap_size").fetchone()
    if not setting:  # e.g. an in-memory database or SQLite without mmap
        return db.execute(sql).fetchone()[0]
    try:
        db.execute("PRAGMA mmap_size=2147418112").fetchone()
        return db.execute(sql).fetchone()[0]
    finally:
        db.execute(f"PRAGMA mmap_size={int(setting[0])}").fetchone()


class SectorMap(MutableMapping):
    def __init__(self, db, capacity):
        self.db = db
        self.capacity = capacity
        # Only the 8051 diagnostics need the exact row count. Opening a
        # portable disk should not scan the user's entire library twice.
        self.count = None
        self.invalidate()

    def invalidate(self):
        self.first = self.stop = self.limit = 0
        self.rows = {}

    def prefetch(self, first, count):
        # Never speculate past a request, a transaction, or the disk boundary.
        self.invalidate()
        if not self.db.in_transaction or count <= 1 or not 0 <= first < self.capacity:
            return
        self.limit = min(first + count, self.capacity)
        self._fill(first)

    def _fill(self, first):
        stop = min(first + MAX_PREFETCH, self.limit)
        self.rows = dict(self.db.execute(READ_RANGE, (first, stop)))
        self.first, self.stop = first, stop

    def _cached(self, lba):
        # Advance only as the router consumes the announced request. Random
        # lookups outside that range must never start speculative I/O.
        if lba == self.stop and lba < self.limit:
            self._fill(lba)
        return self.first <= lba < self.stop

    def lookup(self, lba):
        if self._cached(lba):
            return self.rows.get(lba)
        row = self.db.execute("SELECT data FROM sectors WHERE lba=?", (lba,)).fetchone()
        return row[0] if row else None

    def __getitem__(self, lba):
        data = self.lookup(lba)
        if data is None:
            raise KeyError(lba)
        return data

    def __setitem__(self, lba, data):
        if type(lba) is not int or not 0 <= lba < self.capacity or len(data) != SECTOR:
            raise ValueError("sector outside virtual disk / wrong length")
        if self.first <= lba < self.stop:
            self.invalidate()
        data = bytes(data)
        if self.count is None:
            self.db.execute("INSERT INTO sectors(lba,data) VALUES(?,?)" + UPSERT, (lba, data))
            return
        # ON CONFLICT(lba) must not swallow unrelated constraint failures.
        inserted = self.db.execute(
            "INSERT INTO sectors(lba,data) VALUES(?,?) ON CONFLICT(lba) DO NOTHING",
            (lba, data),
        ).rowcount
        if inserted:
            self.count += 1
        else:
            self.db.execute("UPDATE sectors SET data=? WHERE lba=? AND data<>?", (data, lba, data))

    def write_range(self, first, data):
        # Caller holds one write transaction across all bounded batches.
        self.invalidate()
        stop = first + len(data) // SECTOR
        if self.count is not None:
            replaced = self.db.execute(
                "SELECT count(*) FROM sectors WHERE lba >= ? AND lba < ?", (first, stop)
            ).fetchone()[0]
        for start in range(first, stop, MAX_WRITE_BATCH):
            n = min(stop - start, MAX_WRITE_BATCH)
            args = []
            for lba in range(start, start + n):
                offset = (lba - first) * SECTOR
                args.extend((lba, data[offset : offset + SECTOR]))
            values = ",".join(["(?,?)"] * n)
            self.db.execute("INSERT INTO sectors(lba,data) VALUES " + values + UPSERT, args)
        if self.count is not None:
            self.count += stop - first - replaced

    def __delitem__(self, lba):
        raise TypeError("overlay sector deletion is not a guest disk operation")

    def __contains__(self, lba):
        if type(lba) is not int:
            return False
        if self._cached(lba):
            return lba in self.rows
        return self.db.execute("SELECT 1 FROM sectors WHERE lba=?", (lba,)).fetchone() is not None

    def __len__(self):
        if self.count is None:
            self.count = sector_count(self.db)
        return self.count

    def __iter__(self):
        return (x[0] for x in self.db.execute("SELECT lba FROM sectors ORDER BY lba"))


class PersistentStore:
    """File-backed sector API shared by both storage controllers."""

    def __init__(
        self, image_path, sector_size=SECTOR, overlay=None, *, initialize=False, geometry=None
    ):
        self.db = self.lock_file = None
        self.closed = False
        self.checkpoints = None
        self.virtual_media = None
        self._saved_state = None
        try:
            if sector_size != SECTOR:
                raise ValueError("only 512-byte virtual sectors supported")
            self.sector_size = SECTOR
            self.image_path = os.path.abspath(image_path)
            self._file = open(self.image_path, "rb")
            self.image_size = os.fstat(self._file.fileno()).st_size
            if not self.image_size or self.image_size % SECTOR:
                raise ValueError("empty or unaligned disk image")
            self.image_sectors = self.image_size // SECTOR
            self.image_sha256 = None
            self._stats = dict(base_reads=0, cow_reads=0, cow_writes=0, sparse_zero_reads=0)
            self.base_image_sectors = self.image_sectors
            config = geometry or os.environ.get("CLASSIC7_VIRTUAL_DISK_JSON")
            if config:
                self._configure_geometry(Path(config))
            path = Path(overlay or os.environ["CLASSIC7_OVERLAY"]).absolute()
            if path.suffix != ".sqlite3" or path.resolve() == Path(image_path).resolve():
                raise ValueError("separate sqlite3 overlay required")
            self._open_overlay(path, initialize)
            self.overlay = str(path)
        except BaseException:
            self.close()
            raise

    def _configure_geometry(self, path):
        media = json.loads(path.read_text(encoding="utf-8-sig"))
        size, start = media["virtual_sectors_512"], media["zero_from_sector_512"]
        if (
            type(size) is not int
            or type(start) is not int
            or not 0 < start < self.base_image_sectors <= size <= 0x0FFFFFFF
        ):
            raise ValueError("invalid dedicated virtual disk geometry")
        if "portable_seed_sha256" in media:
            # A portable disk follows the exact contents of its immutable base,
            # never a drive letter. Legacy overlays remain bound to their paths.
            hasher = hashlib.sha256()
            for block in iter(lambda: self._file.read(1024 * 1024), b""):
                hasher.update(block)
            self.image_sha256 = hasher.hexdigest()
            if self.image_sha256 != media["portable_seed_sha256"]:
                raise ValueError("portable disk base has changed")
        self.image_sectors = size
        self.virtual_media = media

    def _identity(self):
        self._file.seek(0)
        head = self._file.read(SECTOR)
        self._file.seek(max(0, self.image_size - SECTOR))
        tail = self._file.read(SECTOR)
        identity = {
            "format": 1,
            "path": ("sha256:" + self.image_sha256)
            if self.image_sha256
            else os.path.normcase(self.image_path),
            "size": self.image_size,
            "sector": SECTOR,
            "head_tail_sha256": hashlib.sha256(head + tail).hexdigest(),
        }
        if self.virtual_media:
            identity.update(
                virtual_sectors_512=self.image_sectors,
                zero_from_sector_512=self.virtual_media["zero_from_sector_512"],
            )
        return json.dumps(identity, sort_keys=True)

    def _open_overlay(self, path, initialize):
        required = self.virtual_media is not None and not initialize
        if required and not path.is_file():
            raise FileNotFoundError(f"Configured disk missing, refusing to replace it: {path}")
        path.parent.mkdir(parents=True, exist_ok=True)
        self.lock_file = open(str(path) + ".lock", "a+b")
        # An empty lock file can be locked beyond EOF on Windows. Write the
        # sentinel only while the byte is ours, including first-time creation.
        self.lock_file.seek(0)
        msvcrt.locking(self.lock_file.fileno(), msvcrt.LK_NBLCK, 1)
        if not os.fstat(self.lock_file.fileno()).st_size:
            self.lock_file.write(b"0")
            self.lock_file.flush()
        if initialize and path.exists():
            raise FileExistsError(f"Refusing to reinitialize {path}")
        existing = path.exists()
        mode = "rw" if required or existing else "rwc"
        self.db = db = sqlite3.connect(
            path.as_uri() + "?mode=" + mode, uri=True, timeout=5, isolation_level=None
        )
        identity = self._identity()
        if existing or required:
            # A missing/malformed database must never silently become a new disk.
            try:
                saved = db.execute("SELECT value FROM metadata WHERE key='base'").fetchone()
                outside = db.execute(
                    "SELECT 1 FROM sectors WHERE lba>=? LIMIT 1", (self.image_sectors,)
                ).fetchone()
            except sqlite3.DatabaseError as exc:
                raise ValueError(f"Invalid overlay {path}") from exc
            if not saved or saved[0] != identity:
                raise ValueError("overlay belongs to a different base image")
            if outside:
                raise ValueError("overlay contains out-of-capacity sectors")
        if db.execute("PRAGMA journal_mode=WAL").fetchone()[0] != "wal":
            raise OSError("overlay requires SQLite WAL")
        db.execute("PRAGMA synchronous=FULL")
        if not existing:
            db.execute("BEGIN IMMEDIATE")
            db.execute("CREATE TABLE metadata(key TEXT PRIMARY KEY,value TEXT NOT NULL)")
            db.execute(
                "CREATE TABLE sectors(lba INTEGER PRIMARY KEY CHECK(lba>=0),"
                "data BLOB NOT NULL CHECK(length(data)=512))"
            )
            db.execute("INSERT INTO metadata(key,value) VALUES('base',?)", (identity,))
            db.execute("COMMIT")
        self._cow = SectorMap(db, self.image_sectors)

    def enable_checkpoints(self):
        if self.checkpoints is None:
            try:
                self.checkpoints = Checkpointer(Path(self.overlay), self.db)
            except (OSError, RuntimeError, sqlite3.Error) as exc:
                # SQLite's own synchronous checkpoint policy remains active.
                print(f"Using SQLite automatic checkpoints: {exc}", file=sys.stderr, flush=True)

    def begin(self):
        self.db.execute("BEGIN IMMEDIATE")
        self._saved_state = self._cow.count, self._stats["cow_writes"]

    def commit(self):
        self.db.execute("COMMIT")
        self._cow.invalidate()
        self._saved_state = None
        if self.checkpoints is not None:
            self.checkpoints.committed(self.db.total_changes)

    def rollback(self):
        try:
            # SQLite can roll back automatically on an I/O or full-disk error.
            if self.db.in_transaction:
                self.db.execute("ROLLBACK")
        finally:
            self._cow.invalidate()
            if self._saved_state is not None:
                self._cow.count, self._stats["cow_writes"] = self._saved_state
            self._saved_state = None

    def _check_range(self, first, count):
        if (
            type(first) is not int
            or type(count) is not int
            or not 1 <= count <= MAX_TRANSFER
            or not 0 <= first <= self.image_sectors - count
        ):
            raise ValueError("invalid virtual sector range")

    def _read_gap(self, first, stop):
        # The sparse data partition replaces (and may extend past) the seed.
        end = self.virtual_media["zero_from_sector_512"] if self.virtual_media else stop
        n = max(0, min(end, stop) - first)
        data = b""
        if n:
            self._file.seek(first * SECTOR)
            data = self._file.read(n * SECTOR)
            if len(data) != n * SECTOR:
                raise OSError("short read from base image")
            self._stats["base_reads"] += n
        zeros = stop - first - n
        self._stats["sparse_zero_reads"] += zeros
        return data + bytes(zeros * SECTOR)

    def read_sectors(self, first, count):
        """One SQLite snapshot plus immutable base/zero gaps, in LBA order."""
        self._check_range(first, count)
        if count == 1:
            return self._read_sector(first)
        stop = first + count
        rows = self.db.execute(READ_RANGE, (first, stop)).fetchall()
        if not rows:
            return self._read_gap(first, stop)
        self._stats["cow_reads"] += len(rows)
        if len(rows) == count:
            return b"".join(data for _, data in rows)
        parts = []
        cursor = first
        for lba, data in rows:
            if cursor < lba:
                parts.append(self._read_gap(cursor, lba))
            parts.append(data)
            cursor = lba + 1
        if cursor < stop:
            parts.append(self._read_gap(cursor, stop))
        return b"".join(parts)

    def write_sectors(self, first, count, data):
        self._check_range(first, count)
        if not isinstance(data, (bytes, bytearray)) or len(data) != count * SECTOR:
            raise ValueError("wrong length for sector range")
        if not self.db.in_transaction:
            raise RuntimeError("sector batch requires a transaction")
        self._cow.write_range(first, data)
        self._stats["cow_writes"] += count

    def _read_sector(self, lba):
        if type(lba) is not int or not 0 <= lba < self.image_sectors:
            raise ValueError("invalid virtual sector")
        data = self._cow.lookup(lba)
        if data is not None:
            self._stats["cow_reads"] += 1
            return data
        if self.virtual_media and self.virtual_media["zero_from_sector_512"] <= lba:
            self._stats["sparse_zero_reads"] += 1
            return ZERO
        self._file.seek(lba * SECTOR)
        data = self._file.read(SECTOR)
        if len(data) != SECTOR:
            raise OSError("short read from base image")
        self._stats["base_reads"] += 1
        return data

    def get(self, lba, default=None):
        if type(lba) is not int or not 0 <= lba < self.image_sectors:
            return default
        return self._read_sector(lba)

    def __getitem__(self, lba):
        if type(lba) is not int or not 0 <= lba < self.image_sectors:
            raise KeyError(lba)
        return self._read_sector(lba)

    def __setitem__(self, lba, sector):
        if not isinstance(sector, (bytes, bytearray)):
            raise ValueError("expected a sector of bytes")
        self._cow[lba] = sector
        self._stats["cow_writes"] += 1

    def __contains__(self, lba):
        return type(lba) is int and 0 <= lba < self.image_sectors

    def __iter__(self):
        return iter(range(self.image_sectors))

    def keys(self):
        return range(self.image_sectors)

    def items(self):
        return ((lba, self[lba]) for lba in self)

    def __len__(self):
        return self.image_sectors

    def to_dict(self):
        return dict(
            image_path=self.image_path,
            image_size=self.image_size,
            image_sectors=self.image_sectors,
            image_sha256=self.image_sha256,
            cow_sectors=len(self._cow),
            stats=dict(self._stats),
            overlay=self.overlay,
            persistent=True,
            note="Read-only base, persistent SQLite WAL FULL overlay",
        )

    def close(self):
        if self.closed:
            return
        self.closed = True
        try:
            try:
                if self.checkpoints is not None:
                    self.checkpoints.close()
            finally:
                if self.db is not None:
                    self.db.close()
        finally:
            try:
                if self.lock_file is not None:
                    self.lock_file.close()
            finally:
                if getattr(self, "_file", None):
                    self._file.close()
