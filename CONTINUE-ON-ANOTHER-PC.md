# Moving Classic 7 Desktop to a new Windows PC

For a new install, get the [R146 portable ZIP](https://github.com/gamehhh7/qemu-ipod-classic/releases/download/classic7-r146/Classic7-R146-Windows-x64.zip) and extract the full directory. Copy your private .c7fw file into `firmware` and launch `iPodClassic7.exe`. The optional USB/IP driver is installed separately. See the [desktop guide](classic7-desktop/README.md) and [release notes](classic7-desktop/CHANGELOG.md).

To move an existing portable library, safely eject and disconnect the virtual iPod, close the application and move the entire folder. To upgrade, copy the complete `userdata` into an untouched new extraction before running it. Keep the system image, identity, RTC backup (if present) and all SQLite sidecars together. Check the date, time and time zone on the iPod before using an alarm. Use a single writer.

For the development installation with the external FC1307 firmware, preserve the original `userdata`, `backup`, `paths.local.json` and base disk. Keep the base image at its original absolute path. Follow the [development migration guide](classic7-desktop/MIGRATION-HANDOFF.md). Importing a development configuration into a fresh portable install extracts firmware only. It does not migrate the library.

To compile on another PC, use the full [source ZIP](https://github.com/gamehhh7/qemu-ipod-classic/archive/refs/tags/classic7-r146.zip) and double-click `Build-Classic7.cmd`. The output will appear under `classic7-desktop\dist`.
