"""Cross-platform install and runtime smoke test for Zwirl ML (Stage 20)."""

from __future__ import annotations

import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def main() -> int:
    repo_root = Path(__file__).resolve().parents[1]
    sys.path.insert(0, str(repo_root / "sdk" / "python"))
    import zwirl

    with tempfile.TemporaryDirectory() as tmp:
        zdir = zwirl.init(project_root=tmp, run_id="smoke-install")
        zwirl.log({"loss": 0.25}, step=1)
        h = zwirl.health(zwirl_dir=zdir, fix=True)
        assert h["healthy"], f"Health check failed: {h}"

    exe = shutil.which("zwirl")
    if exe:
        res = subprocess.run([exe, "--help"], capture_output=True, text=True, check=False)
        assert res.returncode == 0, res.stderr
    print("Zwirl ML install smoke test passed.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
