"""Portable ATA/CompactFlash command service for the Classic 7 Windows target.

Implements the guest-visible subset of the FC1307 text protocol in software.
The separate development backend can still execute real 8051 firmware.
"""

import argparse
import base64
import os
import socket
import sqlite3
import struct
import sys
from contextlib import closing
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "storage"))
from persistent_store import MAX_TRANSFER, PersistentStore, SECTOR

READ = {0x20, 0x21, 0x24, 0x25, 0x29, 0xC4, 0xC8, 0xC9}
WRITE = {0x30, 0x31, 0x34, 0x35, 0x39, 0xC5, 0xCA}
EXTENDED = {0x24, 0x25, 0x29, 0x34, 0x35, 0x39}
MAX_LINE = 4 * 1024 * 1024
OK = b"RESULT 80 0 0 ok ok 0 0 -\n"
WAIT = b"RESULT 88 0 0 awaiting_pio_write none 0 0 -\n"
ERROR = b"RESULT 81 4 0 fail_closed invalid 0 0 -\n"
FAIL_IO = b"RESULT 81 64 0 fail_closed disk_io 0 0 -\n"
RESET = b"RESULT 0 0 0 reset none 0 0 -\n"


def identify(capacity):
    """CFA identify words, with capacity derived from the actual virtual disk."""
    cylinders = min(16383, max(1, capacity // (16 * 63)))
    low, high = capacity & 0xFFFF, capacity >> 16
    words = [0] * 256
    words[0:9] = [0x848A, cylinders, 0, 16, 0, 576, 63, high, low]
    words[47:54] = [0x8001, 0, 0x0F00, 0, 0x0200, 0, 3]
    words[54:62] = [cylinders, 16, 63, low, high, 0x0100, low, high]
    words[63:69] = [0x107, 3, 120, 120, 240, 120]
    words[82:88] = [0x8801, 0x5004, 0x4000, 0x8800, 0x5004, 0x4000]
    words[160], words[163], words[164] = 0x81F4, 0x12, 0x8B5B
    data = bytearray(struct.pack("<256H", *words))
    for start, size, value in [
        (10, 20, b"C7VIRTUAL00000000001"),
        (23, 8, b"1.0"),
        (27, 40, b"Classic 7 Virtual CF"),
    ]:
        text = value.ljust(size)
        data[start * 2 : start * 2 + size : 2] = text[1::2]
        data[start * 2 + 1 : start * 2 + size : 2] = text[::2]
    return data


def response(payload):
    return b"RESULT 88 0 0 ok ok 0 %d %s\n" % (len(payload), base64.b64encode(payload))


class Session:
    def __init__(self, disk):
        self.disk = disk
        self.pending = None
        self.info = response(identify(len(disk)))

    def transfer(self, lba, count, data):
        disk = self.disk
        if data is None:
            # A single SELECT has its own read snapshot; never take the WAL
            # writer lock to read a track or encode the response.
            return response(disk.read_sectors(lba, count))
        disk.begin()
        try:
            disk.write_sectors(lba, count, data)
            disk.commit()
            return OK
        except BaseException:
            disk.rollback()
            raise

    def request(self, line):
        # The grant belongs to exactly the next data phase. Neither a bad
        # payload nor an intervening taskfile may leave a stale write armed.
        pending, self.pending = self.pending, None
        if line == b"RESET":
            return RESET
        if line == b"IDENTIFY":
            return self.info
        parts = line.split(None, 12)
        if len(parts) != 13 or parts[0] != b"TASKFILE":
            return ERROR
        if any(len(x) > 7 or not x.isdigit() for x in parts[1:12]):
            return ERROR
        values = tuple(map(int, parts[1:12]))
        op, feature, raw, *registers, device, length = values
        if not (
            0 <= op < 256
            and 0 <= feature < 65536
            and 0 <= raw < 65536
            and all(0 <= n < 256 for n in (*registers, device))
        ):
            return ERROR
        token = parts[-1]
        if op not in WRITE and (length != 0 or token != b"-"):
            return ERROR
        if op == 0xEC:
            return self.info
        if op == 0xEF:
            return OK if feature in (2, 3, 0x55, 0x66, 0x82, 0xAA, 0xCC) else ERROR
        if op in (0xE0, 0xE1, 0xE7, 0xEA):
            # No guest write cache. FULL commits precede every success response.
            return OK
        if op not in READ and op not in WRITE:
            return ERROR
        if op in EXTENDED:
            count = raw or 65536
            lba = int.from_bytes(bytes(registers), "little")
        else:
            count = (raw & 255) or 256
            lba = int.from_bytes(bytes(registers[:3]), "little") | ((device & 15) << 24)
        if count > MAX_TRANSFER or lba + count > len(self.disk):
            return ERROR
        if op in READ:
            return self.transfer(lba, count, None)
        if token == b"-":
            if pending is not None or length not in (0, count * SECTOR):
                return ERROR
            self.pending = values[:-1]
            return WAIT
        if pending != values[:-1] or length != count * SECTOR:
            return ERROR
        if len(token) != 4 * ((length + 2) // 3):
            return ERROR
        try:
            data = base64.b64decode(token, validate=True)
        except ValueError:
            return ERROR
        if len(data) != length:
            return ERROR
        return self.transfer(lba, count, data)


def serve(disk, port):
    with socket.socket() as listener:
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        listener.bind(("127.0.0.1", port))
        listener.listen(2)
        print("IPC server (text protocol) / portable ATA", file=sys.stderr, flush=True)
        while True:
            connection, _ = listener.accept()
            with connection, connection.makefile("rb") as stream:
                connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                session = Session(disk)
                try:
                    while line := stream.readline(MAX_LINE):
                        if not line.endswith(b"\n"):
                            break
                        line = line.rstrip(b"\r\n")
                        if line == b"SHUTDOWN":
                            connection.sendall(b"BYE\n")
                            return
                        try:
                            reply = session.request(line)
                        except ValueError:
                            reply = ERROR
                        except (sqlite3.Error, OSError) as exc:
                            print("ATA storage failure:", exc, file=sys.stderr, flush=True)
                            reply = FAIL_IO
                        connection.sendall(reply)
                except ConnectionError:
                    pass


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--tcp", required=True)
    parser.add_argument("--image", required=True, type=Path)
    args = parser.parse_args()
    address, port = args.tcp.rsplit(":", 1)
    if address != "127.0.0.1" or not os.environ.get("CLASSIC7_VIRTUAL_DISK_JSON"):
        parser.error("The portable backend requires loopback and an initialized disk")
    with closing(PersistentStore(args.image)) as disk:
        disk.enable_checkpoints()
        serve(disk, int(port))


if __name__ == "__main__":
    main()
