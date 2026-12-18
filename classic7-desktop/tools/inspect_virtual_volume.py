"""Inspect the dedicated 8 GiB FAT32 overlay with a read-only SQLite snapshot."""

import argparse
import hashlib
import json
import re
import sqlite3
import struct
import sys
from contextlib import closing
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "storage"))
from project_paths import configured_path

SECTOR = 512
SCALE = 8
ZERO = bytes(SECTOR)
MAX_SMALL = 1024 * 1024


def transfer_files(manifests):
    verify = {}
    for manifest in manifests:
        row = json.loads(manifest.read_text(encoding="utf-8-sig"))
        name = Path(row["file"]).name
        if (
            row["success"] is not True
            or not re.fullmatch(r"Codex-transfer-[0-9a-f]{32}\.bin", name)
            or type(row["bytes"]) is not int
            or not 0 < row["bytes"] <= 32 * MAX_SMALL
            or not re.fullmatch("[0-9a-f]{64}", row["sha256"])
            or name in verify
        ):
            raise ValueError("Expected unique completed, bounded transfer manifests")
        verify[name] = (row["bytes"], row["sha256"])
    return verify


class Snapshot:
    def __init__(self, db, base, cfg):
        self.db = db
        self.base = base
        self.capacity = cfg["virtual_sectors_512"]
        self.start = cfg["zero_from_sector_512"]
        if not (
            type(self.start) is int
            and type(self.capacity) is int
            and self.start > 0
            and self.capacity - self.start == 8 * 1024**3 // SECTOR
        ):
            raise ValueError("Dedicated partition size mismatch")
        if base.seek(0, 2) < self.start * SECTOR:
            raise ValueError("Truncated seed image")

    def read(self, lba, n):
        if not 0 < n <= 8192 or not 0 <= lba <= self.capacity - n:
            raise ValueError("Invalid sector read")
        rows = dict(
            self.db.execute("SELECT lba,data FROM sectors WHERE lba>=? AND lba<?", (lba, lba + n))
        )
        chunks = []
        for k in range(lba, lba + n):
            if k in rows:
                chunk = rows[k]
            elif k >= self.start:
                chunk = ZERO
            else:
                self.base.seek(k * SECTOR)
                chunk = self.base.read(SECTOR)
            if not isinstance(chunk, bytes) or len(chunk) != SECTOR:
                raise ValueError("Invalid sector size")
            chunks.append(chunk)
        return b"".join(chunks)


def inspect(folder, seed, verify, *, only=None):
    cfg = json.loads((folder / "windows-disk.json").read_text(encoding="utf-8-sig"))
    expected = Path(cfg["original_seed"])
    if "portable_seed_sha256" in cfg:
        expected = folder / expected
        if expected.resolve() != (folder / "system/seed.img").resolve():
            raise ValueError("Unexpected portable seed path")
        digest = hashlib.sha256()
        with expected.open("rb") as stream:
            for block in iter(lambda: stream.read(1024 * 1024), b""):
                digest.update(block)
        if digest.hexdigest() != cfg["portable_seed_sha256"]:
            raise ValueError("Portable image content mismatch")
    if cfg["overlay_file"] != "windows-8g.sqlite3" or expected.resolve() != seed.resolve():
        raise ValueError("Unexpected disk or seed identity")
    overlay = (folder / cfg["overlay_file"]).resolve(strict=True)
    if overlay.parent != folder.resolve() or not seed.is_file():
        raise ValueError("Expected a project overlay and a regular image")
    with (
        closing(sqlite3.connect(overlay.as_uri() + "?mode=ro", uri=True)) as db,
        seed.open("rb") as base,
    ):
        db.execute("PRAGMA query_only=ON")
        db.execute("BEGIN")
        return volume(Snapshot(db, base, cfg), verify, only=only)


