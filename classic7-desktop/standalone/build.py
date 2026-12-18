"""One-click build from the complete classic7-desktop branch or its source ZIP."""

import argparse
import os
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path[:0] = [str(HERE), str(ROOT), str(ROOT / "build")]

import native
import toolchain


def source_tree():
    candidate = Path(os.environ.get("CLASSIC7_QEMU_SOURCE", ROOT.parent))
    if not (candidate / "include/qemu/osdep.h").is_file() and (ROOT / "paths.local.json").is_file():
        from storage.project_paths import configured_path

        candidate = configured_path("qemu_source")
    if not (candidate / "include/qemu/osdep.h").is_file():
        raise FileNotFoundError(
            "Use the full source ZIP. The QEMU tree next to classic7-desktop is missing."
        )
    return candidate.resolve()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--jobs",
        type=int,
        default=int(os.environ.get("CLASSIC7_JOBS", min(8, max(1, (os.cpu_count() or 2) - 2)))),
    )
    parser.add_argument(
        "--output", type=Path, default=Path(os.environ.get("CLASSIC7_OUTPUT", ROOT / "dist"))
    )
    parser.add_argument("--dependencies-only", action="store_true")
    args = parser.parse_args()
    if not 1 <= args.jobs <= 64:
        parser.error("Use 1 to 64 workers")
    cache = Path(
        os.environ.get("CLASSIC7_BUILD_CACHE", Path(os.environ["LOCALAPPDATA"]) / "Classic7/build")
    )
    cache = cache.resolve()
    cache.mkdir(exist_ok=True, parents=True)
    temp = cache / "tmp"
    temp.mkdir(exist_ok=True)
    os.environ["TMP"] = os.environ["TEMP"] = str(temp)
    tempfile.tempdir = str(temp)
    source = source_tree()
    csc = Path(os.environ["SystemRoot"]) / "Microsoft.NET/Framework64/v4.0.30319/csc.exe"
    if not csc.is_file():
        raise FileNotFoundError(
            "Install or repair Windows .NET Framework 4.8 to get the C# compiler."
        )
    mingw, inputs, python = toolchain.prepare(cache)
    if args.dependencies_only:
        print("Pinned build inputs verified.")
        return
    with tempfile.TemporaryDirectory(prefix="c7-", dir=temp) as folder:
        work = Path(folder)
        toolchain.unpack_build_inputs(inputs, work)
        native.build(source, work, mingw, args.jobs)
        import package

        package.make(work, mingw, python, args.output.resolve())


if __name__ == "__main__":
    main()
