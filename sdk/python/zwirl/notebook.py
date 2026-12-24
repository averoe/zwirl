"""Jupyter, Google Colab, and Kaggle notebook integration for Zwirl ML."""

from __future__ import annotations

import hashlib
import importlib.util
import json
import os
import tarfile
import time
from pathlib import Path
from typing import Any, Dict, List, Optional


def _has_module(name: str) -> bool:
    try:
        return importlib.util.find_spec(name) is not None
    except (ModuleNotFoundError, ValueError):
        return False


def detect_platform() -> str:
    if _has_module("google.colab"):
        return "colab"
    if Path("/kaggle").exists() or _has_module("kaggle_secrets"):
        return "kaggle"
    if os.environ.get("LIGHTNING_STUDIO_ID") or os.environ.get("TEAMSPACE_ID"):
        return "lightning"
    if os.environ.get("SAGEMAKER_INTERNAL_IMAGE_URI"):
        return "sagemaker"
    if os.environ.get("PAPERSPACE_NOTEBOOK_REPO_ID"):
        return "paperspace"
    return "jupyter"


def platform_limits(platform: Optional[str] = None) -> Dict[str, Any]:
    plat = platform or detect_platform()
    table: Dict[str, Dict[str, Any]] = {
        "colab": {"session_limit_s": 12 * 3600, "budget_gb": 15.0, "storage": "ephemeral_drive_mirror"},
        "kaggle": {"session_limit_s": 12 * 3600, "budget_gb": 20.0, "storage": "working_output_pack"},
        "lightning": {"session_limit_s": 4 * 3600, "budget_gb": 15.0, "storage": "persistent_studio"},
        "sagemaker": {"session_limit_s": 4 * 3600, "budget_gb": 15.0, "storage": "persistent_studio_lab"},
        "paperspace": {"session_limit_s": 6 * 3600, "budget_gb": 5.0, "storage": "public_free_tier"},
        "jupyter": {"session_limit_s": 0, "budget_gb": 0.0, "storage": "local_disk"},
    }
    return table.get(plat, table["jupyter"])


def get_secret(name: str, default: Optional[str] = None) -> Optional[str]:
    """Reads a secret safely from Colab userdata, Kaggle secrets, or environment variables."""
    platform = detect_platform()
    if platform == "colab":
        try:
            from google.colab import userdata  # type: ignore[import-not-found]

            val = userdata.get(name)
            if val is not None:
                return val
        except Exception:
            pass
    if platform == "kaggle":
        try:
            from kaggle_secrets import UserSecretsClient  # type: ignore[import-not-found]

            val = UserSecretsClient().get_secret(name)
            if val is not None:
                return val
        except Exception:
            pass
    return os.environ.get(name, default)


def parse_duration_seconds(spec: str) -> float:
    s = spec.strip().lower()
    if not s:
        raise ValueError("Empty duration specification")
    total = 0.0
    num = ""
    matched = False
    units = {"d": 86400.0, "h": 3600.0, "m": 60.0, "s": 1.0}
    for ch in s:
        if ch.isdigit() or ch == ".":
            num += ch
        elif ch in units and num:
            total += float(num) * units[ch]
            num = ""
            matched = True
        elif not ch.isspace():
            raise ValueError(f"Invalid duration specification: {spec!r}")
    if num:
        total += float(num)
        matched = True
    if not matched:
        raise ValueError(f"Invalid duration specification: {spec!r}")
    return total


class SessionTracker:
    """Tracks notebook cell execution order, hidden/out-of-order state, and session limits."""

    def __init__(self, session_id: Optional[str] = None) -> None:
        self.session_id = session_id or f"nb-{int(time.time())}"
        self.started_at = time.monotonic()
        self.limit_seconds: Optional[float] = None
        self.cells: List[Dict[str, Any]] = []
        self.out_of_order_flagged = False
        self._last_exec_count = 0

    def set_limit(self, limit_spec: str) -> None:
        self.limit_seconds = parse_duration_seconds(limit_spec)

    def should_stop(self, margin_seconds: float = 120.0) -> bool:
        if self.limit_seconds is None or self.limit_seconds <= 0:
            return False
        elapsed = time.monotonic() - self.started_at
        return elapsed >= max(0.0, self.limit_seconds - margin_seconds)

    def record_cell(
        self,
        source: str,
        exec_count: Optional[int] = None,
        cell_id: Optional[str] = None,
        error: Optional[str] = None,
    ) -> None:
        if exec_count is not None and exec_count <= self._last_exec_count:
            self.out_of_order_flagged = True
        if exec_count is not None:
            self._last_exec_count = exec_count
        self.cells.append(
            {
                "cell_id": cell_id,
                "exec_count": exec_count,
                "source": source,
                "error": error,
                "timestamp": time.time(),
            }
        )

    def code_hash(self) -> str:
        joined = "\n# --- cell ---\n".join(c["source"] for c in self.cells)
        return "b3:" + hashlib.blake2b(joined.encode("utf-8"), digest_size=32).hexdigest()


_SESSION = SessionTracker()


def session(limit: Optional[str] = None) -> SessionTracker:
    if limit is not None:
        _SESSION.set_limit(limit)
    return _SESSION