def volume(snap, verify, *, only=None):
    read = snap.read
    m = read(0, 1)
    start, total_mbr = struct.unpack_from("<II", m, 470)
    start *= SCALE
    if m[-2:] != b"\x55\xaa" or start != snap.start or total_mbr * SCALE + start != snap.capacity:
        raise ValueError("Unexpected partition table")
    b = read(start, 1)
    bps = struct.unpack_from("<H", b, 11)[0]
    scale = bps // SECTOR
    spc = b[13]
    reserved = struct.unpack_from("<H", b, 14)[0]
    nf = b[16]
    fatlen = struct.unpack_from("<I", b, 36)[0]
    root = struct.unpack_from("<I", b, 44)[0]
    total = struct.unpack_from("<I", b, 32)[0]
    if (
        bps != 4096
        or spc != 8
        or nf != 2
        or b[510:512] != b"\x55\xaa"
        or reserved < 1
        or total != total_mbr
        or not 0 < fatlen * scale <= 8192
    ):
        raise ValueError("Invalid FAT32 geometry")
    clusters = (total - reserved - nf * fatlen) // spc
    if not 65525 <= clusters or (clusters + 2) * 4 > fatlen * bps or not 2 <= root < clusters + 2:
        raise ValueError("Invalid FAT32 cluster table")
    first = start + (reserved + nf * fatlen) * scale
    fat = read(start + reserved * scale, fatlen * scale)

    def chain(c):
        seen = set()
        while c < 0x0FFFFFF8:
            if not 2 <= c < clusters + 2 or c in seen or len(seen) >= 16384:
                raise ValueError("invalid FAT chain")
            seen.add(c)
            yield c
            c = struct.unpack_from("<I", fat, c * 4)[0] & 0x0FFFFFFF

    def data(c):
        return read(first + (c - 2) * spc * scale, spc * scale)

    def describe_file(target, c, size):
        item = {"path": target, "size": size}
        expected = verify.get(target)
        if not expected and size > MAX_SMALL:
            return item
        if expected and size != expected[0]:
            raise ValueError("Persisted transfer size mismatch")
        digest = hashlib.sha256()
        remaining = size
        library = (
            bytearray()
            if target.rsplit("/", 1)[-1].lower() == "itunesdb" and size <= MAX_SMALL
            else None
        )
        if size:
            for cluster in chain(c):
                part = data(cluster)[:remaining]
                digest.update(part)
                if library is not None:
                    library.extend(part)
                remaining -= len(part)
                if not remaining:
                    break
            if remaining:
                raise ValueError("Truncated FAT file chain")
        item["sha256"] = digest.hexdigest()
        if expected:
            if item["sha256"] != expected[1]:
                raise ValueError("Persisted transfer hash mismatch")
            item["transfer_verified"] = True
        if library is not None:
            item["mhbd"] = library[:4].decode("ascii", errors="replace")
            pos = library.find(b"mhlt")
            if 0 <= pos <= len(library) - 12:
                item["database_track_count"] = struct.unpack_from("<I", library, pos + 8)[0]
        return item

    files = []
    dirs = set()

    def walk(c, path="", depth=0):
        if depth > 24 or c in dirs or len(dirs) >= 10000 or not 2 <= c < clusters + 2:
            raise ValueError("directory cycle/depth")
        dirs.add(c)
        long = {}
        for block in chain(c):
            z = data(block)
            for off in range(0, len(z), 32):
                e = z[off : off + 32]
                if not e[0]:
                    return
                if e[0] == 229:
                    long = {}
                    continue
                if e[11] == 15:
                    if e[0] & 64:
                        long = {}
                    long[e[0] & 31] = e[1:11] + e[14:26] + e[28:32]
                    continue
                if long:
                    name = (
                        b"".join(long[k] for k in sorted(long))
                        .decode("utf-16le")
                        .split("\0", 1)[0]
                        .rstrip("\uffff")
                    )
                else:
                    stem = e[:8].decode("cp437").rstrip()
                    ext = e[8:11].decode("cp437").rstrip()
                    name = stem + ("." + ext if ext else "")
                long = {}
                if e[11] & 8 or name in (".", ".."):
                    continue
                c1 = (struct.unpack_from("<H", e, 20)[0] << 16) | struct.unpack_from("<H", e, 26)[0]
                size = struct.unpack_from("<I", e, 28)[0]
                target = path + "/" + name if path else name
                if only is not None:
                    prefix = target.casefold()
                    if only.casefold() != prefix and not only.casefold().startswith(prefix + "/"):
                        continue
                if e[11] & 16:
                    walk(c1, target, depth + 1)
                else:
                    files.append(describe_file(target, c1, size))
                    if len(files) > 10000:
                        raise ValueError("file count bound")

    walk(root)
    if set(verify) != {x["path"] for x in files if x.get("transfer_verified")}:
        raise ValueError("a created transfer file is missing from persisted FAT")
    free = sum(
        (struct.unpack_from("<I", fat, k * 4)[0] & 0x0FFFFFFF) == 0 for k in range(2, clusters + 2)
    )
    return {
        "snapshot": "SQLite readonly transaction, original seed rb",
        "reserved_marker_hex": b[52:55].hex(),
        "bytes_per_sector": bps,
        "cluster_bytes": bps * spc,
        "data_volume_bytes": total * bps,
        "total_clusters": clusters,
        "free_clusters": free,
        "free_bytes": free * bps * spc,
        "files": files,
        "physical_device": False,
        "media_written": False,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--verify-transfer", type=Path, action="append", default=[])
    args = parser.parse_args()
    folder = ROOT / "userdata"
    output = args.output.resolve()
    if output.suffix.lower() != ".json" or output.is_relative_to(folder.resolve()):
        parser.error("Choose a new .json report outside userdata")
    result = inspect(folder, configured_path("seed"), transfer_files(args.verify_transfer))
    with output.open("x", encoding="utf-8") as report:
        json.dump(result, report, ensure_ascii=False, indent=2)
    print(
        json.dumps(
            dict(
                files=len(result["files"]),
                volume_bytes=result["data_volume_bytes"],
                free_bytes=result["free_bytes"],
            )
        )
    )


if __name__ == "__main__":
    main()
