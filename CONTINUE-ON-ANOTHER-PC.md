# Continue Windows Classic7 work on another PC

Use the [R143 build and migration guide](classic7-desktop/MIGRATION-HANDOFF.md), [changelog](classic7-desktop/CHANGELOG.md) and [test results](classic7-desktop/R143-20261218.md). Verify a checkout from the `classic7-desktop` directory with `python -B verify_delivery.py --source`.

This branch supplies source, tests and documentation. Bring your own compatible firmware, base image and build dependencies. Safely eject and disconnect the virtual iPod before stopping the emulator. Back up the complete `userdata` directory with its sidecar files and device identity. Keep the base image at the same absolute path. Test on a separate copy and use one writer per virtual disk.
