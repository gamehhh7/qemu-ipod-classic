# Windows Classic7 R142

Start with the [release notes](CHANGELOG.md), [device notes](acceptance/recovery-20261212/DEVICE-NOTES.md) and [build instructions](acceptance/recovery-20261212/BUILD.md). The [measurement report](acceptance/recovery-20261212/EVIDENCE.json) separates the shipped build, instrumented tests and earlier comparisons.

Prepare the ARM softmmu MinGW64 build tree for QEMU source `1c33be87c7e97b56053142ae9d7f0686feaed504` and a separate FFmpeg 9.1 prefix with H.264, AAC and ALAC decoders enabled as described in [ffmpeg-configure.txt](acceptance/recovery-20261212/ffmpeg-configure.txt). Adapt the recorded build paths to your machine. Run `python build_engine.py --stage <new-directory> --ffmpeg-prefix <prefix>` in this folder. The installed project also supports its local SDK.

The installed project runs `bin/iPodClassic7.exe` with the core and three decoder libraries in `engine`. Keep the runtime, private configuration, read-only storage seed, firmware and personal overlay separate from Git. Use a consistent backup of the entire userdata directory with the emulator stopped. Run a single writer per overlay. Do not format a disk that already holds a library.

The tested firmware is revB 2.0.4. Coverage includes 44.1 and 48 kHz MP3 and Apple Lossless, natural sleep with Hold wake and progressive Baseline H.264 I/P with AAC-LC. The decoder model operates at the register and DMA level. Host stalls longer than queued sound can cause silence. Physical output latency, external USB and device sync were outside this run.
