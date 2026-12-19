"""Stage and test the Windows desktop overlay without opening user media."""

import argparse
import datetime
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent
BUILD = ROOT / "build"
SRC = ROOT / "src"
TESTS = ROOT / "tests"
sys.path[:0] = [str(BUILD), str(ROOT / "storage")]
from project_paths import configured_path
from qemu import DISPLAY_FLAGS, commands, linker_file

from run_tests import run_tests

CS_TESTS = {
    "CaptureTest": "TestCapture",
    "KeyTest": "TestControls",
    "RfbTest": "TestRfb",
    "SessionTest": "TestSessions",
}
DLL_CONFIG = json.loads((BUILD / "codecs.json").read_text(encoding="utf-8"))
CORE = "qemu-system-arm-classic7.exe"


def digest(f):
    h = hashlib.sha256()
    with f.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            h.update(block)
    return h.hexdigest()


def prepare_codecs(prefix, engine, sdk):
    if prefix:
        prefix = prefix.resolve()
        for name in ("include", "lib"):
            shutil.copytree(prefix / name, sdk / name)
    else:
        archive = BUILD / "codec-sdk.zip"
        if not archive.is_file() or digest(archive) != DLL_CONFIG["sdk_sha256"]:
            raise ValueError("Missing or changed local SDK. Supply --ffmpeg-prefix.")
        with zipfile.ZipFile(archive) as z:
            for member in z.infolist():
                if not member.filename.startswith(("include/", "lib/")) or not (
                    sdk / member.filename
                ).resolve().is_relative_to(sdk):
                    raise ValueError("Invalid SDK path")
                z.extract(member, sdk)
    for name, sha in DLL_CONFIG["dlls"].items():
        dll = prefix / "bin" / name if prefix else ROOT / "engine" / name
        if not prefix and digest(dll) != sha:
            raise ValueError(f"Changed local codec library {name}")
        shutil.copyfile(dll, engine / name)


def launcher_command():
    csc = Path(os.environ["SystemRoot"]) / "Microsoft.NET/Framework64/v4.0.30319/csc.exe"
    return [
        csc,
        "/nologo",
        "/optimize+",
        "/codepage:65001",
        "/warn:4",
        "/warnaserror+",
        "/r:System.Windows.Forms.dll",
        "/r:System.Drawing.dll",
        "/r:System.Web.Extensions.dll",
    ]


def test_binaries(cc, temp, run, cs):
    sdk = temp / "codec-sdk"
    native = SRC / "native"
    for name in ("audio", "avc", "bitstream", "dsound", "display", "budget"):
        exe = temp / f"test-{name}.exe"
        cmd = [cc, "-Wall", "-O2", f"-I{native}", TESTS / f"test_{name}.c"]
        if name == "display":
            cmd.extend(DISPLAY_FLAGS)
        if name in {"avc", "audio", "bitstream"}:
            if name != "bitstream":  # The bitstream test includes the static codec helpers.
                cmd.append(native / "c7_dec.c")
            cmd.extend(
                [
                    f"-I{sdk / 'include'}",
                    f"-L{sdk / 'lib'}",
                    "-lavcodec",
                    "-lswresample",
                    "-lavutil",
                ]
            )
        run([*cmd, "-o", exe])
        run([exe])
    for name in ("sm1", "dma", "fifo", "usb", "piezo", "alarm"):
        exe = temp / f"test-{name}.exe"
        run(
            [
                cc,
                "-Wall",
                "-Werror",
                "-O2",
                f"-I{native}",
                f"-I{SRC / 'include'}",
                TESTS / f"test_{name}.c",
                "-o",
                exe,
            ]
        )
        if name == "dma":
            for enabled in ("1", "0"):
                run([exe], extra_env={"CLASSIC7_DMA_COMPARE": "1", "CLASSIC7_DMA_CACHE": enabled})
        else:
            run([exe])
    for name, entry in CS_TESTS.items():
        exe = temp / f"{name}.exe"
        run(
            [
                *launcher_command(),
                "/target:exe",
                "/main:" + entry,
                "/out:" + str(exe),
                *cs,
                TESTS / (name + ".cs"),
            ]
        )
        run([exe])


