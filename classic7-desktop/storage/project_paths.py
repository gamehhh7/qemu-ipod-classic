"""Resolve private development paths without embedding them in the public tree."""

import json
import os
import sys
from pathlib import Path

PROJECT = Path(__file__).resolve().parents[1]


def configured_path(key):
    variable = "CLASSIC7_" + key.upper()
    value = os.environ.get(variable)
    config = PROJECT / "paths.local.json"
    if not value and config.is_file():
        value = json.loads(config.read_text(encoding="utf-8-sig")).get(key)
    if not value or not Path(value).is_absolute():
        raise ValueError(f"Set {variable} or {key!r} in {config} to an absolute path")
    return Path(value)


def bridge_source():
    path = configured_path("runtime") / "bridge" / "large-capacity" / "src"
    if not (path / "qemu_fc1307_backend.py").is_file():
        raise FileNotFoundError(f"Missing FC1307 runtime under {path}")
    return path


def use_bridge():
    """Select the configured FC1307 source before importing its modules."""
    source = str(bridge_source())
    if source not in sys.path:
        sys.path.insert(0, source)
