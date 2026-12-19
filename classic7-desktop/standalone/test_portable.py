"""Portable release tests on synthetic media only. Requires Windows Python 3.11+."""

import base64
import json
import os
import sqlite3
import struct
import sys
import tempfile
import unittest
import zipfile
from contextlib import closing
from pathlib import Path
from unittest.mock import Mock, patch

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path[:0] = [
    str(HERE / "runtime"),
    str(ROOT / "storage"),
    str(ROOT / "tools"),
    str(ROOT / "host"),
]

import ata
import firmware
import portable_setup
import preference_dock
from create_windows_disk import create
from persistent_store import MAX_TRANSFER, MAX_WRITE_BATCH, SECTOR, PersistentStore


class PortableTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name) / "portable test"
        self.root.mkdir()
        self.base = self.root / "seed.img"
        self.base.write_bytes(bytes(range(256)) * 128)
        self.overlay = self.root / "drive.sqlite3"
        clean = patch.dict(os.environ, {})
        clean.start()
        self.addCleanup(clean.stop)
        os.environ.pop("CLASSIC7_VIRTUAL_DISK_JSON", None)

    def open_disk(self):
        return closing(PersistentStore(self.base, overlay=self.overlay))

    def test_identify_and_extents(self):
        with self.open_disk() as disk:
            handler = ata.Session(disk)
            data = base64.b64decode(handler.request(b"IDENTIFY").split()[-1], validate=True)
            self.assertEqual(len(data), 512)
            self.assertEqual(struct.unpack_from("<I", data, 120)[0], len(disk))
            for op in (32, 200, 36, 37):
                cmd = b"TASKFILE %d 0 2 62 0 0 0 0 0 64 0 -" % op
                self.assertEqual(
                    base64.b64decode(handler.request(cmd).split()[-1]),
                    self.base.read_bytes()[-1024:],
                )
                self.assertEqual(handler.request(cmd.replace(b" 62 ", b" 63 ")), ata.ERROR)
            self.assertEqual(handler.request(b"TASKFILE 37 0 0 0 0 0 0 0 0 64 0 -"), ata.ERROR)
            self.assertEqual(handler.request(b"TASKFILE 200 0 1 0 0 0 0 0 0 65 0 -"), ata.ERROR)

    def test_write_requires_matching_command_and_length(self):
        header = b"TASKFILE 202 0 2 1 0 0 0 0 0 64 1024 "
        data = b"T" * 1024
        write = header + base64.b64encode(data)
        with self.open_disk() as disk:
            session = ata.Session(disk)
            self.assertEqual(session.request(write), ata.ERROR)
            self.assertEqual(session.request(header + b"-"), ata.WAIT)
            self.assertEqual(session.request(header + b"-"), ata.ERROR)
            self.assertEqual(session.request(write.replace(b" 1 ", b" 2 ")), ata.ERROR)
            self.assertEqual(session.request(header + base64.b64encode(data[:512])), ata.ERROR)
            self.assertEqual(session.request(b"RESET"), ata.RESET)
            self.assertEqual(session.request(write), ata.ERROR)
            self.assertEqual(len(disk._cow), 0)
            self.assertEqual(session.request(header + b"-"), ata.WAIT)
            self.assertEqual(session.request(write), ata.OK)
        with self.open_disk() as disk:
            self.assertEqual(disk[1] + disk[2], data)
            self.assertNotEqual(self.base.read_bytes()[512:1536], data)

    def test_rejected_or_interrupted_write_needs_a_new_header(self):
        header = b"TASKFILE 202 0 1 1 0 0 0 0 0 64 512 "
        payload = base64.b64encode(b"X" * SECTOR)
        write = header + payload
        with self.open_disk() as disk:
            session = ata.Session(disk)
            for interruption in (
                header + b"AAAA",
                header + b"!" * len(payload),
                write.replace(b" 1 1 ", b" 1 2 "),
                b"TASKFILE invalid",
                b"IDENTIFY",
                b"RESET",
                b"TASKFILE 200 0 1 1 0 0 0 0 0 64 0 -",
            ):
                self.assertEqual(session.request(header + b"-"), ata.WAIT)
                session.request(interruption)
                self.assertEqual(session.request(write), ata.ERROR)
                self.assertEqual(len(disk._cow), 0)
            self.assertEqual(session.request(header + b"-"), ata.WAIT)
            self.assertEqual(session.request(write), ata.OK)
            self.assertEqual(session.request(write), ata.ERROR)

    def test_mixed_range_is_one_snapshot_and_preserves_sparse_boundary(self):
        geometry = self.root / "geometry.json"
        geometry.write_text(json.dumps({"virtual_sectors_512": 1152, "zero_from_sector_512": 47}))
        base = self.base.read_bytes()
        with closing(
            PersistentStore(self.base, overlay=self.overlay, geometry=geometry, initialize=True)
        ) as disk:
            session = ata.Session(disk)
            patches = {1: b"A", 46: b"B", 48: b"C", 512: b"D", 1023: b"E"}
            for lba, value in patches.items():
                disk[lba] = value * SECTOR
            expected = b"".join(disk[i] for i in range(1024))
            self.assertEqual(expected[47 * SECTOR : 48 * SECTOR], bytes(SECTOR))
            self.assertEqual(expected[:SECTOR], base[:SECTOR])
            statements = []
            disk.db.set_trace_callback(statements.append)
            result = session.transfer(0, 1024, None)
            disk.db.set_trace_callback(None)
            self.assertEqual(base64.b64decode(result.split()[-1]), expected)
            self.assertEqual(len(statements), 1)
            self.assertTrue(statements[0].startswith("SELECT "))
            self.assertFalse(disk.db.in_transaction)
            self.assertEqual(disk.read_sectors(1024, 128), bytes(128 * SECTOR))

    def test_range_writes_are_atomic_and_restore_cached_and_lazy_counts(self):
        count = 4 * MAX_WRITE_BATCH + 7
        self.base.write_bytes(bytes((count + 1) * SECTOR))
        with self.open_disk() as disk:
            session = ata.Session(disk)
            data = b"A" * (count * SECTOR)
            self.assertIsNone(disk._cow.count)
            disk.db.execute(
                f"CREATE TRIGGER stop BEFORE INSERT ON sectors WHEN NEW.lba={count - 1} "
                "BEGIN SELECT RAISE(ABORT,'injected late fault'); END"
            )
            for eager in (False, True):
                if eager:
                    self.assertEqual(len(disk._cow), 0)
                with self.assertRaises(sqlite3.IntegrityError):
                    session.transfer(0, count, data)
                self.assertFalse(disk.db.in_transaction)
                self.assertEqual(disk._cow.count, 0 if eager else None)
                self.assertEqual(disk._stats["cow_writes"], 0)
                self.assertEqual(disk.read_sectors(0, count), bytes(len(data)))
            disk.db.execute("DROP TRIGGER stop")
            sql = []
            disk.db.set_trace_callback(sql.append)
            self.assertEqual(session.transfer(0, count, data), ata.OK)
            disk.db.set_trace_callback(None)
            statements = [text.split()[0] for text in sql]
            self.assertEqual(statements.count("INSERT"), 5)
            self.assertEqual(statements.count("BEGIN"), 1)
            self.assertEqual(statements.count("COMMIT"), 1)
            self.assertEqual(len(disk._cow), count)
            changes = disk.db.total_changes
            self.assertEqual(session.transfer(0, count, data), ata.OK)
            self.assertEqual(disk.db.total_changes, changes)
            self.assertEqual(session.transfer(1, count, b"B" * len(data)), ata.OK)
            self.assertEqual(len(disk._cow), count + 1)
            self.assertEqual(disk[0], b"A" * SECTOR)
        with self.open_disk() as disk:
            self.assertIsNone(disk._cow.count)
            self.assertEqual(disk.read_sectors(1, count), b"B" * len(data))
            self.assertEqual(len(disk._cow), count + 1)

    def test_invalid_extent_never_changes_media(self):
        with self.open_disk() as disk:
            session = ata.Session(disk)
            for first, count in (
                (-1, 1),
                (1, 0),
                (0, -1),
                (63, 2),
                (True, 1),
                (0, MAX_TRANSFER + 1),
            ):
                with self.assertRaises(ValueError):
                    disk.read_sectors(first, count)
                with self.assertRaises(ValueError):
                    session.transfer(first, count, b"X" * SECTOR)
                self.assertFalse(disk.db.in_transaction)
            with self.assertRaises(ValueError):
                session.transfer(0, 1, b"X" * (SECTOR + 1))
            with self.assertRaises(RuntimeError):
                disk.write_sectors(0, 1, bytes(SECTOR))
            self.assertEqual(len(disk._cow), 0)

    def test_failed_second_sector_rolls_back_first(self):
        with self.open_disk() as disk:
            disk.db.execute(
                "CREATE TRIGGER stop BEFORE INSERT ON sectors WHEN NEW.lba=4 "
                "BEGIN SELECT RAISE(ABORT,'injected'); END"
            )
            with self.assertRaises(sqlite3.IntegrityError):
                ata.Session(disk).transfer(3, 2, b"X" * 1024)
            self.assertFalse(disk.db.in_transaction)
            self.assertEqual(len(disk._cow), 0)
            self.assertEqual(disk[3], self.base.read_bytes()[1536:2048])

    def test_portable_content_binding_survives_move(self):
        folder = self.root / "userdata"
        system = folder / "system"
        system.mkdir(parents=True)
        seed = system / "seed.img"
        mbr = bytearray(512)
        mbr[510:] = b"\x55\xaa"
        struct.pack_into("<II", mbr, 470, 22860, 16384)
        with seed.open("wb") as out:
            out.write(mbr)
            out.truncate(22861 * 4096)
        create(self.root, seed, portable_hash=firmware.sha256(seed))
        moved = self.root / "新磁盘"
        folder.rename(moved)
        base = moved / "system/seed.img"
        args = dict(overlay=moved / "windows-8g.sqlite3", geometry=moved / "windows-disk.json")
        with closing(PersistentStore(base, **args)) as disk:
            self.assertEqual(disk[22860 * 8][82:90], b"FAT32   ")
            self.assertEqual(disk[len(disk) - 1], bytes(512))
            with self.assertRaises(OSError):
                PersistentStore(base, **args)
        with base.open("r+b") as stream:
            stream.seek(8192)
            stream.write(b"X")
        with self.assertRaisesRegex(ValueError, "base has changed"):
            PersistentStore(base, **args)

    def test_no_firmware_never_creates_disk(self):
        with self.assertRaises(firmware.NeedPayload):
            portable_setup.prepare(self.root)
        self.assertFalse((self.root / "userdata").exists())
        (self.root / firmware.IPSW).write_bytes(b"wrong version")
        with self.assertRaises(firmware.NeedPayload):
            portable_setup.prepare(self.root)

    def test_partial_disk_stops_without_overwrite(self):
        data = self.root / "userdata"
        data.mkdir()
        target = data / "windows-8g.sqlite3"
        target.write_bytes(b"private")
        with self.assertRaises(FileNotFoundError):
            portable_setup.prepare(self.root)
        self.assertEqual(target.read_bytes(), b"private")
        self.assertEqual(list(data.iterdir()), [target])

    def test_reject_bad_bundle_without_extraction(self):
        archive = self.root / firmware.BUNDLE
        with zipfile.ZipFile(archive, "w") as out:
            out.writestr("../leak", b"not allowed")
            out.writestr(firmware.SYSTEM, b"incomplete")
        with self.assertRaises(ValueError):
            firmware.find_inputs(self.root)
        self.assertFalse((self.root.parent / "leak").exists())
        with self.assertRaises(ValueError):
            firmware.export_bundle(archive, b"fake system", b"bad osos")

    def test_no_download_overwrite(self):
        image = self.root / firmware.IPSW
        image.write_bytes(b"unknown")
        with patch("urllib.request.urlopen") as url:
            with self.assertRaises(FileExistsError):
                firmware.download(self.root)
            url.assert_not_called()
        self.assertEqual(image.read_bytes(), b"unknown")

    def test_local_dock_uses_advertised_value_and_observes_preference_file(self):
        walk = Mock()
        walk.control.side_effect = [b"", b"\x02"]
        identity = {"configuration_descriptor": {"value": 2}, "current_configuration": 0}
        with (
            patch("preference_dock.time.sleep"),
            patch("inspect_virtual_volume.inspect") as inspect,
        ):
            inspect.return_value = {"files": [{"path": preference_dock.PREFERENCES, "size": 2956}]}
            result = preference_dock.configure(walk, identity)
        self.assertFalse(result["windows"])
        self.assertTrue(result["preferences_present"])
        self.assertEqual(walk.control.call_args_list[0].args[0], bytes.fromhex("0009020000000000"))
        self.assertEqual(inspect.call_args.kwargs["only"], preference_dock.PREFERENCES)

    def test_local_dock_rejects_unconfirmed_configuration_and_missing_file(self):
        walk = Mock()
        identity = {"configuration_descriptor": {"value": 1}, "current_configuration": 1}
        walk.control.return_value = bytes(1)
        with self.assertRaisesRegex(OSError, "confirm"):
            preference_dock.configure(walk, identity)
        walk.control.return_value = b"\x01"
        with (
            patch("preference_dock.time.sleep"),
            patch("inspect_virtual_volume.inspect") as inspect,
        ):
            inspect.return_value = {"files": []}
            with self.assertRaisesRegex(OSError, "Preferences"):
                preference_dock.configure(walk, identity)

    def test_release_lock_contains_only_verified_inputs(self):
        lock = json.loads((HERE / "dependencies.json").read_text(encoding="utf-8"))
        packages = lock["packages"]
        self.assertEqual(len(packages), len({p["file"] for p in packages}))
        for item in [*packages, lock["python"], lock["sdk"]]:
            self.assertRegex(item["sha256"], r"^[0-9a-f]{64}$")
            self.assertGreater(item["size"], 0)
        self.assertTrue(any("windows-default-manifest" in p["file"] for p in packages))
        self.assertTrue(lock["sdk"]["url"].startswith("https://github.com/"))


if __name__ == "__main__":
    unittest.main()
