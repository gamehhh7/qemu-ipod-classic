"""Ask Windows to safely eject only the current proved virtual USB instance."""

import ctypes as c
import datetime
import json
import sys
from ctypes import wintypes as w
from pathlib import Path

from virtual_pnp_inventory import inventory, require_virtual

proof = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8-sig"))
expected = require_virtual(proof)
target = Path(sys.argv[2])
if target.exists():
    raise FileExistsError(target)
current = require_virtual(inventory())
if current["instance"] != expected["instance"]:
    raise SystemExit("Virtual owner changed, will not eject")
cm = c.WinDLL("cfgmgr32")
node = w.ULONG()
locate = cm.CM_Locate_DevNodeW
locate.argtypes = [c.POINTER(w.ULONG), w.LPWSTR, w.ULONG]
locate.restype = w.ULONG
rc = locate(c.byref(node), c.create_unicode_buffer(current["instance"]), 0)
if rc:
    raise SystemExit("Current virtual node disappeared")
veto = w.ULONG()
name = c.create_unicode_buffer(1024)
eject = cm.CM_Request_Device_EjectW
eject.argtypes = [w.ULONG, c.POINTER(w.ULONG), w.LPWSTR, w.ULONG, w.ULONG]
eject.restype = w.ULONG
rc = eject(node.value, c.byref(veto), name, len(name), 0)
result = dict(
    utc=datetime.datetime.now(datetime.timezone.utc).isoformat(),
    instance=current["instance"],
    fresh_parent_chain=current["parent_chain"],
    CONFIGRET=rc,
    veto_type=veto.value,
    veto_name=name.value,
    physical_device=False,
    reboot=False,
    acceptance="Windows eject result only; persisted file must be read after a new backend",
)
with target.open("x", encoding="utf-8") as report:
    json.dump(result, report, ensure_ascii=False, indent=2)
print(json.dumps(result, ensure_ascii=False))

if rc:
    raise SystemExit(1)
