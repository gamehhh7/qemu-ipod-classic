"""Build and atomically publish a new blank FAT32 overlay from verified inputs."""

import argparse
import json
import secrets
import sqlite3
import struct
import sys
import tempfile
import zipfile
from contextlib import closing
from pathlib import Path

HERE = Path(__file__).resolve().parent
PROJECT = HERE.parents[1] if HERE.parent.name == "standalone" else HERE.parent
sys.path[:0] = [str(HERE), str(PROJECT / "storage"), str(PROJECT / "tools")]

import firmware as fw
from create_windows_disk import create
from persistent_store import PersistentStore


def create_seed(path, system):
    # Classic disks express both MBR entries in 4096-byte logical sectors.
    header = bytearray(fw.SEED_OFFSET)
    struct.pack_into("<II", header, 454, 8, 22852)
    header[466] = 0x0B
    struct.pack_into("<II", header, 470, 22860, 16384)
    header[510:512] = b"\x55\xaa"
    with path.open("xb") as out:
        out.write(header)
        out.write(system)
        # One physical placeholder. All FAT data lives in the SQLite overlay.
        out.write(bytes(4096))
    if fw.sha256(path) != fw.SEED_HASH:
        raise ValueError("系统分区镜像校验失败。")


def verify_existing(folder):
    base = folder / "system/seed.img"
    config = folder / "windows-disk.json"
    media = json.loads(config.read_text("utf-8-sig"))
    if (
        media.get("portable_seed_sha256") != fw.SEED_HASH
        or media.get("overlay_file") != "windows-8g.sqlite3"
        or media.get("virtual_sectors_512") != 22860 * 8 + 8 * 1024**3 // 512
        or media.get("zero_from_sector_512") != 22860 * 8
    ):
        raise ValueError("已有磁盘的配置与本版不兼容。")
    fw.read_payload(folder / "system" / fw.PAYLOAD)
    identity = json.loads((folder / "device-identity.json").read_text("utf-8"))
    if not all(identity.get(k) for k in ("serial", "model", "firewire_guid")):
        raise ValueError("虚拟设备身份文件不完整。")
    with closing(
        PersistentStore(base, overlay=folder / media["overlay_file"], geometry=config)
    ) as disk:
        if disk[0][510:] != b"\x55\xaa":
            raise ValueError("磁盘分区表不完整。")


def prepare(root, selected=None):
    folder = root / "userdata"
    if folder.exists() and (not folder.is_dir() or any(folder.iterdir())):
        verify_existing(folder)
        return False
    system, payload = fw.find_inputs(root, selected)
    with tempfile.TemporaryDirectory(dir=root, prefix="new-classic7-") as area:
        stage = Path(area)
        data = stage / "userdata"
        system_dir = data / "system"
        system_dir.mkdir(parents=True)
        seed = system_dir / "seed.img"
        create_seed(seed, system)
        (system_dir / fw.PAYLOAD).write_bytes(payload)
        identity = {
            "serial": "C7" + secrets.token_hex(5).upper(),
            "model": "MC293LL",
            "firewire_guid": secrets.token_hex(8).upper(),
        }
        (data / "device-identity.json").write_text(
            json.dumps(identity, indent=2) + "\n", encoding="ascii"
        )
        create(stage, seed, portable_hash=fw.SEED_HASH)
        verify_existing(data)
        if folder.exists():
            folder.rmdir()  # Windows refuses this if another launch has installed anything.
        data.rename(folder)
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=PROJECT)
    parser.add_argument("--import", type=Path, dest="selected")
    parser.add_argument("--download", action="store_true")
    parser.add_argument("--export", type=Path)
    args = parser.parse_args()
    root = args.root.resolve()
    try:
        if args.export:
            if args.selected:
                inputs = fw.find_inputs(root, args.selected.resolve())
            elif (root / "userdata/system/seed.img").exists():
                system = root / "userdata/system"
                inputs = fw.read_image(system / "seed.img"), fw.read_payload(system / fw.PAYLOAD)
            else:
                inputs = fw.from_config(root / "paths.local.json")
            fw.export_bundle(args.export.resolve(), *inputs)
            print("固件已导出到 " + str(args.export.resolve()))
            return 0
        if args.download:
            fw.download(root / "firmware")
        if prepare(root, args.selected):
            print("已创建 8 GiB FAT32 虚拟磁盘。")
        else:
            print("已验证并保留原有虚拟磁盘。")
        return 0
    except fw.NeedPayload as exc:
        print(exc)
        return 11
    except fw.NeedSystem as exc:
        print(exc)
        return 12
    except (
        OSError,
        sqlite3.Error,
        ValueError,
        KeyError,
        TypeError,
        RuntimeError,
        zipfile.BadZipFile,
    ) as exc:
        print(f"{exc}\n请检查文件和写入权限。如已有 userdata，请退出其他实例，并先备份整个目录。")
        return 13


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    sys.stderr.reconfigure(encoding="utf-8")
    raise SystemExit(main())
