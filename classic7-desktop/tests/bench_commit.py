"""Compare two implementations on alternating 64 KiB writes with full WAL sync."""

import argparse
import base64
import importlib
import json
import os
import statistics
import sys
import tempfile
from contextlib import ExitStack, closing
from pathlib import Path
from time import perf_counter_ns


def load_backend(root):
    # Support both source trees and unpacked portable builds. Keep each pair
    # of modules bound together, including the checkpoint implementation.
    paths = sys.path[:]
    names = ("ata", "persistent_store", "wal_checkpoint")
    previous = {key: sys.modules.pop(key) for key in names if key in sys.modules}
    try:
        sys.path[:0] = [str(root / "standalone/runtime"), str(root / "storage")]
        ata = importlib.import_module("ata")
        for name in names:
            if not Path(sys.modules[name].__file__).resolve().is_relative_to(root):
                raise RuntimeError(f"Missing local module {name} under {root}")
        return ata
    finally:
        sys.path[:] = paths
        for name in names:
            sys.modules.pop(name, None)
        sys.modules.update(previous)


def writer(ata, stack, image, overlay, checkpoints):
    store = ata.PersistentStore(image, overlay=overlay, initialize=True)
    disk = stack.enter_context(closing(store))
    if disk.db.execute("PRAGMA synchronous").fetchone()[0] != 2:
        raise ValueError("Expected synchronous=FULL")
    if checkpoints:
        disk.enable_checkpoints()
        if disk.checkpoints is None:
            raise RuntimeError("Requested checkpoint worker unavailable")
    session = ata.Session(disk)
    header = b"TASKFILE 53 0 128 0 8 0 0 0 0 64 65536 "
    lines = [header + base64.b64encode(bytes([n]) * 65536) for n in (65, 66)]
    commit = disk.commit
    commit_ns = 0

    def timed_commit():
        nonlocal commit_ns
        start = perf_counter_ns()
        commit()
        commit_ns = perf_counter_ns() - start

    disk.commit = timed_commit

    def run(index):
        nonlocal commit_ns
        commit_ns = 0
        start = perf_counter_ns()
        if session.request(header + b"-") != ata.WAIT or session.request(lines[index]) != ata.OK:
            raise ValueError("Write failed")
        total = perf_counter_ns() - start
        if not commit_ns or disk.db.in_transaction or disk[2175] != bytes([65 + index]) * 512:
            raise ValueError("Uncommitted or invalid data")
        return ((total - commit_ns) / 1000, commit_ns / 1000, total / 1000)

    return run


def compare(roots, folder, samples, group_size, checkpoints):
    os.environ.pop("CLASSIC7_VIRTUAL_DISK_JSON", None)
    image = folder / "seed.img"
    image.write_bytes(bytes(4096 * 512))
    rows = [[], []]
    with ExitStack() as stack:
        writers = [
            writer(
                load_backend(root.resolve()), stack, image, folder / f"disk{i}.sqlite3", checkpoints
            )
            for i, root in enumerate(roots)
        ]
        for turn in range(8):
            for i in (0, 1) if turn % 2 == 0 else (1, 0):
                writers[i](turn % 2)
        # Reverse the order after each group to balance first-writer effects.
        for group, start in enumerate(range(0, samples, group_size)):
            for i in (0, 1) if group % 2 == 0 else (1, 0):
                for turn in range(start, min(start + group_size, samples)):
                    rows[i].append(writers[i](turn % 2))
    results = {}
    for col, key in enumerate(("outside_commit_us", "commit_us", "total_us")):
        old, new = [[row[col] for row in group] for group in rows]
        diff = [b - a for a, b in zip(old, new, strict=True)]
        results[key] = {
            "before": round(statistics.median(old), 2),
            "after": round(statistics.median(new), 2),
            "mean_before": round(statistics.mean(old), 2),
            "mean_after": round(statistics.mean(new), 2),
            "median_paired_delta": round(statistics.median(diff), 2),
            "wins": sum(x < 0 for x in diff),
            "pairs": samples,
        }
    return results


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[1])
    parser.add_argument("--temp", type=Path)
    parser.add_argument("--samples", type=int, default=192)
    parser.add_argument("--group-size", type=int, default=1, help="Writes before switching disks")
    parser.add_argument("--checkpoints", action="store_true", help="Run the normal WAL worker")
    args = parser.parse_args()
    if not 1 <= args.group_size <= args.samples:
        parser.error("Require 1 <= group size <= samples")
    with tempfile.TemporaryDirectory(dir=args.temp, prefix="classic7-commit-") as tmp:
        values = compare(
            [args.baseline, args.root], Path(tmp), args.samples, args.group_size, args.checkpoints
        )
        print(json.dumps(values, indent=2))
