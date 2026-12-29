"""Zwirl ML Python helper, autologging, checkpoint resume, and notebook integration."""

from __future__ import annotations

import atexit
import base64
import hashlib
import json
import math
import os
import pickle
import shutil
import signal
import socket
import sqlite3
import struct
import tempfile
import threading
import time
import zlib
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional

_LOCK = threading.Lock()
_PREEMPT_CALLBACKS: List[Callable[[], None]] = []
_SIGNAL_INSTALLED = False
_PREV_SIGTERM: Any = None
_DROPPED_METRICS = 0
_ACTIVE_RUN_ID: Optional[str] = None
_ACTIVE_ZWIRL_DIR: Optional[Path] = None
_RUN_STEPS: Dict[str, int] = {}
_SAVE_STEPS: Dict[str, int] = {}
_SEG_HANDLES: Dict[Path, Any] = {}
_CREATED_DIRS: set[Path] = set()
_KEEP_HANDLES_OPEN = False
_MIRROR_CONFIG: Optional[Dict[str, Any]] = None


def _crc32(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def _validate_safe_name(name: str, label: str = "name") -> str:
    if not name or not isinstance(name, str):
        raise ValueError(f"Invalid {label}: empty")
    if len(name) > 128:
        raise ValueError(f"Invalid {label}: length {len(name)} exceeds 128 characters")
    if name in (".", "..") or "/" in name or "\\" in name or ".." in name or "\x00" in name:
        raise ValueError(f"Unsafe {label}: {name!r}")
    return name


def _encode_series_filename(name: str) -> str:
    out: List[str] = []
    for ch in name:
        if ch.isalnum() or ch in "-_.":
            out.append(ch)
        else:
            for b in ch.encode("utf-8"):
                out.append(f"%{b:02X}")
    encoded = "".join(out) or "series"
    if len(encoded) > 160:
        digest = hashlib.sha256(name.encode("utf-8")).hexdigest()[:16]
        encoded = f"{encoded[:120]}_{digest}"
    return encoded


def _default_zwirl_dir(root: Optional[Path] = None) -> Path:
    env_dir = os.environ.get("ZWIRL_DIR")
    if env_dir and root is None:
        return Path(env_dir)
    base = Path(root) if root else Path.cwd()
    return base / ".zwirl"


def _close_seg_handles() -> None:
    with _LOCK:
        for fh in _SEG_HANDLES.values():
            try:
                fh.flush()
                fh.close()
            except Exception:
                pass
        _SEG_HANDLES.clear()


atexit.register(_close_seg_handles)


class _SessionContext:
    """Context manager that keeps segment handles open for high-throughput logging."""

    def __enter__(self) -> "_SessionContext":
        global _KEEP_HANDLES_OPEN
        with _LOCK:
            _KEEP_HANDLES_OPEN = True
        return self

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        global _KEEP_HANDLES_OPEN
        with _LOCK:
            _KEEP_HANDLES_OPEN = False
        _close_seg_handles()


def session() -> _SessionContext:
    """Returns a context manager that pools open segment handles and flushes on exit."""
    return _SessionContext()


def _crc32(data: bytes) -> int:
    import zlib

    return zlib.crc32(data) & 0xFFFFFFFF


def _default_zwirl_dir(root: Optional[Path] = None) -> Path:
    base = Path(root) if root else Path.cwd()
    return base / ".zwirl"


def _ipc_endpoint(project_root: Path) -> str:
    tag = hashlib.blake2b(str(project_root.resolve()).encode("utf-8"), digest_size=8).hexdigest()
    if os.name == "nt":
        return rf"\\.\pipe\zwirl-{tag}"
    return f"/tmp/zwirl-{tag}.sock"


def _send_ipc(endpoint: str, payload: Dict[str, Any]) -> Optional[Dict[str, Any]]:
    raw = (json.dumps(payload) + "\n").encode("utf-8")
    try:
        if os.name == "nt":
            with open(endpoint, "r+b", buffering=0) as pipe:
                pipe.write(raw)
                pipe.flush()
                line = pipe.readline()
                return json.loads(line.decode("utf-8")) if line else None
        else:
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
                sock.settimeout(1.0)
                sock.connect(endpoint)
                sock.sendall(raw)
                chunks: List[bytes] = []
                while True:
                    b = sock.recv(4096)
                    if not b:
                        break
                    chunks.append(b)
                    if b"\n" in b:
                        break
                data = b"".join(chunks).decode("utf-8").strip()
                return json.loads(data) if data else None
    except Exception:
        return None


def _write_metric_segment(zwirl_dir: Path, run_id: str, name: str, step: int, value: float) -> None:
    ts_ms = int(time.time() * 1000)
    header = struct.pack("<qqd", int(step), ts_ms, float(value))
    rec = header + struct.pack("<I", _crc32(header))
    if _KEEP_HANDLES_OPEN:
        fast_key = (zwirl_dir, run_id, name)
        with _LOCK:
            fh = _SEG_HANDLES.get(fast_key)  # type: ignore[arg-type]
            if fh is not None and not fh.closed:
                # K11: detect if segment file was removed while handle was cached
                try:
                    if fh.name and Path(fh.name).exists():
                        fh.write(rec)
                        return
                    fh.close()
                except Exception:
                    pass
                del _SEG_HANDLES[fast_key]  # type: ignore[arg-type]
                _CREATED_DIRS.discard(zwirl_dir / "metrics" / run_id)
    _validate_safe_name(run_id, "run_id")
    safe_name = _encode_series_filename(name)
    seg_dir = zwirl_dir / "metrics" / run_id
    seg_path = seg_dir / f"{safe_name}.seg"
    with _LOCK:
        if seg_dir not in _CREATED_DIRS:
            seg_dir.mkdir(parents=True, exist_ok=True)
            _CREATED_DIRS.add(seg_dir)
        if _KEEP_HANDLES_OPEN:
            fast_key = (zwirl_dir, run_id, name)
            fh = _SEG_HANDLES.get(fast_key)  # type: ignore[arg-type]
            if fh is None or fh.closed:
                if len(_SEG_HANDLES) >= 64:
                    old_key, old_fh = next(iter(_SEG_HANDLES.items()))
                    try:
                        old_fh.flush()
                        old_fh.close()
                    except Exception:
                        pass
                    del _SEG_HANDLES[old_key]
                fh = open(seg_path, "ab", buffering=0)
                _SEG_HANDLES[fast_key] = fh  # type: ignore[index]
            fh.write(rec)
            return
    try:
        with open(seg_path, "ab", buffering=0) as f:
            f.write(rec)
    except FileNotFoundError:
        seg_dir.mkdir(parents=True, exist_ok=True)
        with open(seg_path, "ab", buffering=0) as f:
            f.write(rec)


def _parse_size_bytes(spec: Optional[str]) -> Optional[int]:
    if not spec:
        return None
    s = spec.strip().upper()
    units = [("TB", 1024**4), ("GB", 1024**3), ("MB", 1024**2), ("KB", 1024), ("B", 1)]
    for suf, mult in units:
        if s.endswith(suf):
            return int(float(s[: -len(suf)].strip()) * mult)
    return int(float(s))


def _ensure_run_row(zdir: Path, rid: str, name: Optional[str] = None) -> None:
    _validate_safe_name(rid, "run_id")
    conn = _open_ml_db(zdir)
    try:
        now_ms = int(time.time() * 1000)
        conn.execute(
            "INSERT OR IGNORE INTO ml_runs "
            "(run_id, experiment, name, status, command, working_dir, params_json, env_json, hardware_json, git_json, started_at_ms) "
            "VALUES (?, 'python', ?, 'open', 'python', ?, '{}', '{}', '{}', '{}', ?)",
            (rid, name or rid, str(Path.cwd()), now_ms),
        )
        conn.commit()
    finally:
        conn.close()


def _flush_mirror_on_exit() -> None:
    cfg = _MIRROR_CONFIG
    if not cfg:
        return
    try:
        from zwirl.notebook import mirror_pack

        mirror_pack(cfg["zdir"], cfg["mirror"], seq=1, budget_bytes=cfg.get("budget_bytes"))
    except Exception:
        pass


atexit.register(_flush_mirror_on_exit)


def init(
    project_root: Optional[str] = None,
    run_id: Optional[str] = None,
    mirror: Optional[str] = None,
    budget: Optional[str] = None,
) -> Path:
    """Initializes Zwirl Python tracking for the current project."""
    global _ACTIVE_RUN_ID, _ACTIVE_ZWIRL_DIR, _MIRROR_CONFIG
    root = Path(project_root) if project_root else Path.cwd()
    zdir = _default_zwirl_dir(root)
    zdir.mkdir(parents=True, exist_ok=True)
    rid = run_id or os.environ.get("ZWIRL_RUN_ID") or f"run-py-{int(time.time() * 1000)}"
    _validate_safe_name(rid, "run_id")
    with _LOCK:
        _close_seg_handles_unlocked = list(_SEG_HANDLES.values())
        _SEG_HANDLES.clear()
        for fh in _close_seg_handles_unlocked:
            try:
                fh.flush()
                fh.close()
            except Exception:
                pass
        _CREATED_DIRS.clear()
        _ACTIVE_ZWIRL_DIR = zdir
        _ACTIVE_RUN_ID = rid
        # K8: Resume step counters from existing metrics/checkpoints on disk for this run_id
        max_metric_step = -1
        metrics_run_dir = zdir / "metrics" / rid
        if metrics_run_dir.is_dir():
            for seg in metrics_run_dir.glob("*.seg"):
                try:
                    sz = seg.stat().st_size
                    if sz >= 28:
                        with open(seg, "rb") as sf:
                            sf.seek((sz // 28 - 1) * 28)
                            st_val = struct.unpack("<q", sf.read(8))[0]
                            if st_val > max_metric_step:
                                max_metric_step = st_val
                except Exception:
                    pass
        if max_metric_step >= 0:
            _RUN_STEPS[rid] = max(max_metric_step + 1, _RUN_STEPS.get(rid, 0))
        ckpt_run_dir = zdir / "checkpoints" / rid
        if ckpt_run_dir.is_dir():
            try:
                latest_f = ckpt_run_dir / "latest.json"
                if latest_f.is_file():
                    st_ckpt = int(json.loads(latest_f.read_text(encoding="utf-8")).get("step", -1))
                    if st_ckpt >= 0:
                        _SAVE_STEPS[rid] = max(st_ckpt + 1, _SAVE_STEPS.get(rid, 0))
            except Exception:
                pass
        if mirror:
            budget_bytes = _parse_size_bytes(budget)
            _MIRROR_CONFIG = {"zdir": zdir, "mirror": Path(mirror), "budget_bytes": budget_bytes}
            (zdir / "mirror.json").write_text(
                json.dumps({"mirror": str(mirror), "budget": budget, "budget_bytes": budget_bytes}),
                encoding="utf-8",
            )
    _ensure_run_row(zdir, rid)
    return zdir


def log(metrics: Dict[str, float], step: Optional[int] = None, run_id: Optional[str] = None) -> None:
    """Non-blocking metric logging; invalid individual metrics are skipped without dropping others."""
    global _DROPPED_METRICS
    zdir = _ACTIVE_ZWIRL_DIR or _default_zwirl_dir()
    rid = run_id or _ACTIVE_RUN_ID or os.environ.get("ZWIRL_RUN_ID") or "run-default"
    _validate_safe_name(rid, "run_id")

    if step is None:
        with _LOCK:
            actual_step = _RUN_STEPS.get(rid, 0)
            _RUN_STEPS[rid] = actual_step + 1
    else:
        actual_step = int(step)
        if actual_step < 0 or actual_step > (1 << 63) - 1:
            _DROPPED_METRICS += len(metrics)
            raise ValueError(f"Step out of signed 64-bit non-negative range: {actual_step}")
        with _LOCK:
            if actual_step >= _RUN_STEPS.get(rid, 0):
                _RUN_STEPS[rid] = actual_step + 1

    for k, v in metrics.items():
        try:
            fval = float(v)
        except (TypeError, ValueError):
            _DROPPED_METRICS += 1
            continue
        try:
            _write_metric_segment(zdir, rid, str(k), actual_step, fval)
        except Exception:
            _DROPPED_METRICS += 1


def dropped_metrics_count() -> int:
    return _DROPPED_METRICS


def _capture_rng_state() -> Dict[str, str]:
    rng: Dict[str, str] = {}
    try:
        import random

        rng["python_b64"] = base64.b64encode(pickle.dumps(random.getstate())).decode("ascii")
    except Exception:
        pass
    try:
        import numpy as np  # type: ignore[import-not-found]

        rng["numpy_b64"] = base64.b64encode(pickle.dumps(np.random.get_state())).decode("ascii")
    except Exception:
        pass
    try:
        import torch  # type: ignore[import-not-found]

        rng["torch_b64"] = base64.b64encode(pickle.dumps(torch.get_rng_state())).decode("ascii")
        if torch.cuda.is_available():
            rng["cuda_b64"] = base64.b64encode(pickle.dumps(torch.cuda.get_rng_state_all())).decode("ascii")
    except Exception:
        pass
    return rng


def _restore_rng_state(rng: Dict[str, Any]) -> None:
    if not isinstance(rng, dict):
        return
    if "python_b64" in rng:
        try:
            import random

            random.setstate(pickle.loads(base64.b64decode(rng["python_b64"])))
        except Exception:
            pass
    if "numpy_b64" in rng:
        try:
            import numpy as np  # type: ignore[import-not-found]

            np.random.set_state(pickle.loads(base64.b64decode(rng["numpy_b64"])))
        except Exception:
            pass
    if "torch_b64" in rng:
        try:
            import torch  # type: ignore[import-not-found]

            torch.set_rng_state(pickle.loads(base64.b64decode(rng["torch_b64"])))
            if "cuda_b64" in rng and torch.cuda.is_available():
                torch.cuda.set_rng_state_all(pickle.loads(base64.b64decode(rng["cuda_b64"])))
        except Exception:
            pass


def _validate_checkpoint_file(file_path: Path) -> None:
    if not file_path.is_file() or file_path.stat().st_size == 0:
        raise ValueError(f"Checkpoint file missing or empty: {file_path}")
    suf = file_path.suffix.lower()
    if suf == ".safetensors":
        raw = file_path.read_bytes()
        if len(raw) < 10:
            raise ValueError("Invalid safetensors file: too short")
        hdr_len = struct.unpack("<Q", raw[:8])[0]
        if hdr_len == 0 or 8 + hdr_len > len(raw):
            raise ValueError("Invalid safetensors header length")
        json.loads(raw[8 : 8 + hdr_len].decode("utf-8"))
    elif suf in (".pt", ".pth", ".ckpt"):
        raw = file_path.read_bytes()
        if b"PK\x05\x06" not in raw[-65557:]:
            raise ValueError("Invalid PyTorch checkpoint: missing ZIP EOCD")


def _register_checkpoint_db(zdir: Path, rid: str, step: int, dest: Path, fmt: str = "generic") -> None:
    raw = dest.read_bytes()
    digest = "sha256:" + hashlib.sha256(raw).hexdigest()
    conn = _open_ml_db(zdir)
    try:
        ckpt_id = f"ckpt-{rid}-{step}-{digest[7:15]}"
        conn.execute(
            "INSERT OR REPLACE INTO ml_checkpoints (id, run_id, step, path, hash, format, size_bytes, pinned, metric_value) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, 0, 0.0)",
            (ckpt_id, rid, int(step), str(dest), digest, fmt, len(raw)),
        )
        conn.commit()
    finally:
        conn.close()


def _atomic_write_bytes(dest: Path, data: bytes) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(dir=str(dest.parent), prefix=".tmp-", suffix=".zwirl")
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp_name, dest)
    except Exception:
        if os.path.exists(tmp_name):
            os.unlink(tmp_name)
        raise


def _json_sanitize(obj: Any) -> Any:
    if isinstance(obj, dict):
        return {str(k): _json_sanitize(v) for k, v in obj.items()}
    if isinstance(obj, (list, tuple)):
        return [_json_sanitize(v) for v in obj]
    if hasattr(obj, "tolist"):
        return obj.tolist()
    if hasattr(obj, "item"):
        return obj.item()
    return obj


def _prune_checkpoints(zdir: Path, rid: str, ckpt_dir: Path, keep_last: Optional[int]) -> None:
    if keep_last is None or keep_last <= 0:
        return
    files = sorted(
        list(ckpt_dir.glob("step-*.pt")) + list(ckpt_dir.glob("step-*.zwirlstate")),
        key=lambda p: p.stat().st_mtime,
        reverse=True,
    )
    removed_paths: List[str] = []
    for old in files[keep_last:]:
        try:
            old.unlink()
            removed_paths.append(str(old))
        except OSError:
            pass
    if removed_paths:
        conn = _open_ml_db(zdir)
        try:
            for pstr in removed_paths:
                conn.execute("DELETE FROM ml_checkpoints WHERE run_id=? AND path=?", (rid, pstr))
            conn.commit()
        finally:
            conn.close()


def save_state(
    step_or_state: Any = None,
    model: Any = None,
    optimizer: Any = None,
    scheduler: Any = None,
    extra: Optional[Dict[str, Any]] = None,
    path: Optional[str] = None,
    step: Optional[int] = None,
    keep_last: Optional[int] = None,
) -> Path:
    """Atomically writes training state (temp -> flush -> rename) and registers checkpoint in ml.db."""
    zdir = _ACTIVE_ZWIRL_DIR or _default_zwirl_dir()
    rid = _ACTIVE_RUN_ID or os.environ.get("ZWIRL_RUN_ID") or "run-default"
    _validate_safe_name(rid, "run_id")

    if isinstance(step_or_state, dict):
        state_dict_payload: Optional[Dict[str, Any]] = step_or_state
        raw_step = step
    else:
        state_dict_payload = None
        raw_step = step if step is not None else step_or_state

    if raw_step is None:
        with _LOCK:
            actual_step = _SAVE_STEPS.get(rid, 0)
            _SAVE_STEPS[rid] = actual_step + 1
    else:
        actual_step = int(raw_step)
        with _LOCK:
            if actual_step >= _SAVE_STEPS.get(rid, 0):
                _SAVE_STEPS[rid] = actual_step + 1
    _ensure_run_row(zdir, rid)
    ckpt_dir = zdir / "checkpoints" / rid
    ckpt_dir.mkdir(parents=True, exist_ok=True)
    dest = Path(path) if path else ckpt_dir / f"step-{actual_step}.zwirlstate"

    rng_state = _capture_rng_state()

    def _has_torch_tensors(obj: Any) -> bool:
        if obj is None:
            return False
        if hasattr(obj, "state_dict"):
            return True
        if isinstance(obj, dict):
            return any(type(v).__module__.startswith("torch") for v in obj.values())
        return type(obj).__module__.startswith("torch")

    use_torch = (
        _has_torch_tensors(model)
        or _has_torch_tensors(optimizer)
        or _has_torch_tensors(scheduler)
        or _has_torch_tensors(state_dict_payload)
    )

    if use_torch:
        import torch  # type: ignore[import-not-found]

        pt_dest = dest.with_suffix(".pt") if dest.suffix == ".zwirlstate" else dest
        pt_payload = {
            "schema": 2,
            "run_id": rid,
            "step": actual_step,
            "state": state_dict_payload,
            "model": model.state_dict() if hasattr(model, "state_dict") else model,
            "optimizer": optimizer.state_dict() if hasattr(optimizer, "state_dict") else optimizer,
            "scheduler": scheduler.state_dict() if hasattr(scheduler, "state_dict") else scheduler,
            "rng": rng_state,
            "extra": extra or {},
        }
        fd, tmp_name = tempfile.mkstemp(dir=str(ckpt_dir), prefix=".tmp-", suffix=".pt")
        os.close(fd)
        try:
            torch.save(pt_payload, tmp_name)
            os.replace(tmp_name, pt_dest)
            # Verify round-trip readability
            _ = torch.load(pt_dest, map_location="cpu", weights_only=False)
        except Exception:
            if os.path.exists(tmp_name):
                os.unlink(tmp_name)
            raise
        _register_checkpoint_db(zdir, rid, actual_step, pt_dest, fmt="pytorch_zip")
        latest_bytes = json.dumps({"step": actual_step, "path": str(pt_dest), "format": "pt"}).encode("utf-8")
        _atomic_write_bytes(ckpt_dir / "latest.json", latest_bytes)
        _prune_checkpoints(zdir, rid, ckpt_dir, keep_last)
        return pt_dest

    payload = _json_sanitize({
        "schema": 1,
        "run_id": rid,
        "step": actual_step,
        "state": state_dict_payload,
        "model": model,
        "optimizer": optimizer,
        "scheduler": scheduler,
        "rng": rng_state,
        "extra": extra or {},
    })
    _atomic_write_bytes(dest, json.dumps(payload).encode("utf-8"))
    _register_checkpoint_db(zdir, rid, actual_step, dest, fmt="generic")
    latest_bytes = json.dumps({"step": actual_step, "path": str(dest), "format": "json"}).encode("utf-8")
    _atomic_write_bytes(ckpt_dir / "latest.json", latest_bytes)
    _prune_checkpoints(zdir, rid, ckpt_dir, keep_last)
    return dest


def resume(run_id: Optional[str] = None, restore_rng: bool = True) -> Optional[Dict[str, Any]]:
    """Loads the latest valid saved state (falling back across older states if latest.json is torn)."""
    zdir = _ACTIVE_ZWIRL_DIR or _default_zwirl_dir()
    rid = run_id or _ACTIVE_RUN_ID or os.environ.get("ZWIRL_RUN_ID") or "run-default"
    _validate_safe_name(rid, "run_id")
    ckpt_dir = zdir / "checkpoints" / rid
    if not ckpt_dir.exists():
        return None

    candidates: List[Path] = []
    latest = ckpt_dir / "latest.json"
    if latest.exists():
        try:
            info = json.loads(latest.read_text(encoding="utf-8"))
            candidates.append(Path(info["path"]))
        except Exception:
            pass

    fallback = sorted(
        list(ckpt_dir.glob("step-*.pt")) + list(ckpt_dir.glob("step-*.zwirlstate")),
        key=lambda p: p.stat().st_mtime,
        reverse=True,
    )
    for fp in fallback:
        if fp not in candidates:
            candidates.append(fp)

    for state_path in candidates:
        if not state_path.exists():
            continue
        try:
            if state_path.suffix == ".pt":
                import torch  # type: ignore[import-not-found]

                loaded = torch.load(state_path, map_location="cpu", weights_only=False)
            else:
                loaded = json.loads(state_path.read_text(encoding="utf-8"))
            if isinstance(loaded, dict) and restore_rng and "rng" in loaded:
                _restore_rng_state(loaded["rng"])
            return loaded
        except Exception:
            continue
    return None


def on_preempt(callback: Callable[[], None]) -> None:
    """Registers a callback invoked on SIGTERM preemption, chaining any previous handler."""
    global _SIGNAL_INSTALLED, _PREV_SIGTERM
    with _LOCK:
        _PREEMPT_CALLBACKS.append(callback)
        if not _SIGNAL_INSTALLED:
            _PREV_SIGTERM = signal.getsignal(signal.SIGTERM)

            def _handler(signum: int, frame: Any) -> None:
                _trigger_preempt()
                if callable(_PREV_SIGTERM):
                    _PREV_SIGTERM(signum, frame)

            try:
                signal.signal(signal.SIGTERM, _handler)
                _SIGNAL_INSTALLED = True
            except Exception:
                pass


def _trigger_preempt() -> None:
    for cb in list(_PREEMPT_CALLBACKS):
        try:
            cb()
        except Exception:
            pass


def log_text(text: str, name: str) -> Path:
    _validate_safe_name(name, "name")
    zdir = _ACTIVE_ZWIRL_DIR or _default_zwirl_dir()
    rid = _ACTIVE_RUN_ID or "run-default"
    _validate_safe_name(rid, "run_id")
    art_dir = zdir / "artifacts" / rid
    art_dir.mkdir(parents=True, exist_ok=True)
    out = art_dir / f"{name}.txt"
    out.write_text(text, encoding="utf-8")
    return out


def log_json(data: Dict[str, Any], name: str) -> Path:
    _validate_safe_name(name, "name")
    zdir = _ACTIVE_ZWIRL_DIR or _default_zwirl_dir()
    rid = _ACTIVE_RUN_ID or "run-default"
    _validate_safe_name(rid, "run_id")
    art_dir = zdir / "artifacts" / rid
    art_dir.mkdir(parents=True, exist_ok=True)
    out = art_dir / f"{name}.json"
    out.write_text(json.dumps(data, indent=2), encoding="utf-8")
    return out


class Image:
    def __init__(self, path_or_data: Any, mime_type: str = "image/png") -> None:
        self.source = path_or_data
        self.mime_type = mime_type

    def _store_blob(self, zdir: Path) -> Dict[str, Any]:
        blobs_dir = zdir / "media" / "blobs"
        blobs_dir.mkdir(parents=True, exist_ok=True)
        if isinstance(self.source, (bytes, bytearray)):
            raw = bytes(self.source)
        elif isinstance(self.source, (str, os.PathLike)) and Path(self.source).is_file():
            raw = Path(self.source).read_bytes()
        else:
            raw = str(self.source).encode("utf-8")
        digest = hashlib.sha256(raw).hexdigest()
        blob_path = blobs_dir / digest
        if not blob_path.exists():
            blob_path.write_bytes(raw)
        return {"digest": digest, "mime_type": self.mime_type, "size_bytes": len(raw)}


class Table:
    def __init__(self, columns: List[str]) -> None:
        self.columns = list(columns)
        self.rows: List[List[Any]] = []

    def add(self, *values: Any) -> None:
        if len(values) != len(self.columns):
            raise ValueError(f"Expected {len(self.columns)} columns, got {len(values)}")
        self.rows.append(list(values))

    def _repr_html_(self) -> str:
        import html as _html

        hdr = "".join(f"<th>{_html.escape(str(c))}</th>" for c in self.columns)
        body_rows = []
        for row in self.rows[:100]:
            cells = []
            for v in row:
                txt = f"[Image:{v.source}]" if isinstance(v, Image) else str(v)
                cells.append(f"<td>{_html.escape(txt)}</td>")
            body_rows.append("<tr>" + "".join(cells) + "</tr>")
        return f"<table><thead><tr>{hdr}</tr></thead><tbody>{''.join(body_rows)}</tbody></table>"


def log_table(
    name: str,
    table: Table,
    step: int = 0,
    zwirl_dir: Optional[Path] = None,
    run_id: Optional[str] = None,
) -> Path:
    _validate_safe_name(name, "table name")
    zdir = Path(zwirl_dir) if zwirl_dir else (_ACTIVE_ZWIRL_DIR or _default_zwirl_dir())
    rid = run_id or _ACTIVE_RUN_ID or "run-default"
    _validate_safe_name(rid, "run_id")
    tbl_dir = zdir / "tables" / rid
    tbl_dir.mkdir(parents=True, exist_ok=True)
    out = tbl_dir / f"{name}.jsonl"
    serialized_rows = []
    for row in table.rows:
        srow = []
        for v in row:
            if isinstance(v, Image):
                srow.append({"_media": v._store_blob(zdir)})
            else:
                srow.append(v)
        serialized_rows.append(srow)
    record = {"step": step, "columns": table.columns, "rows": serialized_rows}
    with open(out, "a", encoding="utf-8") as f:
        f.write(json.dumps(record, default=str) + "\n")
    return out


def join_tables(table_a: Table, table_b: Table, on: str) -> Table:
    """Inner-joins two in-memory Zwirl Tables on column `on`, preserving duplicate matches."""
    idx_a = table_a.columns.index(on)
    idx_b = table_b.columns.index(on)
    b_map: Dict[Any, List[List[Any]]] = {}
    for r in table_b.rows:
        b_map.setdefault(r[idx_b], []).append(r)
    out_cols = list(table_a.columns) + [c for i, c in enumerate(table_b.columns) if i != idx_b]
    out = Table(out_cols)
    for ra in table_a.rows:
        key = ra[idx_a]
        for rb in b_map.get(key, []):
            out.add(*(list(ra) + [v for i, v in enumerate(rb) if i != idx_b]))
    return out


def _open_ml_db(zdir: Path) -> sqlite3.Connection:
    zdir.mkdir(parents=True, exist_ok=True)
    conn = sqlite3.connect(str(zdir / "ml.db"), timeout=5.0)
    conn.execute("PRAGMA journal_mode=WAL;")
    conn.executescript(
        """
        CREATE TABLE IF NOT EXISTS ml_runs (
            run_id TEXT PRIMARY KEY,
            experiment TEXT NOT NULL DEFAULT 'default',
            name TEXT NOT NULL DEFAULT '',
            status TEXT NOT NULL DEFAULT 'open',
            command TEXT NOT NULL DEFAULT '',
            working_dir TEXT NOT NULL DEFAULT '',
            code_snapshot TEXT,
            final_seal TEXT,
            params_json TEXT NOT NULL DEFAULT '{}',
            env_json TEXT NOT NULL DEFAULT '{}',
            hardware_json TEXT NOT NULL DEFAULT '{}',
            git_json TEXT NOT NULL DEFAULT '{}',
            notes TEXT NOT NULL DEFAULT '',
            tags_json TEXT NOT NULL DEFAULT '[]',
            stdout_hash TEXT,
            stderr_hash TEXT,
            exit_code INTEGER NOT NULL DEFAULT 0,
            started_at_ms INTEGER NOT NULL DEFAULT 0,
            finished_at_ms INTEGER NOT NULL DEFAULT 0,
            dropped_metrics INTEGER NOT NULL DEFAULT 0
        );
        CREATE TABLE IF NOT EXISTS ml_checkpoints (
            id TEXT PRIMARY KEY,
            run_id TEXT NOT NULL,
            step INTEGER NOT NULL,
            path TEXT NOT NULL,
            hash TEXT NOT NULL,
            format TEXT NOT NULL,
            size_bytes INTEGER NOT NULL,
            pinned INTEGER NOT NULL DEFAULT 0,
            metric_value REAL NOT NULL DEFAULT 0.0
        );
        CREATE TABLE IF NOT EXISTS ml_artifacts (
            name TEXT NOT NULL,
            version INTEGER NOT NULL,
            kind TEXT NOT NULL,
            content_hash TEXT NOT NULL,
            run_id TEXT NOT NULL,
            total_bytes INTEGER NOT NULL,
            created_at_ms INTEGER NOT NULL,
            metadata_json TEXT NOT NULL,
            manifest_json TEXT NOT NULL,
            PRIMARY KEY (name, version)
        );
        CREATE TABLE IF NOT EXISTS ml_lineage (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            run_id TEXT NOT NULL,
            artifact_name TEXT NOT NULL,
            version INTEGER NOT NULL,
            direction TEXT NOT NULL,
            recorded_at_ms INTEGER NOT NULL
        );
        CREATE TABLE IF NOT EXISTS ml_histograms (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            run_id TEXT NOT NULL,
            key TEXT NOT NULL,
            step INTEGER NOT NULL,
            bin_edges_json TEXT NOT NULL,
            counts_json TEXT NOT NULL,
            created_at_ms INTEGER NOT NULL
        );
        CREATE TABLE IF NOT EXISTS ml_confusion_matrices (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            run_id TEXT NOT NULL,
            key TEXT NOT NULL,
            step INTEGER NOT NULL,
            labels_json TEXT NOT NULL,
            matrix_json TEXT NOT NULL,
            created_at_ms INTEGER NOT NULL
        );
        """
    )
    return conn


def log_artifact(
    path: Any,
    name: Optional[str] = None,
    kind: str = "file",
    metadata: Optional[Dict[str, Any]] = None,
    zwirl_dir: Optional[Path] = None,
    run_id: Optional[str] = None,
) -> Dict[str, Any]:
    """Logs a file or directory as a versioned, content-deduplicated artifact."""
    src = Path(path)
    if not src.exists():
        raise FileNotFoundError(f"Artifact path not found: {src}")
    if (kind == "checkpoint" or src.suffix.lower() in (".pt", ".pth", ".safetensors")) and src.is_file():
        _validate_checkpoint_file(src)
    zdir = Path(zwirl_dir) if zwirl_dir else (_ACTIVE_ZWIRL_DIR or _default_zwirl_dir())
    rid = run_id or _ACTIVE_RUN_ID or "run-default"
    art_name = name or src.name
    blobs_dir = zdir / "artifacts" / "blobs"
    blobs_dir.mkdir(parents=True, exist_ok=True)

    entries: List[Dict[str, Any]] = []
    total_bytes = 0
    files = [src] if src.is_file() else sorted(p for p in src.rglob("*") if p.is_file())
    for fp in files:
        data = fp.read_bytes()
        digest = hashlib.sha256(data).hexdigest()
        blob = blobs_dir / digest
        if not blob.exists():
            blob.write_bytes(data)
        rel = fp.name if src.is_file() else fp.relative_to(src).as_posix()
        entries.append({"path": rel, "sha256": digest, "size": len(data)})
        total_bytes += len(data)

    manifest_str = json.dumps(entries, separators=(",", ":"))
    content_hash = hashlib.sha256(manifest_str.encode("utf-8")).hexdigest()
    now_ms = int(time.time() * 1000)

    conn = _open_ml_db(zdir)
    try:
        for attempt in range(25):
            try:
                conn.execute("BEGIN IMMEDIATE")
                row = conn.execute(
                    "SELECT version, content_hash FROM ml_artifacts WHERE name=? ORDER BY version DESC LIMIT 1",
                    (art_name,),
                ).fetchone()
                if row and row[1] == content_hash:
                    conn.commit()
                    return {"name": art_name, "version": int(row[0]), "content_hash": content_hash, "deduplicated": True}
                next_ver = int(row[0]) + 1 if row else 1
                conn.execute(
                    "INSERT INTO ml_artifacts (name, version, kind, content_hash, run_id, total_bytes, created_at_ms, metadata_json, manifest_json) "
                    "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)",
                    (art_name, next_ver, kind, content_hash, rid, total_bytes, now_ms, json.dumps(metadata or {}), manifest_str),
                )
                conn.execute(
                    "INSERT INTO ml_lineage (run_id, artifact_name, version, direction, recorded_at_ms) VALUES (?, ?, ?, 'output', ?)",
                    (rid, art_name, next_ver, now_ms),
                )
                conn.commit()
                return {"name": art_name, "version": next_ver, "content_hash": content_hash, "deduplicated": False}
            except sqlite3.OperationalError as exc:
                try:
                    conn.rollback()
                except sqlite3.Error:
                    pass
                msg = str(exc).lower()
                if ("locked" in msg or "busy" in msg) and attempt < 24:
                    time.sleep(0.01 * (attempt + 1))
                    continue
                raise
        raise RuntimeError("Failed to log artifact after lock contention retries")
    finally:
        conn.close()


def log_dataset(
    path: Any,
    name: Optional[str] = None,
    split: Optional[str] = None,
    zwirl_dir: Optional[Path] = None,
    run_id: Optional[str] = None,
) -> Dict[str, Any]:
    """Fingerprints a dataset file or directory, logs it as a dataset artifact, and records `data_hash` on the run."""
    res = log_artifact(
        path,
        name=name or Path(path).name,
        kind="dataset",
        metadata={"split": split} if split else None,
        zwirl_dir=zwirl_dir,
        run_id=run_id,
    )
    zdir = Path(zwirl_dir) if zwirl_dir else (_ACTIVE_ZWIRL_DIR or _default_zwirl_dir())
    rid = run_id or _ACTIVE_RUN_ID or os.environ.get("ZWIRL_RUN_ID") or "run-default"
    _ensure_run_row(zdir, rid)
    conn = _open_ml_db(zdir)
    try:
        row = conn.execute("SELECT params_json FROM ml_runs WHERE run_id = ?", (rid,)).fetchone()
        params: Dict[str, Any] = {}
        if row and row[0]:
            try:
                parsed = json.loads(row[0])
                if isinstance(parsed, dict):
                    params = parsed
            except Exception:
                pass
        params["data_hash"] = res["content_hash"]
        params["dataset_name"] = res["name"]
        params["dataset_version"] = res["version"]
        conn.execute(
            "UPDATE ml_runs SET params_json = ? WHERE run_id = ?",
            (json.dumps(params), rid),
        )
        conn.commit()
    finally:
        conn.close()
    return res


def use_artifact(
    ref: str,
    zwirl_dir: Optional[Path] = None,
    run_id: Optional[str] = None,
) -> Dict[str, Any]:
    """Resolves `name:vN` or `name:latest` and records input lineage for the active run."""
    zdir = Path(zwirl_dir) if zwirl_dir else (_ACTIVE_ZWIRL_DIR or _default_zwirl_dir())
    rid = run_id or _ACTIVE_RUN_ID or "run-default"
    if ":" in ref:
        art_name, ver_part = ref.rsplit(":", 1)
    else:
        art_name, ver_part = ref, "latest"

    conn = _open_ml_db(zdir)
    try:
        if ver_part == "latest":
            row = conn.execute(
                "SELECT version, kind, content_hash, total_bytes, manifest_json FROM ml_artifacts WHERE name=? ORDER BY version DESC LIMIT 1",
                (art_name,),
            ).fetchone()
        else:
            ver_num = int(ver_part.lstrip("vV"))
            row = conn.execute(
                "SELECT version, kind, content_hash, total_bytes, manifest_json FROM ml_artifacts WHERE name=? AND version=?",
                (art_name, ver_num),
            ).fetchone()
        if not row:
            raise KeyError(f"Artifact not found: {ref}")
        conn.execute(
            "INSERT INTO ml_lineage (run_id, artifact_name, version, direction, recorded_at_ms) VALUES (?, ?, ?, 'input', ?)",
            (rid, art_name, int(row[0]), int(time.time() * 1000)),
        )
        conn.commit()
        return {
            "name": art_name,
            "version": int(row[0]),
            "kind": row[1],
            "content_hash": row[2],
            "total_bytes": int(row[3]),
            "files": json.loads(row[4]),
        }
    finally:
        conn.close()


def log_figure(
    fig_or_path: Any,
    name: str,
    step: int = 0,
    zwirl_dir: Optional[Path] = None,
    run_id: Optional[str] = None,
) -> Dict[str, Any]:
    """Logs a matplotlib figure or image file as a figure artifact."""
    if hasattr(fig_or_path, "savefig"):
        with tempfile.TemporaryDirectory() as tmp:
            out_png = Path(tmp) / f"{name}.png"
            fig_or_path.savefig(str(out_png), bbox_inches="tight")
            return log_artifact(
                out_png,
                name=f"fig/{name}",
                kind="figure",
                metadata={"step": step},
                zwirl_dir=zwirl_dir,
                run_id=run_id,
            )
    return log_artifact(
        fig_or_path,
        name=f"fig/{name}",
        kind="figure",
        metadata={"step": step},
        zwirl_dir=zwirl_dir,
        run_id=run_id,
    )


def log_histogram(
    key: str,
    values: List[float],
    bins: int = 20,
    step: int = 0,
    zwirl_dir: Optional[Path] = None,
    run_id: Optional[str] = None,
) -> Dict[str, Any]:
    """Computes and logs binned histogram counts, filtering out non-finite values."""
    vals: List[float] = []
    non_finite = 0
    for v in values:
        fv = float(v)
        if math.isfinite(fv):
            vals.append(fv)
        else:
            non_finite += 1
    if not vals or bins <= 0:
        return {"logged": False, "non_finite": non_finite}
    lo, hi = min(vals), max(vals)
    if lo == hi:
        hi = lo + 1.0
    width = (hi - lo) / float(bins)
    edges = [lo + i * width for i in range(bins + 1)]
    counts = [0] * bins
    for v in vals:
        idx = int((v - lo) / width)
        if idx >= bins:
            idx = bins - 1
        elif idx < 0:
            idx = 0
        counts[idx] += 1

    zdir = Path(zwirl_dir) if zwirl_dir else (_ACTIVE_ZWIRL_DIR or _default_zwirl_dir())
    rid = run_id or _ACTIVE_RUN_ID or "run-default"
    conn = _open_ml_db(zdir)
    try:
        conn.execute(
            "INSERT INTO ml_histograms (run_id, key, step, bin_edges_json, counts_json, created_at_ms) VALUES (?, ?, ?, ?, ?, ?)",
            (rid, key, int(step), json.dumps(edges), json.dumps(counts), int(time.time() * 1000)),
        )
        conn.commit()
    finally:
        conn.close()
    return {"logged": True, "non_finite": non_finite, "bins": bins}


def log_confusion_matrix(
    key: str,
    labels: List[str],
    matrix: List[List[int]],
    step: int = 0,
    zwirl_dir: Optional[Path] = None,
    run_id: Optional[str] = None,
) -> None:
    """Logs a confusion matrix for evaluation tracking."""
    zdir = Path(zwirl_dir) if zwirl_dir else (_ACTIVE_ZWIRL_DIR or _default_zwirl_dir())
    rid = run_id or _ACTIVE_RUN_ID or "run-default"
    conn = _open_ml_db(zdir)
    try:
        conn.execute(
            "INSERT INTO ml_confusion_matrices (run_id, key, step, labels_json, matrix_json, created_at_ms) VALUES (?, ?, ?, ?, ?, ?)",
            (rid, key, int(step), json.dumps(labels), json.dumps(matrix), int(time.time() * 1000)),
        )
        conn.commit()
    finally:
        conn.close()


_MATPLOTLIB_HOOKED = False


def install_matplotlib_hook() -> bool:
    """Safely wraps matplotlib Figure.savefig to auto-log figures when available."""
    global _MATPLOTLIB_HOOKED
    if _MATPLOTLIB_HOOKED:
        return True
    try:
        import matplotlib.figure as _mpl_fig  # type: ignore

        orig_savefig = _mpl_fig.Figure.savefig

        def _wrapped_savefig(self: Any, fname: Any, *args: Any, **kwargs: Any) -> Any:
            res = orig_savefig(self, fname, *args, **kwargs)
            try:
                if isinstance(fname, (str, os.PathLike)):
                    p = Path(fname)
                    if p.exists() and p.is_file():
                        log_artifact(p, name=f"fig/{p.stem}", kind="figure")
            except Exception:
                pass
            return res

        _mpl_fig.Figure.savefig = _wrapped_savefig  # type: ignore[method-assign]
        _MATPLOTLIB_HOOKED = True
        return True
    except Exception:
        return False


def health(zwirl_dir: Optional[Path] = None, fix: bool = False) -> Dict[str, Any]:
    """Runs store and metric segment health checks (and optional safe repairs) from Python/notebooks."""
    if fix:
        _close_seg_handles()
    zdir = Path(zwirl_dir) if zwirl_dir else (_ACTIVE_ZWIRL_DIR or _default_zwirl_dir())
    repaired_segments = 0
    removed_tmp_files = 0
    warnings: List[str] = []

    if zdir.exists():
        for tmp_file in zdir.rglob("*.tmp"):
            try:
                if fix:
                    tmp_file.unlink()
                    removed_tmp_files += 1
                else:
                    warnings.append(f"Leftover temp file: {tmp_file.name}")
            except Exception:
                pass

        metrics_dir = zdir / "metrics"
        if metrics_dir.exists():
            for seg in metrics_dir.rglob("*.seg"):
                data = seg.read_bytes()
                valid_end = 0
                corrupt_offset: Optional[int] = None
                n_recs = len(data) // 28
                for i in range(n_recs):
                    off = i * 28
                    rec_hdr = data[off : off + 24]
                    expected_crc = _crc32(rec_hdr)
                    actual_crc = struct.unpack("<I", data[off + 24 : off + 28])[0]
                    if expected_crc != actual_crc:
                        corrupt_offset = off
                        break
                    valid_end = off + 28
                if corrupt_offset is not None or (len(data) % 28) != 0:
                    if fix:
                        shutil.copy2(seg, seg.with_suffix(".seg.bak"))
                        with open(seg, "r+b") as f:
                            f.truncate(valid_end)
                        repaired_segments += 1
                    else:
                        warnings.append(
                            f"Corrupt or torn segment: {seg.name} (valid={valid_end}/{len(data)} bytes)"
                        )

    return {
        "healthy": len(warnings) == 0,
        "zwirl_dir": str(zdir),
        "repaired_segments": repaired_segments,
        "removed_tmp_files": removed_tmp_files,
        "warnings": warnings,
    }


def load_ipython_extension(ipython: Any) -> None:
    """Entry point for `%load_ext zwirl` in Jupyter / Colab / Kaggle."""
    from zwirl.notebook import load_ipython_extension as _load_nb

    _load_nb(ipython)


def search_runs(
    query: str = "",
    experiment: str = "",
    sort_by: str = "started_at_ms",
    descending: bool = True,
    limit: int = 200,
    as_dataframe: bool = False,
) -> Any:
    """Searches and filters recorded runs in ml.db (M-2). Returns list[dict] or pandas.DataFrame."""
    zdir = _ACTIVE_ZWIRL_DIR or _default_zwirl_dir()
    db_path = zdir / "ml.db"
    if not db_path.exists():
        return []
    conn = sqlite3.connect(str(db_path), timeout=15.0)
    conn.row_factory = sqlite3.Row
    sql = "SELECT * FROM ml_runs"
    params: List[Any] = []
    if experiment:
        sql += " WHERE experiment = ?"
        params.append(experiment)
    sql += " LIMIT ?;"
    params.append(int(limit))
    rows = [dict(r) for r in conn.execute(sql, params).fetchall()]
    conn.close()

    for r in rows:
        try:
            r["params"] = json.loads(r.get("params_json") or "{}")
        except Exception:
            r["params"] = {}

    q = query.strip()
    if q:
        import re

        ops = [">=", "<=", "!=", "=", ">", "<"]
        preds = [p.strip() for p in re.split(r"\s+and\s+", q, flags=re.IGNORECASE) if p.strip()]
        filtered: List[Dict[str, Any]] = []
        for r in rows:
            ok = True
            for pred in preds:
                matched_op = next((o for o in ops if o in pred), None)
                if not matched_op:
                    raise ValueError(f"Invalid query predicate: '{pred}'")
                lhs, rhs = [x.strip().strip("\"'") for x in pred.split(matched_op, 1)]
                val = r.get(lhs)
                if val is None and lhs.startswith("params."):
                    val = r["params"].get(lhs[7:])
                if val is None:
                    ok = False
                    break
                try:
                    dv, dr = float(val), float(rhs)
                    if matched_op == "=":
                        ok = abs(dv - dr) < 1e-12
                    elif matched_op == "!=":
                        ok = abs(dv - dr) >= 1e-12
                    elif matched_op == ">":
                        ok = dv > dr
                    elif matched_op == "<":
                        ok = dv < dr
                    elif matched_op == ">=":
                        ok = dv >= dr
                    elif matched_op == "<=":
                        ok = dv <= dr
                except Exception:
                    sv = str(val)
                    if matched_op == "=":
                        ok = sv == rhs
                    elif matched_op == "!=":
                        ok = sv != rhs
                    else:
                        ok = False
                if not ok:
                    break
            if ok:
                filtered.append(r)
        rows = filtered

    if sort_by:
        rows.sort(key=lambda r: (r.get(sort_by) is None, r.get(sort_by) or 0), reverse=descending)

    if as_dataframe:
        import pandas as pd  # type: ignore

        return pd.DataFrame(rows)
    return rows


def xgboost_callback() -> Any:
    """Returns an XGBoost TrainingCallback that logs evaluation metrics to Zwirl (M-1)."""
    try:
        import xgboost as xgb  # type: ignore

        base_cls = xgb.callback.TrainingCallback
    except Exception:
        base_cls = object

    class _ZwirlXGBCallback(base_cls):  # type: ignore
        def after_iteration(self, model: Any, epoch: int, evals_log: Dict[str, Any]) -> bool:
            flat: Dict[str, float] = {}
            for ds_name, metrics in evals_log.items():
                for m_name, vals in metrics.items():
                    if vals:
                        v = vals[-1]
                        flat[f"{ds_name}/{m_name}"] = float(v[0] if isinstance(v, (tuple, list)) else v)
            if flat:
                log(flat, step=epoch)
            return False

    return _ZwirlXGBCallback()


def lightgbm_callback() -> Any:
    """Returns a LightGBM callback function that logs evaluation metrics to Zwirl (M-1)."""
    def _callback(env: Any) -> None:
        flat: Dict[str, float] = {}
        for item in getattr(env, "evaluation_result_list", []) or []:
            if len(item) >= 3:
                flat[f"{item[0]}/{item[1]}"] = float(item[2])
        if flat:
            log(flat, step=getattr(env, "iteration", None))

    return _callback


def save_training_state(
    model: Any,
    optimizer: Any = None,
    scheduler: Any = None,
    scaler: Any = None,
    epoch: int = 0,
    step: Optional[int] = None,
    sampler_pos: int = 0,
    extra: Optional[Dict[str, Any]] = None,
) -> Path:
    """Saves full training state (model, optimizer, scheduler, scaler, epoch, sampler, RNG) atomically (RP5, RP6)."""
    payload: Dict[str, Any] = {
        "model": model.state_dict() if hasattr(model, "state_dict") else model,
        "epoch": epoch,
        "sampler_pos": sampler_pos,
        "rng": _capture_rng_state(),
    }
    if optimizer is not None and hasattr(optimizer, "state_dict"):
        payload["optimizer"] = optimizer.state_dict()
    if scheduler is not None and hasattr(scheduler, "state_dict"):
        payload["scheduler"] = scheduler.state_dict()
    if scaler is not None and hasattr(scaler, "state_dict"):
        payload["scaler"] = scaler.state_dict()
    if extra:
        payload["extra"] = extra
    return save_state(payload, step=step)


def restore_training_state(
    model: Any,
    optimizer: Any = None,
    scheduler: Any = None,
    scaler: Any = None,
    step: Optional[int] = None,
) -> Optional[Dict[str, Any]]:
    """Restores full training state saved by save_training_state (RP5, RP6)."""
    _ = step
    data = resume()
    if not isinstance(data, dict):
        return None
    state = data.get("state", data)
    if not isinstance(state, dict):
        return None
    if hasattr(model, "load_state_dict") and "model" in state:
        model.load_state_dict(state["model"])
    if optimizer is not None and hasattr(optimizer, "load_state_dict") and "optimizer" in state:
        optimizer.load_state_dict(state["optimizer"])
    if scheduler is not None and hasattr(scheduler, "load_state_dict") and "scheduler" in state:
        scheduler.load_state_dict(state["scheduler"])
    if scaler is not None and hasattr(scaler, "load_state_dict") and "scaler" in state:
        scaler.load_state_dict(state["scaler"])
    if "rng" in state and isinstance(state["rng"], dict):
        _restore_rng_state(state["rng"])
    return state


def serve_model(
    model_path: Union[str, Path],
    predict_fn: Any,
    host: str = "127.0.0.1",
    port: int = 8080,
) -> Any:
    """Starts a minimal local HTTP JSON prediction server for a model artifact (M-7)."""
    from http.server import BaseHTTPRequestHandler, HTTPServer

    class _Handler(BaseHTTPRequestHandler):
        def do_POST(self) -> None:
            length = int(self.headers.get("Content-Length", "0"))
            raw = self.rfile.read(length)
            req = json.loads(raw.decode("utf-8"))
            res = predict_fn(req.get("inputs", req))
            body = json.dumps({"predictions": res}).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, format: str, *args: Any) -> None:
            return

    _ = Path(model_path)
    server = HTTPServer((host, port), _Handler)
    return server