def dependencies(temp, out):
    inputs = set()
    prefix = SRC.as_posix() + "/"
    for dep in temp.glob("*.d"):
        deps = dep.read_text(encoding="utf-8").replace("\\\n", " ")
        for raw in re.findall(r"(?:\\ |[^\s])+", deps):
            name = raw.replace("\\ ", " ").replace("$$", "$").replace("\\#", "#").replace("\\", "/")
            if name.startswith(prefix):
                inputs.add(name[len(prefix) :])
    missing = {
        p.relative_to(SRC).as_posix() for p in SRC.rglob("*") if p.suffix in {".c", ".inc", ".h"}
    } - inputs
    if missing:
        raise ValueError(f"Native files not included in this build: {sorted(missing)}")
    (out / "native-inputs.txt").write_text("\n".join(sorted(inputs)) + "\n", encoding="utf-8")


def stage(dest, ffmpeg_prefix=None, jobs=4, skip_runtime_tests=False):
    out = dest.resolve()
    qemu = configured_path("qemu_source")
    qbuild = configured_path("qemu_build")
    mingw = configured_path("mingw")
    cc = mingw / "bin/cc.exe"
    if not cc.is_file() or not (qbuild / "qemu.syms").is_file() or not (qemu / "include").is_dir():
        raise ValueError("Check paths.local.json for MSYS2, QEMU source and build directories")
    if out.is_relative_to(ROOT) or out.is_relative_to(qbuild) or out.is_relative_to(qemu):
        raise ValueError("Use a new, separate staging directory")
    out.mkdir(parents=True, exist_ok=False)
    (out / "bin").mkdir()
    engine = out / "engine"
    engine.mkdir()
    with tempfile.TemporaryDirectory(dir=out, prefix="obj-") as folder:
        temp = Path(folder)
        prepare_codecs(ffmpeg_prefix, engine, temp / "codec-sdk")
        env = dict(
            os.environ,
            TMP=str(temp),
            TEMP=str(temp),
            PYTHONDONTWRITEBYTECODE="1",
            PATH=os.pathsep.join([str(engine), str(cc.parent), os.environ["PATH"]]),
        )

        def run(args, cwd=temp, extra_env=None):
            subprocess.run(args, cwd=cwd, env={**env, **(extra_env or {})}, check=True, timeout=180)

        cs = sorted((SRC / "desktop").glob("*.cs"))
        launcher = out / "bin/iPodClassic7.exe"
        run([*launcher_command(), "/target:winexe", "/out:" + str(launcher), *cs])
        rsp = linker_file(BUILD / "link.rsp", temp, qemu, mingw)
        with ThreadPoolExecutor(max_workers=jobs) as pool:
            list(pool.map(lambda cmd: run(cmd, qbuild), commands(SRC, qemu, mingw, temp)))
        run([cc, "@" + str(rsp)], qbuild)
        shutil.copyfile(temp / CORE, engine / CORE)
        dependencies(temp, out)
        test_binaries(cc, temp, run, cs)
        run_tests(temp, host_only=skip_runtime_tests)
    for file in [launcher, *sorted(engine.iterdir())]:
        print(digest(file), file)


if __name__ == "__main__":
    # No fixed drive requirement. stage() refuses to merge with an old build.
    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    default = Path(tempfile.gettempdir()) / f"classic7-build-{stamp}"
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--stage", type=Path, default=default, help="New output directory (default under TEMP)"
    )
    parser.add_argument("--ffmpeg-prefix", type=Path)
    parser.add_argument("--jobs", type=int, default=4, choices=range(1, 17))
    parser.add_argument(
        "--skip-runtime-tests", action="store_true", help="Skip FC1307-dependent checks only"
    )
    args = parser.parse_args()
    stage(args.stage, args.ffmpeg_prefix, args.jobs, args.skip_runtime_tests)
