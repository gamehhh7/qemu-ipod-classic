"""Benchmark portable ATA requests on synthetic media, without QEMU or USB."""

import argparse
import base64
import json
import os
import statistics
import sys
import tempfile
from contextlib import closing
from pathlib import Path
from time import perf_counter_ns


def measure(call, samples, iterations):
    elapsed = []
    for _ in range(samples):
        start = perf_counter_ns()
        for _ in range(iterations):
            call()
        elapsed.append((perf_counter_ns() - start) / (1000 * iterations))
    return round(statistics.median(elapsed), 2)


def bench(root, folder, samples):
    sys.path[:0] = [str(root / "standalone/runtime"), str(root / "storage")]
    import ata
    from persistent_store import PersistentStore

    # No path or environment setting from a running installation is used.
    os.environ.pop("CLASSIC7_VIRTUAL_DISK_JSON", None)
    image, overlay = folder / "seed.img", folder / "disk.sqlite3"
    sector = bytes(range(256)) * 2
    image.write_bytes(sector * 4096)
    geometry = folder / "geometry.json"
    geometry.write_text(json.dumps({"virtual_sectors_512": 131072, "zero_from_sector_512": 2048}))

    def connect(initialize=False):
        return closing(
            PersistentStore(image, overlay=overlay, geometry=geometry, initialize=initialize)
        )

    result = {}
    with connect(True) as disk:
        session = ata.Session(disk)

        def read(lba, count, expected):
            regs = b" ".join(str(n).encode() for n in lba.to_bytes(6, "little"))
            line = b"TASKFILE 37 0 %d %s 64 0 -" % (count, regs)
            reply = session.request(line)
            if (
                not reply.startswith(b"RESULT 88 ")
                or base64.b64decode(reply.split()[-1]) != expected
            ):
                raise ValueError("Incorrect read")
            return lambda: session.request(line)

        def timed_read(name, lba, count, expected):
            call = read(lba, count, expected)
            result[name + "_us"] = measure(call, samples, max(8, 4096 // count))

        timed_read("base_128", 0, 128, sector * 128)
        timed_read("zero_1024", 2048, 1024, bytes(512 * 1024))
        # Two alternating patterns require an actual update and a FULL commit.
        header = b"TASKFILE 53 0 128 0 8 0 0 0 0 64 65536 "
        patterns = [header + base64.b64encode(bytes([n]) * 65536) for n in (65, 66)]
        index = 0

        def write():
            nonlocal index
            index ^= 1
            if (
                session.request(header + b"-") != ata.WAIT
                or session.request(patterns[index]) != ata.OK
            ):
                raise ValueError("Write failed")

        write()
        result["durable_overwrite_128_us"] = measure(write, samples, 12)
        read(2048, 128, bytes([65 + index]) * 65536)
        # Populate a 32 MiB overlay for warm COW reads and open/close timing.
        block = b"c" * (4096 * 512)
        for first in range(2048, 2048 + 65536, 4096):
            if session.transfer(first, 4096, block) != ata.OK:
                raise ValueError("Seeding failed")
        for count in (1, 8, 128, 1024):
            timed_read(f"cow_{count}", 2048, count, block[: count * 512])

    def reopen():
        with connect() as disk:
            if disk[2048] != b"c" * 512:
                raise ValueError("Persistence failed")

    reopen()
    result["reopen_32MiB_us"] = measure(reopen, samples, 3)
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[1])
    parser.add_argument("--temp", type=Path)
    parser.add_argument("--samples", type=int, default=7)
    args = parser.parse_args()
    if args.samples < 1:
        parser.error("At least one sample is required")
    with tempfile.TemporaryDirectory(dir=args.temp, prefix="classic7-ata-") as tmp:
        print(json.dumps(bench(args.root.resolve(), Path(tmp), args.samples), indent=2))
