"""Strict, offline-first Classic 7 (35.2.0.4) firmware import and private export."""

import hashlib
import json
import tempfile
import urllib.request
import zipfile
from pathlib import Path

APPLE = (
    "https://secure-appldnld.apple.com/iPod/SBML/osx/bundles/"
    "061-7299.20091217.Bghyt/iPod_35.2.0.4.ipsw"
)
IPSW = "iPod_35.2.0.4.ipsw"
IPSW_SIZE = 61_118_350
IPSW_HASH = "7ef835c74b08f0bda3566001496cb764afbe0600cb1afec1145c259bc34ad7d0"
SYSTEM = "Firmware-35.9.0.4"
SYSTEM_SIZE = 93_601_792
SYSTEM_HASH = "0b36bdb4b93685a4cb24153201a96f44124d9f50eb7c6239e203d3e917405942"
PAYLOAD = "osos.payload.bin"
PAYLOAD_SIZE = 10_597_872
PAYLOAD_HASH = "178923a733182575dbdc9b874ff041ef218fc72a5cde76a4640783f5fff15b25"
BUNDLE = "Classic7-2.0.4.c7fw"
SEED_HASH = "2db78ca92ac6c3d2c27f7cbba8d0f24b51ffdc8defd18e0811e9e792ce628916"
SEED_OFFSET = 8 * 4096
OSOS_NAMES = (
    PAYLOAD,
    "osos.fw.decrypted",
    "osos.fw.recovered.decrypted",
    "revb204-osos.recovered.payload.bin",
    "osos.bin",
)


class NeedPayload(ValueError):
    pass


class NeedSystem(ValueError):
    pass


def sha256(path):
    h = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            h.update(block)
    return h.hexdigest()


def checked(data, size, expected, name):
    if len(data) != size or hashlib.sha256(data).hexdigest() != expected:
        raise ValueError(f"{name} 校验失败。只支持 iPod Classic 35.2.0.4。")
    return data


def read_image(path):
    # Select only the firmware partition. Never read the guest's FAT32 partition.
    with path.open("rb") as src:
        src.seek(SEED_OFFSET)
        return checked(src.read(SYSTEM_SIZE), SYSTEM_SIZE, SYSTEM_HASH, SYSTEM)


def read_payload(path):
    if path.stat().st_size not in (PAYLOAD_SIZE, PAYLOAD_SIZE + 2048):
        raise ValueError(f"{path.name} 长度不符。需要已解密的 2.0.4 OSOS。")
    data = path.read_bytes()
    if len(data) == PAYLOAD_SIZE + 2048:
        # One historical plaintext dump lost its last 16 bytes. Match the
        # entire known dump before restoring that tail, then verify the raw OSOS.
        if hashlib.sha256(data).hexdigest() == (
            "f4368251a58b2fdc7b46acf3178dae1d24bc1e029736240741015851256c65c4"
        ):
            data = data[:-16] + bytes.fromhex("73190613000000000000000000000000")
        data = data[2048:]
    return checked(data, PAYLOAD_SIZE, PAYLOAD_HASH, PAYLOAD)


def member(archive, name, size, expected):
    matches = [entry for entry in archive.infolist() if entry.filename == name]
    if len(matches) != 1 or matches[0].file_size != size:
        raise ValueError(f"固件包缺少唯一且长度正确的 {name}")
    with archive.open(matches[0]) as src:
        return checked(src.read(size + 1), size, expected, name)


def read_system(path):
    if path.name.lower() == SYSTEM.lower():
        with path.open("rb") as src:
            return checked(src.read(SYSTEM_SIZE + 1), SYSTEM_SIZE, SYSTEM_HASH, SYSTEM)
    if path.stat().st_size != IPSW_SIZE or sha256(path) != IPSW_HASH:
        raise ValueError("IPSW 校验失败。请重新下载 Apple 35.2.0.4 固件，保留 .ipsw 后缀。")
    with zipfile.ZipFile(path) as z:
        return member(z, SYSTEM, SYSTEM_SIZE, SYSTEM_HASH)


