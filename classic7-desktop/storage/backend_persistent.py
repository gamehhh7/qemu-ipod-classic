"""Desktop adapter for the stock FC1307 R3 text protocol.

Keep controller, ATA and wire handling in the external runtime. Only the
overlay transaction, bounded evidence and read-ahead policy live here.
"""

import base64
import hashlib
import json
import os
import sys
import time
from contextlib import ExitStack, closing
from pathlib import Path

from project_paths import use_bridge

use_bridge()
import fc1307_ipc_server as server
import qemu_fc1307_backend as backend
from persistent_store import PersistentStore

DIAGNOSTICS = os.environ.get("CLASSIC7_DIAGNOSTICS") == "1"
HISTORY = 8
LOG_LIMIT = 4 * 1024 * 1024
MODULES = (
    "fc1307_ipc_server",
    "fc1307_backend",
    "m51core_merged",
    "apple_controller_backend",
    "qemu_fc1307_backend",
    "qemu_fc1307_router",
    "ata_controller",
    "fc1307_adapter",
    "persistent_store",
)


class DesktopRouter(server.GuestTaskfileRouter):
    def _media_plan(self, lba, effective, direction):
        # This hook is evidence-only. Actual transfers still pass through the
        # image-backed FC1307 and all controller checks, including write guards.
        if direction == "read":
            self.bridge.store._cow.prefetch(lba, effective)
        if DIAGNOSTICS:
            return super()._media_plan(lba, effective, direction)
        if direction in ("read", "write"):
            return {"lba": lba, "count": effective, "direction": direction}
        return None

    def trim_history(self):
        # Only trim completed records. The facade can be recreated by RESET.
        facade = self.facade
        for items in (
            self.trace,
            self.ef_calls,
            self.bridge.command_evidence,
            self.bridge.identify_evidence,
            facade.records,
            facade.calls,
            facade.faults,
            facade.adapter.command_log,
            facade.adapter.faults,
            facade.controller.faults,
        ):
            if len(items) > HISTORY:
                del items[:-HISTORY]


class Diagnostics:
    def __init__(self, path):
        self.path = path
        self.log = path.open("xb")
        self.count = 0
        self.limit = min(32, max(0, int(os.environ.get("CLASSIC7_PROFILE_COMMANDS", "0"))))
        self.profile = None
        if self.limit:
            import cProfile

            self.profile = cProfile.Profile()

    def write_json(self, name, obj):
        self.path.with_name(name).write_text(json.dumps(obj, indent=2), encoding="utf-8")

    def save_profile(self):
        import pstats

        stats = pstats.Stats(self.profile)
        hot = sorted(stats.stats.items(), key=lambda x: x[1][3], reverse=True)[:24]
        functions = [
            dict(
                file=k[0],
                line=k[1],
                function=k[2],
                primitive_calls=v[0],
                calls=v[1],
                self_s=v[2],
                cumulative_s=v[3],
            )
            for k, v in hot
        ]
        self.write_json(
            "ACTUAL-BACKEND-PROFILE.json",
            dict(actual_first_commands=self.count, functions=functions),
        )

    def save_modules(self):
        files = {}
        for name in MODULES:
            path = Path(sys.modules[name].__file__)
            files[name] = dict(file=str(path), sha256=hashlib.sha256(path.read_bytes()).hexdigest())
        self.write_json("LOADED-MODULES.json", files)

    def record(self, line, response, failed, start, work, commit):
        self.count += 1
        if self.log is None:
            return
        try:
            if self.count == 1:
                self.save_modules()
            if self.profile and self.count == self.limit:
                self.save_profile()
            identify = line.startswith(("IDENTIFY", "TASKFILE 236 "))
            if not (
                DIAGNOSTICS
                or failed
                or identify
                or work + commit >= 0.05
                or self.count == 1
                or self.count % 256 == 0
            ):
                return
            if self.log.tell() >= LOG_LIMIT:
                return
            # Never log a guest write payload, even in diagnostics mode.
            parts = response.split(maxsplit=8)
            request = line.split(maxsplit=12)[:12]
            item = dict(
                n=self.count,
                t=time.time(),
                wall_s=time.perf_counter() - start,
                work_s=work,
                commit_s=commit,
                req=" ".join(request)[:256],
                resp=" ".join(parts[:8])[:256],
                persistent_cow=True,
                origin="QEMU_TCP_ONLY",
                r3="real8051",
            )
            if DIAGNOSTICS or identify:
                payload = (
                    base64.b64decode(parts[8])
                    if len(parts) > 8 and parts[8].strip() != "-"
                    else b""
                )
                item.update(
                    decoded_payload_bytes=len(payload),
                    payload_sha256=hashlib.sha256(payload).hexdigest(),
                )
                if identify and len(payload) == 512:
                    self.path.with_name("ACTUAL-ATA-IDENTIFY.bin").write_bytes(payload)
            data = (json.dumps(item, separators=(",", ":")) + "\n").encode("ascii")
            if self.log.tell() + len(data) <= LOG_LIMIT:
                self.log.write(data)
                self.log.flush()
        except (OSError, KeyError, ValueError, TypeError) as exc:
            # A failed diagnostic write cannot undo a committed ATA transaction.
            self.close()
            print(f"Disabling IPC diagnostics: {exc}", file=sys.stderr)

    def close(self):
        if self.log is not None:
            try:
                self.log.close()
            except OSError:
                pass
            self.log = None


def response_failed(response):
    if response == "BYE\n":
        return False
    if not response.startswith("RESULT "):
        return True
    # Parse only the status byte. The trailing data can span many sectors.
    end = response.find(" ", 7)
    return end < 0 or bool(int(response[7:end]) & 1)


class DesktopHandler(server.FC1307IpcHandler):
    def handle_text(self, line):
        store = self.router.bridge.store
        stats = self.diagnostics
        start = time.perf_counter()
        store.begin()
        try:
            if stats.profile and stats.count < stats.limit:
                stats.profile.enable()
            try:
                response = super().handle_text(line)
            finally:
                if stats.profile:
                    stats.profile.disable()
            done = time.perf_counter()
            failed = response_failed(response)
            if failed:
                store.rollback()
            else:
                store.commit()
        except BaseException:
            store.rollback()
            raise
        finally:
            self.router.trim_history()
        stats.record(line, response, failed, start, done - start, time.perf_counter() - done)
        return response


def main():
    # Upstream exposes factories as imported classes. Bind them only inside
    # this dedicated server process, never when tests import the adapter.
    with ExitStack() as lifetime:

        def open_store(*args, **kwargs):
            store = lifetime.enter_context(closing(PersistentStore(*args, **kwargs)))
            store.enable_checkpoints()
            return store

        backend.FileBackedStore = open_store
        server.GuestTaskfileRouter = DesktopRouter
        server.FC1307IpcHandler = DesktopHandler
        log = lifetime.enter_context(closing(Diagnostics(Path(os.environ["HIGH_LBA_IPC_LOG"]))))
        DesktopHandler.diagnostics = log
        return server.main()


if __name__ == "__main__":
    sys.exit(main())
