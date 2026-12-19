"""Compile the desktop-specific objects against a configured ARM softmmu tree.

Keep the two USB header versions separate. The common USB implementation and
the desktop controller were built against different private declarations.
"""

import re
from pathlib import Path

# Relative to src/. Each tuple is (source, object stem, include group).
TARGETS = (
    ("native/c7_dec.c", "c7_dec", "codec"),
    ("native/sm1.c", "sm1", "sound"),
    ("native/i2s.c", "i2s", "sound"),
    ("native/icount.c", "icount", "common"),
    ("native/pl080.c", "pl080", "common"),
    ("native/audio.c", "audio", "audio"),
    ("native/mixeng.c", "mixeng", "audio"),
    ("native/dsound.c", "dsound", "audio"),
    ("native/vnc.c", "vnc", "ui"),
    ("native/pmu.c", "pmu", "board"),
    ("native/i2c.c", "i2c", "board"),
    ("native/wheel.c", "wheel", "board"),
    ("native/board.c", "board", "board"),
    ("native/disp.c", "disp", "board"),
    ("native/base/core.c", "core", "usb-common"),
    ("native/base/raw-packet.c", "raw_packet", "usb-common"),
    ("native/base/ipod-raw-packet-bridge.c", "bridge", "usb-bridge"),
    ("native/base/ura_adapter.c", "ura_adapter", "usb-bridge"),
    ("native/base/ipod-host-xfer.c", "host_xfer", "usb-bridge"),
    ("native/base/ipod-native-host.c", "native_host", "usb-bridge"),
    ("native/base/ipod_classic_clk.c", "ipod_classic_clk", "clock"),
    ("usb/device_lifecycle.c", "controller", "device"),
    ("usb/ipod-host-server.c", "server", "device"),
    ("usb/wake_observer.c", "wake_observer", "device"),
    ("audio/observed_timer.c", "timerfast", "device"),
)

FLAGS = """
-m64 -mcx16 -Wall -std=gnu11 -O2 -g -fstack-protector-strong
-Wundef -Wwrite-strings -Wmissing-prototypes -Wstrict-prototypes
-Wredundant-decls -Wold-style-declaration -Wold-style-definition
-Wtype-limits -Wformat-security -Wformat-y2k -Winit-self -Wignored-qualifiers
-Wempty-body -Wnested-externs -Wendif-labels -Wexpansion-to-defined
-Wimplicit-fallthrough=2 -Wmissing-format-attribute -Wno-missing-include-dirs
-Wno-shift-negative-value -Wno-psabi -Wshadow=local
-D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -D_LARGEFILE_SOURCE
-fno-strict-aliasing -fno-common -fwrapv -fno-pie -no-pie
-Werror=implicit-function-declaration -Werror=incompatible-pointer-types
""".split()


def flags(group, src, qemu, mingw, sdk):
    native = src / "native"
    if group == "codec":
        return ["-O2", "-Wall", f"-I{native}", f"-I{sdk / 'include'}"]

    platform = Path("hw/arm/ipod_classic")
    headers = src / "include"
    compat = native / "base/include"
    local = [native, src]
    special = {
        "audio": [*local, qemu / "audio"],
        "ui": [qemu / "ui", *local, qemu / "audio"],
        "common": local,
        "sound": [*local, src / "audio", headers, headers / platform, qemu / platform],
        "board": [*local, src / "usb", headers, headers / platform],
        "usb-common": [
            qemu / "hw/usb",
            compat,
            headers,
            compat / platform,
            headers / platform,
            qemu / platform,
        ],
        "usb-bridge": [compat, headers, compat / platform, headers / platform, qemu / platform],
        "clock": [headers, compat, compat / platform, headers / platform, qemu / platform],
        "device": [headers, headers / platform, qemu / platform],
    }
    quote = special[group] + [
        ".",
        qemu,
        qemu / "include",
        qemu / "host/include/x86_64",
        qemu / "host/include/generic",
        qemu / "tcg/i386",
    ]
    args = [arg for path in quote for arg in ("-iquote", str(path))]
    if group in {"common", "audio", "ui", "sound", "board"}:
        args.append(f"-I{native}")
    if group in {"common", "audio", "ui", "usb-common"}:
        args += [
            "-Ilibcommon.fa.p",
            "-Iui",
            f"-I{qemu / 'ui'}",
            "-DNCURSES_WIDECHAR=1",
            "-Dmain=SDL_main",
        ]
    else:
        args += [
            "-Ilibqemu-arm-softmmu.fa.p",
            "-I.",
            f"-I{qemu}",
            "-Itarget/arm",
            f"-I{qemu / 'target/arm'}",
            "-Iqapi",
            "-Itrace",
            "-Iui",
            "-Iui/shader",
            "-DNEED_CPU_H",
            '-DCONFIG_TARGET="arm-softmmu-config-target.h"',
            '-DCONFIG_DEVICES="arm-softmmu-config-devices.h"',
        ]
    for directory in (
        "include/pixman-1",
        "include/SDL2",
        "include/glib-2.0",
        "lib/glib-2.0/include",
        "include/ncursesw",
    ):
        args.append(f"-I{mingw / directory}")
    return [*FLAGS, *args]


# Enable GCC's costed vector loops with scalar tails only for the compositor.
# Keep the baseline x64 instruction set and all other targets' flags unchanged.
DISPLAY_FLAGS = ("-fvect-cost-model=dynamic",)


def commands(src, qemu, mingw, temp):
    cc = mingw / "bin/cc.exe"
    for source, name, group in TARGETS:
        args = flags(group, src, qemu, mingw, temp / "codec-sdk")
        if name == "disp":
            args.extend(DISPLAY_FLAGS)
        # Keep staged build paths out of diagnostics and the shipped PE.
        args.extend(
            [
                f"-ffile-prefix-map={src.parent.as_posix()}/=desktop/",
                f"-ffile-prefix-map={(src / 'native').as_posix()}/=src/",
                f"-ffile-prefix-map={temp.as_posix()}/=src/",
                f"-ffile-prefix-map={qemu.as_posix()}/=qemu/",
            ]
        )
        yield [
            cc,
            *[s.replace("\\", "/") for s in args],
            "-MMD",
            "-MF",
            temp / (name + ".d"),
            "-o",
            temp / (name + ".obj"),
            "-c",
            (src / source).as_posix(),
        ]


def linker_file(template, temp, qemu, mingw):
    order = template.read_text(encoding="utf-8").splitlines()
    expected = sorted(name for _, name, _ in TARGETS)
    actual = sorted(m[1] for line in order if (m := re.fullmatch(r"@WORK@/(\w+)\.obj", line)))
    if actual != expected or len(expected) != len(set(expected)):
        raise ValueError("link.rsp must include every desktop object exactly once")

    def expand(arg):
        arg = (
            arg.replace("@WORK@", temp.as_posix())
            .replace("@QEMU@", qemu.as_posix())
            .replace("@MINGW@", mingw.as_posix())
        )
        return '"' + arg + '"' if any(c.isspace() for c in arg) else arg

    path = temp / "link.rsp"
    path.write_text("\n".join(map(expand, order)) + "\n", encoding="utf-8")
    return path