def read_bundle(path):
    if path.stat().st_size > SYSTEM_SIZE + PAYLOAD_SIZE + 65536:
        raise ValueError("固件包过大。请从原模拟器重新导出。")
    with zipfile.ZipFile(path) as z:
        if len(z.infolist()) != 2:
            raise ValueError("固件包只能包含系统分区和 OSOS。")
        return (
            member(z, SYSTEM, SYSTEM_SIZE, SYSTEM_HASH),
            member(z, PAYLOAD, PAYLOAD_SIZE, PAYLOAD_HASH),
        )


def from_config(path):
    cfg = json.loads(path.read_text(encoding="utf-8-sig"))
    return read_image(Path(cfg["seed"])), read_payload(Path(cfg["payload"]))


def find_inputs(root, selected=None):
    folders = (root / "firmware", root)
    if selected and selected.name.lower() == "paths.local.json":
        return from_config(selected)
    if selected and selected.suffix.lower() == ".c7fw":
        return read_bundle(selected)
    if not selected:
        bundles = [f for folder in folders for f in folder.glob("*.c7fw") if f.is_file()]
        if len(bundles) > 1:
            raise ValueError("找到多个 .c7fw，请只保留一个或手动选择。")
        if bundles:
            return read_bundle(bundles[0])
    if selected:
        folders = (selected.parent, *folders)

    def first(names):
        return next(
            (folder / n for folder in folders for n in names if (folder / n).is_file()), None
        )

    osos = first(OSOS_NAMES)
    system = first((IPSW, SYSTEM))
    if selected:
        if selected.suffix.lower() == ".ipsw" or selected.name.lower() == SYSTEM.lower():
            system = selected
        else:
            osos = selected
    if not osos:
        raise NeedPayload(
            "还缺已解密的 OSOS。Apple IPSW 单独无法启动。"
            "可直接导入自己的 .c7fw 或旧模拟器的 paths.local.json。"
        )
    payload = read_payload(osos)
    if not system:
        raise NeedSystem("已识别 OSOS。请下载 Apple 35.2.0.4 IPSW，或放入已有的系统分区文件。")
    return read_system(system), payload


def download(folder):
    """Only invoked after the user explicitly chooses the Apple download."""
    folder.mkdir(exist_ok=True, parents=True)
    final = folder / IPSW
    if final.exists():
        if sha256(final) == IPSW_HASH:
            return final
        raise FileExistsError(f"已存在同名文件且校验失败。请先移走 {final}")
    with tempfile.TemporaryDirectory(prefix="apple-", dir=folder) as temp:
        path = Path(temp) / IPSW
        with urllib.request.urlopen(APPLE, timeout=60) as response, path.open("xb") as out:
            if not response.url.startswith("https://"):
                raise ValueError("Apple 下载地址未使用 HTTPS。")
            remaining = IPSW_SIZE
            while data := response.read(1024 * 1024):
                remaining -= len(data)
                if remaining < 0:
                    raise ValueError("IPSW 下载长度异常。")
                out.write(data)
        if remaining or sha256(path) != IPSW_HASH:
            raise ValueError("IPSW 下载不完整或内容不符。")
        path.rename(final)
    return final


def export_bundle(output, system, payload):
    checked(system, SYSTEM_SIZE, SYSTEM_HASH, SYSTEM)
    checked(payload, PAYLOAD_SIZE, PAYLOAD_HASH, PAYLOAD)
    if output.exists():
        if read_bundle(output) == (system, payload):
            return
        raise FileExistsError(output)
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="export-", dir=output.parent) as temp:
        path = Path(temp) / BUNDLE
        with zipfile.ZipFile(path, "x") as z:
            for name, data in ((SYSTEM, system), (PAYLOAD, payload)):
                entry = zipfile.ZipInfo(name, (2009, 12, 17, 0, 0, 0))
                z.writestr(entry, data, compress_type=zipfile.ZIP_DEFLATED, compresslevel=2)
        if read_bundle(path) != (system, payload):
            raise ValueError("导出校验失败")
        path.rename(output)
