"""Build R141 in a separate staging folder, including launcher and validation."""
from pathlib import Path
import runpy
if __name__ == "__main__":
    runpy.run_path(str(Path(__file__).resolve().parent / "acceptance/recovery-20261212/rebuild.py"),run_name="__main__")
