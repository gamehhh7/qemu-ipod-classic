"""Run host and storage tests in isolation, without attaching a Windows device."""

import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent
HOST = ROOT / "host"


def run_tests(temp=None, host_only=False):
    with tempfile.TemporaryDirectory(dir=temp, prefix="classic7-check-") as work:
        env = {k: v for k, v in os.environ.items() if not k.upper().startswith("CLASSIC7_")}
        if "CLASSIC7_RUNTIME" in os.environ:
            env["CLASSIC7_RUNTIME"] = os.environ["CLASSIC7_RUNTIME"]
        env.update(
            PYTHONPATH=os.pathsep.join([str(HOST), str(HOST / "frontend")]),
            TMP=work,
            TEMP=work,
            TMPDIR=work,
            PYTHONDONTWRITEBYTECODE="1",
            PYTHONIOENCODING="utf-8",
            PYTHONUTF8="1",
        )
        env.pop("PYTHONOPTIMIZE", None)
        env.pop("HIGH_LBA_IPC_LOG", None)

        def run(*args):
            subprocess.run(
                [sys.executable, "-B", *args], cwd=work, env=env, check=True, timeout=120
            )

        run(ROOT / "tests/test_delivery.py")
        run(ROOT / "standalone/test_portable.py")
        for folder in (HOST, HOST / "frontend"):
            run("-m", "unittest", "discover", "-s", folder)
        if not host_only:
            for script in ("test_persistence", "test_transactions", "test_backend_tcp"):
                run(ROOT / "storage" / (script + ".py"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--temp", type=Path)
    parser.add_argument("--host-only", action="store_true", help="Skip FC1307-dependent tests")
    args = parser.parse_args()
    run_tests(args.temp, args.host_only)
