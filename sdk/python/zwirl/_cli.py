"""Console script shims that invoke bundled native `zwirl` and `zwirl-hub` binaries."""

from __future__ import annotations

import os
import shutil
import stat
import subprocess
import sys
from pathlib import Path
from typing import List, Optional


def _find_binary(name: str) -> Optional[Path]:
    exe_name = f"{name}.exe" if os.name == "nt" else name
    bundled = Path(__file__).resolve().parent / "bin" / exe_name
    if bundled.is_file():
        if os.name != "nt":
            mode = bundled.stat().st_mode
            if not (mode & stat.S_IXUSR):
                bundled.chmod(mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
        return bundled

    on_path = shutil.which(exe_name) or shutil.which(name)
    if on_path:
        return Path(on_path)
    return None


def _run_binary(name: str, args: List[str]) -> int:
    binary = _find_binary(name)
    if binary is None:
        sys.stderr.write(
            f"Error: native '{name}' binary not found in package or PATH. "
            "Install a platform wheel from PyPI/GitHub Releases or build from source.\n"
        )
        return 1
    proc = subprocess.run([str(binary), *args], check=False)
    return int(proc.returncode)


def main() -> int:
    return _run_binary("zwirl", sys.argv[1:])


def main_hub() -> int:
    return _run_binary("zwirl-hub", sys.argv[1:])
