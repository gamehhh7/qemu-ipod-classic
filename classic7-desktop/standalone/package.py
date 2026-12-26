"""Assemble only allow-listed, redistributable desktop files in a fresh tree."""

import os
import re
import shutil
import socket
import time
import subprocess
import uuid
import zipfile
from pathlib import Path

import build_engine
from build_engine import digest
from native import ENGINE, HERE, ROOT
from verify_delivery import PRIVATE_AUDIO

NAME = "Classic7-R147-Windows-x64"
APP = "iPodClassic7.exe"
PYTHON_PATHS = "python314.zip\n.\n../../storage\n../../tools\n../../host\n../../host/frontend\n"


def copy(source, target):
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, target)


def runtime_dlls(engine, mingw):
    """Copy the actual transitive MinGW imports, never libraries found on PATH."""
    tools = mingw / "bin"
    pending = list(engine.iterdir())
    system = Path(os.environ["SystemRoot"]) / "System32"
    while pending:
        module = pending.pop()
        pe = subprocess.check_output([tools / "objdump.exe", "-p", module])
        for raw in re.findall(rb"DLL Name:\s*([^\r\n]+)", pe):
            name = raw.strip().decode("ascii")
            if Path(name).name != name:
                raise ValueError(f"Unsafe PE import: {name}")
            dest = engine / name
            if dest.exists():
                continue
            if (tools / name).is_file():
                copy(tools / name, dest)
                pending.append(dest)
            elif not (name.lower().startswith(("api-ms-", "ext-ms-")) or (system / name).is_file()):
                raise FileNotFoundError(f"{module.name} requires missing library {name}")


def launchers(folder):
    for name, option in [("创建虚拟磁盘", "--create-disk"), ("导出个人固件", "--export-firmware")]:
        (folder / (name + ".cmd")).write_bytes(
            ('@echo off\r\nstart "" /wait "%~dp0' + APP + '" ' + option + "\r\n").encode("ascii")
        )


def assemble(work, mingw, python, folder):
    folder.mkdir()
    engine = folder / "engine"
    copy(work / ENGINE, engine / ENGINE)
    for name in build_engine.DLL_CONFIG["dlls"]:
        copy(work / "engine" / name, engine / name)
    runtime_dlls(engine, mingw)
    embedded = folder / "runtime/python"
    with zipfile.ZipFile(python) as archive:
        archive.extractall(embedded)
    (embedded / "python314._pth").write_text(PYTHON_PATHS, encoding="ascii")
    bios = folder / "runtime/pc-bios"
    from build import source_tree

    copy(source_tree() / "pc-bios/keymaps/en-us", bios / "keymaps/en-us")
    (bios / "README.txt").write_text(
        "Classic 7 loads the verified user OSOS at startup.\n", "ascii"
    )

    for name in ("persistent_store", "wal_checkpoint", "project_paths"):
        copy(ROOT / f"storage/{name}.py", folder / f"storage/{name}.py")
    for name in ("ata", "firmware", "portable_setup"):
        copy(HERE / f"runtime/{name}.py", folder / f"storage/{name}.py")
    for name in ("create_windows_disk", "inspect_virtual_volume"):
        copy(ROOT / f"tools/{name}.py", folder / f"tools/{name}.py")
    for file in (ROOT / "host").rglob("*.py"):
        if not file.name.startswith("test_"):
            copy(file, folder / file.relative_to(ROOT))

    licenses = folder / "licenses"
    shutil.copytree(work / "licenses", licenses)
    shutil.copytree(mingw / "share/licenses", licenses / "msys2")
    for name in ("ffmpeg-configure.txt", "FFmpeg-LGPL-2.1.txt"):
        copy(work / "build" / name, licenses / name)
    copy(HERE / "SOURCES.txt", licenses / "SOURCES.txt")
    copy(embedded / "LICENSE.txt", licenses / "Python.txt")
    copy(HERE / "GUIDE.txt", folder / "使用指南.txt")
    copy(HERE / "FIRMWARE.txt", folder / "firmware/放入固件.txt")
    copy(ROOT / "CHANGELOG.md", folder / "CHANGELOG.md")
    for name in ("R145-review.md", "DEVICE-NOTES.md"):
        copy(ROOT / "docs" / name, folder / "docs" / name)
    launchers(folder)

    cs = sorted((ROOT / "src/desktop").glob("*.cs"))
    subprocess.run(
        [
            *build_engine.launcher_command(),
            "/target:winexe",
            "/platform:x64",
            "/main:PortableProgram",
            "/define:CLASSIC7_PORTABLE",
            "/out:" + str(folder / APP),
            *cs,
            *sorted((HERE / "desktop").glob("*.cs")),
        ],
        cwd=work,
        check=True,
    )
    return cs