def should_stop(margin_seconds: float = 120.0) -> bool:
    return _SESSION.should_stop(margin_seconds=margin_seconds)


def mirror_pack(
    zwirl_dir: Any,
    mirror_dir: Any,
    seq: int = 1,
    budget_bytes: Optional[int] = None,
) -> Path:
    """Packs `.zwirl` metrics/checkpoints/media/ml.db into a numbered archive + manifest."""
    import sqlite3
    import tempfile

    zdir = Path(zwirl_dir)
    mdir = Path(mirror_dir)
    mdir.mkdir(parents=True, exist_ok=True)
    lease_path = mdir / "lease.json"
    lease_path.write_text(
        json.dumps({"session_id": _SESSION.session_id, "updated_at": time.time()}),
        encoding="utf-8",
    )

    pack_path = mdir / f"pack-{seq:06d}.tar.gz"
    with tarfile.open(pack_path, "w:gz") as tar:
        for sub in ("metrics", "checkpoints", "artifacts", "tables", "media"):
            p = zdir / sub
            if p.exists():
                tar.add(p, arcname=sub)
        ml_db = zdir / "ml.db"
        if ml_db.exists():
            with tempfile.TemporaryDirectory() as tmp:
                bak_db = Path(tmp) / "ml.db"
                src_conn = sqlite3.connect(str(ml_db), timeout=5.0)
                dst_conn = sqlite3.connect(str(bak_db))
                try:
                    src_conn.backup(dst_conn)
                finally:
                    dst_conn.close()
                    src_conn.close()
                tar.add(bak_db, arcname="ml.db")

    # Enforce optional mirror storage budget by pruning oldest pack files
    if budget_bytes is not None and budget_bytes > 0:
        packs = sorted(mdir.glob("pack-*.tar.gz"))
        while len(packs) > 1 and sum(p.stat().st_size for p in packs) > budget_bytes:
            oldest = packs.pop(0)
            oldest.unlink(missing_ok=True)

    manifest = mdir / "manifest.json"
    manifest.write_text(
        json.dumps(
            {
                "seq": seq,
                "pack": pack_path.name,
                "platform": detect_platform(),
                "code_hash": _SESSION.code_hash(),
                "out_of_order": _SESSION.out_of_order_flagged,
            }
        ),
        encoding="utf-8",
    )
    return pack_path


def resume_latest(mirror_dir: Any, target_zwirl_dir: Any) -> bool:
    """Restores the latest valid pack from a mirror directory into a local `.zwirl` store."""
    mdir = Path(mirror_dir)
    tdir = Path(target_zwirl_dir)
    manifest_path = mdir / "manifest.json"
    if not manifest_path.exists():
        return False
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        pack_path = mdir / manifest["pack"]
    except (json.JSONDecodeError, KeyError, OSError):
        return False
    if not pack_path.exists():
        return False

    tdir.mkdir(parents=True, exist_ok=True)
    try:
        with tarfile.open(pack_path, "r:gz") as tar:
            try:
                tar.extractall(path=tdir, filter="data")
            except TypeError:
                tar.extractall(path=tdir)
    except (tarfile.TarError, OSError, EOFError):
        return False
    return True


def resume_from_input(target_zwirl_dir: Path, input_root: Path = Path("/kaggle/input")) -> bool:
    """Finds a `zwirl-pack` under Kaggle `/kaggle/input` and restores it."""
    if not input_root.exists():
        return False
    for candidate in input_root.rglob("manifest.json"):
        if resume_latest(candidate.parent, target_zwirl_dir):
            return True
    return False


def load_ipython_extension(ipython: Any) -> None:
    """Registers IPython cell hooks and `%zwirl_*` magics on `%load_ext zwirl`."""
    try:
        from zwirl import init, log_json
        from zwirl.autolog import install_safe_hooks

        zdir = init()
        install_safe_hooks()

        if hasattr(ipython, "events"):
            def _post_run(result: Any) -> None:
                info = getattr(result, "info", None)
                src = getattr(info, "raw_cell", "") if info else ""
                cnt = getattr(result, "execution_count", None)
                err = repr(result.error_in_exec) if getattr(result, "error_in_exec", None) else None
                _SESSION.record_cell(src, exec_count=cnt, error=err)

            ipython.events.register("post_run_cell", _post_run)

        if hasattr(ipython, "register_magic_function"):
            def _zwirl_status(_line: str = "") -> Dict[str, Any]:
                return {
                    "platform": detect_platform(),
                    "cells_recorded": len(_SESSION.cells),
                    "out_of_order": _SESSION.out_of_order_flagged,
                    "code_hash": _SESSION.code_hash(),
                }

            def _zwirl_mirror(line: str = "") -> str:
                dst = Path(line.strip()) if line.strip() else (zdir / "mirror")
                p = mirror_pack(zdir, dst)
                log_json({"mirrored_pack": str(p)}, "notebook_mirror")
                return str(p)

            ipython.register_magic_function(_zwirl_status, "line", "zwirl_status")
            ipython.register_magic_function(_zwirl_mirror, "line", "zwirl_mirror")
    except Exception:
        pass
