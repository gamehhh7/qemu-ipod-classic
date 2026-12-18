"""Build the configured ARM target from sources, including the desktop objects."""

import json
import os
import shutil
import subprocess
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import qemu as overlay

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
ENGINE = "qemu-system-arm-classic7.exe"


def stage_changes(source, dest):
    # The public tree keeps the R140 board changes separate from upstream QEMU.
    # Shadow just the affected directories so quoted sibling includes also see them.
    checkpoint = Path(
        os.environ.get("CLASSIC7_BASE_PATCHES", ROOT / "checkpoints/r140/qemu-source")
    )
    if (
        not checkpoint.is_dir()
        and not (source / "hw/arm/ipod_classic/ipod_classic_sysalv.c").is_file()
    ):
        raise FileNotFoundError("Missing board checkpoint. Use the full classic7-desktop branch.")
    touched = set()
    for tree in (checkpoint, HERE / "base"):
        for file in tree.rglob("*"):
            if file.suffix not in (".h", ".c", ".inc") or not file.is_file():
                continue
            rel = file.relative_to(tree)
            target = dest / rel
            if rel.parent not in touched:
                target.parent.mkdir(parents=True, exist_ok=True)
                for sibling in (source / rel.parent).glob("*"):
                    if sibling.is_file() and sibling.suffix in (".c", ".h", ".inc"):
                        shutil.copyfile(sibling, target.parent / sibling.name)
                touched.add(rel.parent)
            shutil.copyfile(file, target)


def quote_paths(flags, source, patches):
    original = source.as_posix()
    mapped = patches.as_posix()
    for i, arg in enumerate(flags):
        flag = "-I" if arg.startswith("-I") else ""
        path = arg[len(flag) :]
        if (path == original or path.startswith(original + "/")) and (
            flag or (i > 0 and flags[i - 1] == "-iquote")
        ):
            shadow = mapped + path[len(original) :]
            if Path(shadow).is_dir():
                yield flag + shadow
                if not flag:
                    yield "-iquote"
        if arg != "-g":
            yield arg


def build(source, work, mingw, jobs):
    generated = work / "generated"
    patches = work / "board"
    stage_changes(source, patches)
    tools = mingw / "bin"
    cc = tools / "cc.exe"
    recipe = json.loads((HERE / "targets.json").read_text("utf-8"))
    env = dict(os.environ)
    env["PATH"] = os.pathsep.join(
        map(str, (tools, Path(env["SYSTEMROOT"]) / "System32", env["SYSTEMROOT"]))
    )
    for key in ("C_INCLUDE_PATH", "CPATH", "LIBRARY_PATH", "COMPILER_PATH", "GCC_EXEC_PREFIX"):
        env.pop(key, None)
    maps = [
        f"-ffile-prefix-map={path.as_posix()}/={alias}/"
        for path, alias in (
            (source, "qemu"),
            (patches, "board"),
            (mingw, "mingw64"),
            (ROOT, "desktop"),
            (generated, "generated"),
            (work, "build"),
        )
    ]
    log_dir = work / "logs"
    log_dir.mkdir(exist_ok=True)

    def run(command, name):
        log = log_dir / (name.replace("/", "_") + ".log")
        with log.open("wb") as out:
            proc = subprocess.run(
                command, cwd=generated, env=env, stdout=out, stderr=subprocess.STDOUT, check=False
            )
        if proc.returncode:
            detail = log.read_text("utf-8", errors="replace")
            raise RuntimeError(f"Failed to build {name} ({proc.returncode}):\n{detail[:5000]}")

    def expand(s):
        return s.replace("@M@", mingw.as_posix()).replace("@Q@", source.as_posix())

    units = []
    for group in recipe:
        opts = list(quote_paths([expand(x) for x in group["flags"]], source, patches))
        for src, obj in group["units"]:
            path = expand(src)
            if src.startswith("@Q@/") and (patches / src[4:]).is_file():
                path = (patches / src[4:]).as_posix()
            (generated / obj).parent.mkdir(exist_ok=True, parents=True)
            units.append((obj, [cc, *opts, *maps, "-o", obj, "-c", path]))
    for cmd in overlay.commands(ROOT / "src", source, mingw, work):
        flags = list(quote_paths(cmd[1 : cmd.index("-MMD")], source, patches))
        target = cmd[cmd.index("-o") + 1]
        units.append((target.name, [cc, *flags, *maps, *cmd[cmd.index("-MMD") :]]))

    print(f"Compiling {len(units)} C files with {jobs} workers...", flush=True)
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        tasks = [pool.submit(run, cmd, name) for name, cmd in units]
        try:
            for count, future in enumerate(tasks, 1):
                future.result()
                if count % 50 == 0 or count == len(tasks):
                    print(f"  {count:4d} / {len(tasks)}", flush=True)
        except BaseException:
            for future in tasks:
                future.cancel()
            raise

    for group in recipe:
        if lib := group["archive"]:
            response = generated / (lib + ".rsp")
            response.write_text("\n".join(row[1] for row in group["units"]), encoding="utf-8")
            (generated / lib).unlink(missing_ok=True)
            run([tools / "ar.exe", "rcsD", lib, "@" + response.as_posix()], lib)
    run(
        [
            tools / "windres.exe",
            "-I" + source.as_posix(),
            "-I.",
            (source / "version.rc").as_posix(),
            "version.rc_version.o",
        ],
        "resource",
    )
    response = overlay.linker_file(ROOT / "build/link.rsp", work, source, mingw)
    print("Linking ARM engine...", flush=True)
    run([cc, "@" + response.as_posix()], "link")
    return work / ENGINE
