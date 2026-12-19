"""A local USB host for the retail firmware's own preferences-save transition."""

import os
import struct
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PREFERENCES = "iPod_Control/Device/Preferences"


def configure(walk, identity):
    value = identity["configuration_descriptor"]["value"]
    if not 1 <= value <= 255 or identity["current_configuration"] not in (0, value):
        raise ValueError("Unexpected guest configuration")
    if not identity["current_configuration"]:
        walk.control(struct.pack("<BBHHH", 0, 9, value, 0, 0))
    if walk.control(bytes.fromhex("8008000000000100")) != bytes([value]):
        raise OSError("Guest did not confirm its configuration")
    # The device saves its own settings after configuration, before handing
    # the volume to the host. There is no SCSI request or host-side FAT write.
    time.sleep(1.5)
    tools = str(ROOT / "tools")
    if tools not in sys.path:
        sys.path.insert(0, tools)
    from inspect_virtual_volume import inspect

    folder = ROOT / "userdata"
    base = Path(os.environ.get("CLASSIC7_DOCK_SEED", folder / "system/seed.img"))
    for attempt in range(4):
        if attempt:
            time.sleep(0.5)
        snapshot = inspect(folder, base, {}, only=PREFERENCES)
        if any(
            row["size"] > 0 and row["path"].casefold() == PREFERENCES.casefold()
            for row in snapshot["files"]
        ):
            return {"configuration": value, "preferences_present": True, "windows": False}
    raise OSError("No saved Preferences file")
