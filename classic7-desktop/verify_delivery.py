"""Verify the R147 source and development installation without opening firmware, user data or USB."""

import argparse
import hashlib
import re
import stat
from pathlib import Path

ROOT = Path(__file__).resolve().parent
SOURCE_TREES = ("src", "storage", "host", "tests", "tools", "build", "docs", "standalone")
SOURCE_FILES = (
    ".clang-format",
    ".csharpierrc.json",
    ".gitignore",
    ".gitattributes",
    "README.md",
    "Build.cmd",
    "R144-20261219.md",
    "CHANGELOG.md",
    "R141-20261212.md",
    "R142-20261213.md",
    "R143-20261218.md",
    "MIGRATION-HANDOFF.md",
    "paths.example.json",
    "build_engine.py",
    "run_tests.py",
    "verify_delivery.py",
)
RUNTIME = {
    "bin/iPodClassic7.exe",
    "engine/qemu-system-arm-classic7.exe",
    "engine/avcodec-63.dll",
    "engine/avutil-61.dll",
    "engine/swresample-7.dll",
}
SOURCE_SUMS = "SOURCE-SHA256SUMS"
INSTALL_SUMS = "SHA256SUMS"
SDK = "build/codec-sdk.zip"
PRIVATE_AUDIO = {
    ".aac",
    ".aif",
    ".aiff",
    ".amr",
    ".caf",
    ".flac",
    ".m4a",
    ".m4r",
    ".mid",
    ".midi",
    ".mov",
    ".mp3",
    ".mp4",
    ".ogg",
    ".opus",
    ".pcm",
    ".raw",
    ".s16",
    ".tone",
    ".wav",
    ".wma",
}


def digest(file):
    h = hashlib.sha256()
    with file.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            h.update(block)
    return h.hexdigest()


def checked(path, directory=False):
    info = path.lstat()
    if (
        stat.S_ISLNK(info.st_mode)
        or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT
        or not (stat.S_ISDIR if directory else stat.S_ISREG)(info.st_mode)
    ):
        raise ValueError(f"Unexpected file type or link at {path}")
    return path


def members(root, sub):
    directory = checked(root / sub, True)
    for entry in sorted(directory.iterdir()):
        if entry.is_dir():
            checked(entry, True)
            if entry.name != "__pycache__":
                yield from members(root, entry.relative_to(root))
        else:
            if entry.suffix.lower() in PRIVATE_AUDIO:
                raise ValueError(f"Unexpected audio file in release: {entry.name}")
            yield checked(entry).relative_to(root).as_posix()


def inventory(root, source=False):
    paths = set(SOURCE_FILES)
    for sub in SOURCE_TREES:
        paths.update(members(root, sub))
    if source:
        paths.discard(SDK)
    else:
        paths.update((SOURCE_SUMS, SDK))
        runtime = set(members(root, "bin")) | set(members(root, "engine"))
        if runtime != RUNTIME:
            raise ValueError(f"Unexpected or missing runtime files: {sorted(runtime ^ RUNTIME)}")
        paths.update(runtime)
    return {name: digest(checked(root / name)) for name in sorted(paths)}


def manifest(data):
    return "".join(f"{data[key]}  {key}\n" for key in sorted(data))


def verify(root, source=False):
    path = checked(root / (SOURCE_SUMS if source else INSTALL_SUMS))
    # Names in a manifest are never opened. Read exclusively from the
    # independently enumerated release tree and compare canonical entries.
    expected = {}
    seen = set()
    for line in path.read_text(encoding="utf-8").splitlines():
        match = re.fullmatch(r"([0-9a-f]{64})  ([^\\:\x00-\x1f]+)", line)
        if not match:
            raise ValueError("Malformed checksum entry")
        sha, name = match.groups()
        if (
            any(part in {"", ".", ".."} or part.endswith((" ", ".")) for part in name.split("/"))
            or name.casefold() in seen
        ):
            raise ValueError(f"Duplicate or invalid release path: {name}")
        expected[name] = sha
        seen.add(name.casefold())
    actual = inventory(root, source)
    mismatches = [
        k for k in sorted(actual.keys() | expected.keys()) if actual.get(k) != expected.get(k)
    ]
    if mismatches:
        raise ValueError(f"{len(mismatches)} missing, extra or modified files: {mismatches[:8]}")
    return len(actual)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", action="store_true", help="Check only the public source tree")
    args = parser.parse_args()
    try:
        count = verify(ROOT, args.source)
    except (OSError, ValueError) as exc:
        parser.exit(1, f"R147 verification failed: {exc}\n")
    print(f"R147 {'source' if args.source else 'installation'} verified, {count} files")
