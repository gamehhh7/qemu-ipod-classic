# Standalone Windows x64 build

Download and extract the complete [R146 source archive](https://github.com/gamehhh7/qemu-ipod-classic/archive/refs/tags/classic7-r146.zip). Launch `Build-Classic7.cmd` at the repository root, or run `Build.cmd` one level above this directory. Do not move the desktop subtree away from QEMU. A short local path is recommended on machines without Windows long-path support.

The build runs in user space. The bootstrap verifies the embedded Python distribution with SHA-256 before execution. The Python builder verifies the pinned packages, unpacks an isolated compiler, builds the ARM target and WinForms application, runs smoke tests, and writes an allow-listed ZIP. Windows x64 with .NET Framework 4.8 is required. No administrative install is performed.

## Inputs

- [dependencies.json](dependencies.json) pins the Python archive, 40 MSYS2 MinGW64 packages and the release build-inputs archive. An incomplete download cannot replace a verified file. Package downloads come from python.org, repo.msys2.org and the matching GitHub release.
- [targets.json](targets.json) lists the actual compilation units, ordered archives and compiler flags for QEMU 8.2 ARM softmmu on Windows x64. `@Q@` names the source root and `@M@` the isolated MinGW prefix. [native.py](native.py) combines the upstream base, the checked-in [board checkpoint](../checkpoints/r140/qemu-source), [Windows compatibility sources](base) and [desktop sources](../src). The desktop-specific object map and final link order live in [build/qemu.py](../build/qemu.py) and [link.rsp](../build/link.rsp).
- [Classic7-win64-build-inputs-r144.zip](https://github.com/gamehhh7/qemu-ipod-classic/releases/download/classic7-r144/Classic7-win64-build-inputs-r144.zip) freezes the configured platform files, including trace and QAPI sources, generated decoder tables, headers, resource definitions and symbol lists. These are compiled with the checked-in sources. The archive contains no prebuilt QEMU object files or Apple firmware. It also contains the matching FFmpeg headers, import libraries and three dynamically linked decoder libraries.
- [FFmpeg recipe](ffmpeg-configure.txt) and [component sources](SOURCES.txt) document the redistributable dependencies. The build uses a preconfigured Windows target. Changes to QAPI schemas, device selection, instruction decoders or trace events require regeneration of the corresponding platform inputs.

## Command line

Run these commands in the desktop directory. The first invocation populates the dependency cache. The second verifies and builds from that cache without network access.

```powershell
$env:CLASSIC7_NO_PAUSE = '1'
$env:CLASSIC7_BUILD_CACHE = 'D:\Classic7Cache'
.\Build.cmd --dependencies-only
$env:CLASSIC7_OFFLINE = '1'
.\Build.cmd --jobs 4 --output 'D:\Classic7Build'
```

The default cache is `%LOCALAPPDATA%\Classic7\build`. To prefill a second PC, copy the verified `downloads` directory to the corresponding cache path. The extracted compiler is disposable. By default the script creates a fresh working directory on every build and removes that directory after completion. It preserves existing unpacked installations and replaces only the known ZIP in the chosen output directory.

## Verification and private files

Run `python -B verify_delivery.py --source` in the desktop directory to verify the public desktop tree. `python -B run_tests.py --host-only` uses synthetic disks and does not require the original FC1307 microcontroller runtime. The default one-click build also exercises the embedded Python, native code, C# tests and local RFB handshake.

The first firmware setup is offline unless the user selects the Apple download. With the application closed, `iPodClassic7.exe --prepare-only` checks the disk or initializes it if compatible firmware is present. Missing OSOS returns 11, missing system firmware returns 12. In a development checkout with an existing private configuration, `python -B standalone/runtime/portable_setup.py --export D:\Private\Classic7-2.0.4.c7fw` exports only the two hash-verified firmware components.

Never publish firmware, user disks, configuration, personal device identifiers, media, snapshots or raw logs. For setup, migration and USB requirements see the [Chinese guide](GUIDE.txt).
