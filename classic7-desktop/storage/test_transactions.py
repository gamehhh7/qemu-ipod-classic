"""Transaction, evidence and new-media regressions. All media are temporary."""

import json
import os
import sqlite3
import struct
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest.mock import patch

from backend_persistent import Diagnostics, response_failed
from persistent_store import MAX_PREFETCH, PersistentStore, sector_count

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import create_windows_disk
import inspect_virtual_volume as inventory


class StorageTests(unittest.TestCase):
    def setUp(self):
        env = patch.dict(os.environ)
        env.start()
        self.addCleanup(env.stop)
        os.environ.pop("CLASSIC7_VIRTUAL_DISK_JSON", None)
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.image = self.root / "测试 #1.img"
        self.image.write_bytes(bytes(range(256)) * 1024)
        self.overlay = self.root / "测试 #1.sqlite3"

    def store(self):
        s = PersistentStore(self.image, overlay=self.overlay)
        self.addCleanup(s.close)
        return s

    def test_single_select_and_rollback(self):
        s = self.store()
        s.begin()
        for i in range(0, 256, 2):
            s[i] = b"X" * 512
        s.commit()
        s.begin()
        statements = []
        s.db.set_trace_callback(statements.append)
        s._cow.prefetch(0, 256)
        for i in range(256):
            self.assertEqual(i in s._cow, not i % 2)
            self.assertEqual(s[i], bytes(range(256)) * 2 if i % 2 else b"X" * 512)
        self.assertEqual(len(statements), 1)
        s[0] = s[1] = b"Y" * 512
        self.assertEqual(len(s._cow), 129)
        self.assertEqual(s[0], b"Y" * 512)
        self.assertEqual(s[1], b"Y" * 512)
        s._cow.prefetch(0, 4000)
        self.assertLessEqual(s._cow.stop, MAX_PREFETCH)
        s.rollback()
        self.assertEqual(len(s._cow), 128)
        self.assertEqual(s._cow.rows, {})
        self.assertEqual(s[0], b"X" * 512)
        self.assertEqual(s[1], bytes(range(256)) * 2)
        s.begin()
        s._cow.prefetch(5, 90)
        s.commit()
        self.assertFalse(s._cow.rows)
        s._cow.prefetch(0, 64)
        self.assertFalse(s._cow.rows)

    def test_router_streams_bounded_windows_and_never_reuses_them_after_rollback(self):
        s = self.store()
        s.begin()
        s[MAX_PREFETCH] = b"A" * 512
        statements = []
        s.db.set_trace_callback(statements.append)
        s._cow.prefetch(0, len(s))
        for lba in range(len(s)):
            self.assertEqual(lba in s._cow, lba == MAX_PREFETCH)
            self.assertEqual(s[lba][:1], b"A" if lba == MAX_PREFETCH else b"\0")
        self.assertEqual(len(statements), 2)
        self.assertEqual(s._cow.stop - s._cow.first, MAX_PREFETCH)
        self.assertEqual(len(s._cow), 1)
        s.rollback()
        self.assertEqual(len(s._cow), 0)
        self.assertEqual(s._stats["cow_writes"], 0)
        self.assertEqual(s._cow.limit, 0)
        self.assertEqual(s[MAX_PREFETCH][:1], b"\0")

    def test_count_restores_mmap_after_success_and_failure(self):
        s = self.store()
        s[5] = b"B" * 512
        db = s.db
        original = db.execute("PRAGMA mmap_size=1048576").fetchone()
        self.assertEqual(sector_count(db), 1)
        self.assertEqual(db.execute("PRAGMA mmap_size").fetchone(), original)
        db.execute("ALTER TABLE sectors RENAME TO unavailable")
        with self.assertRaises(sqlite3.OperationalError):
            sector_count(db)
        self.assertEqual(db.execute("PRAGMA mmap_size").fetchone(), original)

    def test_durable_visibility_before_quiet_checkpoint(self):
        s = self.store()
        with (
            patch("wal_checkpoint.SECTOR_INTERVAL", 2),
            patch("wal_checkpoint.QUIET_SECONDS", 0.045),
        ):
            s.enable_checkpoints()
            worker = s.checkpoints
            self.addCleanup(s.close)
            first = worker.next_at
            self.assertEqual(s.db.execute("PRAGMA synchronous").fetchone(), (2,))
            self.assertEqual(s.db.execute("PRAGMA wal_autocheckpoint").fetchone(), (4096,))
            observer = sqlite3.connect(self.overlay.as_uri() + "?mode=ro", uri=True)
            self.addCleanup(observer.close)
            try:
                s.begin()
                s[2] = b"A" * 512
                s.commit()
                self.assertEqual(
                    observer.execute("SELECT data FROM sectors WHERE lba=2").fetchone(),
                    (b"A" * 512,),
                )
                s.begin()
                s[2] = b"B" * 512
                s.rollback()
                self.assertEqual(
                    observer.execute("SELECT data FROM sectors WHERE lba=2").fetchone(),
                    (b"A" * 512,),
                )
                self.assertEqual(worker.next_at, first)
                s.begin()
                s[3] = b"C" * 512
                s.commit()
                self.assertEqual(
                    observer.execute("SELECT data FROM sectors WHERE lba=3").fetchone(),
                    (b"C" * 512,),
                )
                until = time.monotonic() + 4
                while worker.next_at == first and time.monotonic() < until:
                    time.sleep(0.01)
                self.assertGreater(worker.next_at, first)
            finally:
                observer.close()
                s.close()
            self.assertFalse(worker.thread.is_alive())
            self.assertEqual(self.store()[3], b"C" * 512)

    def test_checkpoint_worker_start_failure_keeps_writer(self):
        s = self.store()
        initial = s.db.execute("PRAGMA wal_autocheckpoint").fetchone()
        with (
            patch("persistent_store.Checkpointer", side_effect=RuntimeError("test thread failure")),
            patch("sys.stderr"),
        ):
            s.enable_checkpoints()
        self.assertIsNone(s.checkpoints)
        self.assertEqual(s.db.execute("PRAGMA wal_autocheckpoint").fetchone(), initial)
        s.begin()
        s[2] = b"M" * 512
        s.commit()
        s.close()
        self.assertEqual(self.store()[2], b"M" * 512)

    def test_invalid_disk_not_replaced(self):
        self.overlay.touch()
        with self.assertRaises(ValueError):
            self.store()
        self.assertEqual(self.overlay.read_bytes(), b"")
        geometry = self.root / "geometry.json"
        geometry.write_text(json.dumps(dict(virtual_sectors_512=600, zero_from_sector_512=32)))
        os.environ["CLASSIC7_VIRTUAL_DISK_JSON"] = str(geometry)
        self.overlay.unlink()
        with self.assertRaises(FileNotFoundError):
            self.store()
        self.assertFalse(self.overlay.exists())

    def test_auto_rollback(self):
        s = self.store()
        s.begin()
        s[0] = b"Z" * 512
        s.db.rollback()
        s.rollback()
        self.assertEqual(len(s._cow), 0)
        self.assertEqual(s[0], bytes(range(256)) * 2)

    def test_response_and_logging(self):
        for wire, failed in [
            ("BYE\n", False),
            ("ERROR bad taskfile\n", True),
            ("RESULT 81 4 0 fail_closed x 0 0 -\n", True),
            ("RESULT 88 0 1 ok x 0 0 -\n", False),
        ]:
            self.assertEqual(response_failed(wire), failed)
        log = self.root / "data.jsonl"
        diag = Diagnostics(log)
        try:
            with (
                patch("backend_persistent.LOG_LIMIT", 1024),
                patch("backend_persistent.DIAGNOSTICS", True),
            ):
                for _ in range(20):
                    diag.record(
                        "TASKFILE 202 0 1 0 0 0 0 0 0 64 512 SECRET",
                        "RESULT 80 0 1 ok x 0 0 -\n",
                        False,
                        0,
                        0,
                        0,
                    )
        finally:
            diag.close()
        self.assertTrue(0 < log.stat().st_size <= 1024)
        self.assertNotIn("SECRET", log.read_text())

    def seed(self):
        # Synthetic MBR geometry matching the fixed 4 KiB partition layout.
        sector = bytearray(512)
        struct.pack_into("<II", sector, 446 + 16 + 8, 22860, 16384)
        sector[-2:] = b"\x55\xaa"
        with self.image.open("wb") as f:
            f.write(sector)
            f.truncate((22860 * 8 + 8) * 512)

    def test_initialization_failure_not_published(self):
        self.seed()
        with patch.object(create_windows_disk, "format_fat32", side_effect=OSError("test")):
            with self.assertRaises(OSError):
                create_windows_disk.create(self.root, self.image)
        self.assertEqual(list((self.root / "userdata").iterdir()), [])

    def test_snapshot_is_read_only_and_bounded(self):
        self.seed()
        folder = self.root / "userdata"
        media = create_windows_disk.create(self.root, self.image)
        cfg = folder / "windows-disk.json"
        self.overlay = folder / "windows-8g.sqlite3"
        os.environ["CLASSIC7_VIRTUAL_DISK_JSON"] = str(cfg)
        s = self.store()
        start = media["zero_from_sector_512"]
        root = start + (32 + 2 * media["FAT_sectors"]) * 8
        directory = bytearray(s[root])
        directory[32:43] = b"FILE    TXT"
        struct.pack_into("<HI", directory, 32 + 26, 3, 4)
        s[root] = bytes(directory)
        s[root + 64] = b"abc!" + bytes(508)
        # A corrupt FAT chain for a small file must not read past its size.
        fat = bytearray(s[start + 32 * 8])
        struct.pack_into("<I", fat, 3 * 4, 3)
        s[start + 32 * 8] = bytes(fat)
        report = inventory.inspect(folder, self.image, {})
        self.assertEqual(report["data_volume_bytes"], 8 * 1024**3)
        self.assertEqual(report["files"][0]["path"], "FILE.TXT")
        self.assertEqual(report["files"][0]["size"], 4)
        self.assertFalse(report["media_written"])
        self.assertEqual(s[root], bytes(directory))
        with self.assertRaisesRegex(ValueError, "hash mismatch"):
            inventory.inspect(folder, self.image, {"FILE.TXT": (4, "a" * 64)})
        struct.pack_into("<I", directory, 32 + 28, 32769)
        s[root] = bytes(directory)
        with self.assertRaisesRegex(ValueError, "invalid FAT chain"):
            inventory.inspect(folder, self.image, {})
        s[start] = bytes(512)
        with self.assertRaisesRegex(ValueError, "geometry"):
            inventory.inspect(folder, self.image, {})

    def test_manifest_rejects_duplicate_and_outsize_files(self):
        name = "Codex-transfer-" + "a" * 32 + ".bin"
        entry = dict(success=True, bytes=1048576, sha256="1" * 64, file="X:/" + name)
        manifest = self.root / "transfer.json"
        manifest.write_text(json.dumps(entry))
        self.assertIn(name, inventory.transfer_files([manifest]))
        with self.assertRaises(ValueError):
            inventory.transfer_files([manifest, manifest])
        entry["bytes"] = 33554433
        manifest.write_text(json.dumps(entry))
        with self.assertRaises(ValueError):
            inventory.transfer_files([manifest])

    def test_fat32_geometry_and_reopen(self):
        self.seed()
        folder = self.root / "userdata"
        create_windows_disk.create(self.root, self.image)
        with self.assertRaises(FileExistsError):
            create_windows_disk.create(self.root, self.image)
        os.environ["CLASSIC7_VIRTUAL_DISK_JSON"] = str(folder / "windows-disk.json")
        self.overlay = folder / "windows-8g.sqlite3"
        s = self.store()
        start = 22860 * 8
        self.assertEqual(len(s), start + 8 * 1024**3 // 512)
        self.assertEqual(s[start][82:90], b"FAT32   ")
        self.assertEqual(s[start], s[start + 6 * 8])
        self.assertEqual(s[start + 8][:4], b"RRaA")
        self.assertEqual(s[len(s) - 1], bytes(512))
        self.assertEqual(s.db.execute("PRAGMA synchronous").fetchone()[0], 2)
        self.assertEqual(s.db.execute("PRAGMA journal_mode").fetchone()[0], "wal")
        s.close()
        self.assertEqual(self.store()[start][0x34:0x37], b"FAT")


if __name__ == "__main__":
    unittest.main()
