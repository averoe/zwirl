#!/usr/bin/env python3
"""Cross-platform wheel builder for Zwirl (Linux, macOS, Windows)."""
from __future__ import annotations

import argparse
import platform
import shutil
import subprocess
import sys
from pathlib import Path


def detect_platform_tag() -> str:
    sys_name = platform.system().lower()
    mach = platform.machine().lower()
    if sys_name == "windows":
        return "win_amd64" if "64" in mach or "amd64" in mach or "x86_64" in mach else "win32"
    if sys_name == "darwin":
        return "macosx_11_0_arm64" if "arm" in mach else "macosx_10_15_x86_64"
    return "manylinux_2_17_aarch64" if "aarch64" in mach or "arm64" in mach else "manylinux_2_17_x86_64"


def main() -> int:
    parser = argparse.ArgumentParser(description="Build platform wheel for zwirl")
    parser.add_argument("--build-dir", default="build/mingw", help="CMake build directory containing zwirl binaries")
    parser.add_argument("--platform-tag", default="", help="Override wheel platform tag")
    args = parser.parse_args()

    repo = Path(__file__).resolve().parents[1]
    bdir = (repo / args.build_dir).resolve()
    bin_dst = repo / "sdk" / "python" / "zwirl" / "bin"
    bin_dst.mkdir(parents=True, exist_ok=True)

    ext = ".exe" if platform.system().lower() == "windows" else ""
    cli_bin = bdir / "src" / "cli" / f"zwirl{ext}"
    hub_bin = bdir / "src" / "hub" / f"zwirl-hub{ext}"
    for b in (cli_bin, hub_bin):
        if not b.exists():
            print(f"Missing native binary: {b}", file=sys.stderr)
            return 1
        shutil.copy2(b, bin_dst / b.name)

    dist_dir = repo / "sdk" / "python" / "dist"
    shutil.rmtree(dist_dir, ignore_errors=True)
    subprocess.run([sys.executable, "-m", "build", str(repo / "sdk" / "python")], check=True)

    tag = args.platform_tag or detect_platform_tag()
    wheels = list(dist_dir.glob("zwirl-*-py3-none-any.whl"))
    for w in wheels:
        subprocess.run([sys.executable, "-m", "wheel", "tags", "--platform-tag", tag, "--remove", str(w)], check=True)
    print(f"Built platform wheel in {dist_dir} with tag {tag}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