def check_display(folder, env):
    """Require an RFB greeting, which also exercises the shipped keyboard map."""
    for display in range(90, 190):
        local = ("127.0.0.1", 5900 + display)
        with socket.socket() as probe:
            try:
                probe.bind(local)
                break
            except OSError:
                continue
    else:
        raise OSError("No loopback port for the display test")
    command = [
        folder / "engine" / ENGINE,
        "-L",
        "pc-bios",
        "-machine",
        "none",
        "-nodefaults",
        "-display",
        "none",
        "-S",
        "-vnc",
        f"127.0.0.1:{display}",
    ]
    with subprocess.Popen(
        command,
        cwd=folder / "runtime",
        env=env,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
    ) as proc:
        try:
            deadline = time.monotonic() + 15
            while proc.poll() is None and time.monotonic() < deadline:
                try:
                    with socket.create_connection(local, timeout=1) as sock:
                        with sock.makefile("rb") as stream:
                            if stream.read(12).startswith(b"RFB 003."):
                                return
                except OSError:
                    time.sleep(0.1)
            raise RuntimeError("No RFB greeting from the staged ARM engine")
        finally:
            if proc.poll() is None:
                proc.terminate()
            _, error = proc.communicate(timeout=10)
            if error:
                print(error.decode("utf-8", "replace")[:500])


def verify(work, folder, mingw, cs):
    print("Checking native audio/video, USB logic, input and rendering...", flush=True)
    build_engine.dependencies(work, work)
    windows = Path(os.environ["SystemRoot"])
    env = {
        key: value for key, value in os.environ.items() if not key.upper().startswith("CLASSIC7_")
    }
    env.update(
        PATH=os.pathsep.join(
            map(str, (folder / "engine", mingw / "bin", windows / "System32", windows))
        )
    )

    def run(args, extra_env=None):
        subprocess.run(args, cwd=work, check=True, timeout=180, env={**env, **(extra_env or {})})

    build_engine.test_binaries(mingw / "bin/cc.exe", work, run, cs)
    # Run the shipped programs without any compiler or development environment.
    env["PATH"] = os.pathsep.join(map(str, (windows / "System32", windows)))
    run([folder / "runtime/python/python.exe", "-B", "-X", "utf8", HERE / "test_portable.py"])
    run([folder / "engine" / ENGINE, "--version"])
    check_display(folder, env)
    run(
        [
            folder / "runtime/python/python.exe",
            "-B",
            "-X",
            "utf8",
            "-c",
            "import ata, portable_setup, desktop_host, ssl, sqlite3; assert len(ata.identify(16384)) == 512",
        ]
    )
    result = subprocess.run(
        [folder / APP, "--prepare-only"], cwd=folder, env=env, timeout=45, check=False
    )
    report = folder / "startup-error.txt"
    if result.returncode != 11 or not report.is_file() or (folder / "userdata").exists():
        detail = report.read_text("utf-8-sig") if report.exists() else str(result.returncode)
        raise ValueError("Expected a clean missing-firmware prompt. " + detail)
    report.unlink()


def pack(folder, target):
    # The manifest cannot hash itself, even on a second packaging pass.
    sums = folder / "SHA256SUMS"
    files = sorted(f for f in folder.rglob("*") if f != sums and f.is_file())
    for path in files:
        rel = path.relative_to(folder)
        if (
            rel.parts[0].lower() in ("userdata", "runs", "history", "references", "backup")
            or path.name.lower() in ("paths.local.json", "device-identity.json")
            or path.suffix.lower() in PRIVATE_AUDIO
            or path.suffix.lower() in (".img", ".ipsw", ".sqlite3", ".c7fw", ".bin", ".pyc")
        ):
            raise ValueError(f"Unexpected file in package: {rel}")
    sums.write_bytes(
        "".join(f"{digest(f)}  {f.relative_to(folder).as_posix()}\n" for f in files).encode("utf-8")
    )
    temporary = target.with_suffix(f".{uuid.uuid4().hex}.part")
    try:
        with zipfile.ZipFile(temporary, "x", zipfile.ZIP_DEFLATED, compresslevel=7) as z:
            for f in [*files, sums]:
                z.write(f, NAME + "/" + f.relative_to(folder).as_posix())
        with zipfile.ZipFile(temporary) as z:
            if z.testzip() is not None:
                raise ValueError("Package CRC check failed")
        temporary.replace(target)
    finally:
        temporary.unlink(missing_ok=True)


def make(work, mingw, python, output):
    folder = work / NAME
    cs = assemble(work, mingw, python, folder)
    verify(work, folder, mingw, cs)
    output.mkdir(parents=True, exist_ok=True)
    target = output / (NAME + ".zip")
    pack(folder, target)
    # Only publish a new unpacked directory. Never merge into an existing installation.
    dest = output / NAME
    if not dest.exists():
        shutil.copytree(folder, dest)
        print("Ready:", dest / APP)
    else:
        print("Existing unpacked directory preserved. Extract the new ZIP to a fresh folder.")
    print("Portable ZIP:", target)
    print("SHA256:", digest(target))
