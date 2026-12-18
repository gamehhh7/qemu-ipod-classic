"""Stage pinned, side-by-side MinGW tools. No pacman, elevation or global PATH."""

import hashlib
import json
import os
import shutil
import tarfile
import tempfile
import time
import urllib.request
import zipfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path, PurePosixPath

HERE = Path(__file__).resolve().parent
LOCK = json.loads((HERE / "dependencies.json").read_text("utf-8"))


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def fetch(cache, entry):
    url = entry.get("url") or LOCK["msys2"] + entry["file"]
    path = cache / "downloads" / url.rsplit("/", 1)[1]
    path.parent.mkdir(parents=True, exist_ok=True)

    def valid(file):
        return (
            file.is_file()
            and file.stat().st_size == entry["size"]
            and digest(file) == entry["sha256"]
        )

    if valid(path):
        return path
    if os.environ.get("CLASSIC7_OFFLINE") == "1":
        raise ValueError(f"Offline cache missing or damaged: {path}")
    print("Getting", path.name, flush=True)
    for attempt in range(3):
        tmp = path.with_suffix(f".{os.getpid()}.part")
        try:
            request = urllib.request.Request(url, headers={"User-Agent": "Classic7-builder"})
            with urllib.request.urlopen(request, timeout=120) as src, tmp.open("wb") as dst:
                if not src.url.startswith("https://"):
                    raise ValueError("Refusing a non-HTTPS redirect")
                remaining = entry["size"]
                while chunk := src.read(1024 * 1024):
                    remaining -= len(chunk)
                    if remaining < 0:
                        raise ValueError("Unexpected file size")
                    dst.write(chunk)
            if not valid(tmp):
                raise ValueError("Size or SHA-256 mismatch")
            tmp.replace(path)
            return path
        except (OSError, ValueError) as error:
            if attempt == 2:
                raise RuntimeError(f"Cannot verify {url}. Cache path: {path}") from error
            time.sleep(attempt + 1)
        finally:
            tmp.unlink(missing_ok=True)


def member(root, name):
    part = PurePosixPath(name)
    if (
        part.is_absolute()
        or ".." in part.parts
        or ":" in name
        or "\\" in name
        or not part.parts
        or part.parts[0] != "mingw64"
    ):
        raise ValueError(f"Invalid package path: {name}")
    return root.joinpath(*part.parts)


def unpack(archive, root):
    links = []
    with tarfile.open(archive, "r|zst") as package:
        for info in package:
            if not info.name.startswith("mingw64/") or info.isdir():
                continue
            dest = member(root, info.name)
            dest.parent.mkdir(exist_ok=True, parents=True)
            if info.islnk():
                links.append((dest, member(root, info.linkname)))
            elif info.isfile():
                with package.extractfile(info) as src, dest.open("wb") as out:
                    shutil.copyfileobj(src, out)
            else:
                raise ValueError(f"Unsupported archive entry: {info.name}")
    # Materialize compiler aliases on volumes without hard-link support, too.
    for dest, src in links:
        shutil.copyfile(src, dest)


def prepare(cache):
    recipes = LOCK["packages"]
    print("Verifying pinned toolchain and platform inputs...", flush=True)
    with ThreadPoolExecutor(max_workers=4) as pool:
        *packages, platform, python = pool.map(
            lambda item: fetch(cache, item), [*recipes, LOCK["sdk"], LOCK["python"]]
        )
    key = hashlib.sha256(json.dumps(recipes, sort_keys=True).encode()).hexdigest()[:16]
    target = cache / ("toolchain-" + key)
    if not (target / "ready").is_file():
        print("Unpacking MinGW into", target, flush=True)
        with tempfile.TemporaryDirectory(prefix="unpack-", dir=cache) as directory:
            temp = Path(directory) / "payload"
            for package in packages:
                unpack(package, temp)
            (temp / "ready").write_text(key, encoding="ascii")
            temp.rename(target)
    return target / "mingw64", platform, python


def unpack_build_inputs(package, work):
    with zipfile.ZipFile(package) as z:
        z.extractall(work)
    with zipfile.ZipFile(work / "build/codec-sdk.zip") as z:
        z.extractall(work / "codec-sdk")
