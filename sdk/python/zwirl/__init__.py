"""Zwirl ML Python helper, autologging, checkpoint resume, and notebook integration."""

from __future__ import annotations

import atexit
import hashlib
import json
import os
import queue
import socket
import sqlite3
import struct
import tempfile
import threading
import time
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional

_LOCK = threading.Lock()
_PREEMPT_CALLBACKS: List[Callable[[], None]] = []
_METRIC_QUEUE: "queue.Queue[Dict[str, Any]]" = queue.Queue(maxsize=10000)
_DROPPED_METRICS = 0
_ACTIVE_RUN_ID: Optional[str] = None
_ACTIVE_ZWIRL_DIR: Optional[Path] = None
_SEG_HANDLES: Dict[Path, Any] = {}
_CREATED_DIRS: set[Path] = set()
_KEEP_HANDLES_OPEN = False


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
    safe_name = "".join(c if c.isalnum() or c in "-_." else "_" for c in name) or "series"
    seg_dir = zwirl_dir / "metrics" / run_id
    seg_path = seg_dir / f"{safe_name}.seg"
    ts_ms = int(time.time() * 1000)
    header = struct.pack("<qqd", int(step), ts_ms, float(value))
    rec = header + struct.pack("<I", _crc32(header))
    with _LOCK:
        if seg_dir not in _CREATED_DIRS:
            seg_dir.mkdir(parents=True, exist_ok=True)
            _CREATED_DIRS.add(seg_dir)
        if _KEEP_HANDLES_OPEN:
            fh = _SEG_HANDLES.get(seg_path)
            if fh is None or fh.closed:
                if len(_SEG_HANDLES) >= 64:
                    old_path, old_fh = next(iter(_SEG_HANDLES.items()))
                    try:
                        old_fh.flush()
                        old_fh.close()
                    except Exception:
                        pass
                    del _SEG_HANDLES[old_path]
                fh = open(seg_path, "ab")
                _SEG_HANDLES[seg_path] = fh
            fh.write(rec)
            return
    try:
        with open(seg_path, "ab") as f:
            f.write(rec)
    except FileNotFoundError:
        seg_dir.mkdir(parents=True, exist_ok=True)
        with open(seg_path, "ab") as f:
            f.write(rec)


def init(
    project_root: Optional[str] = None,
    run_id: Optional[str] = None,
    mirror: Optional[str] = None,
    budget: Optional[str] = None,
) -> Path:
    """Initializes Zwirl ML Python tracking for the current project."""
    global _ACTIVE_RUN_ID, _ACTIVE_ZWIRL_DIR
    root = Path(project_root) if project_root else Path.cwd()
    zdir = _default_zwirl_dir(root)
    zdir.mkdir(parents=True, exist_ok=True)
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
        _ACTIVE_RUN_ID = run_id or os.environ.get("ZWIRL_RUN_ID") or f"run-py-{int(time.time())}"
        if mirror:
            (zdir / "mirror.json").write_text(
                json.dumps({"mirror": mirror, "budget": budget}), encoding="utf-8"
            )
    return zdir


def log(metrics: Dict[str, float], step: int = 0) -> None:
    """Non-blocking metric logging; never raises into user training code."""
    global _DROPPED_METRICS
    try:
        zdir = _ACTIVE_ZWIRL_DIR or _default_zwirl_dir()
        rid = _ACTIVE_RUN_ID or os.environ.get("ZWIRL_RUN_ID") or "run-default"
        for k, v in metrics.items():
            try:
                _METRIC_QUEUE.put_nowait({"name": str(k), "step": int(step), "value": float(v)})
            except queue.Full:
                _DROPPED_METRICS += 1
            _write_metric_segment(zdir, rid, str(k), int(step), float(v))
    except Exception:
        pass


def dropped_metrics_count() -> int:
    return _DROPPED_METRICS


def save_state(
    step: int,
    model: Any = None,
    optimizer: Any = None,
    scheduler: Any = None,
    extra: Optional[Dict[str, Any]] = None,
    path: Optional[str] = None,
) -> Optional[Path]:
    """Atomically writes training state (temp -> flush -> rename) for exact resume."""
    try:
        zdir = _ACTIVE_ZWIRL_DIR or _default_zwirl_dir()
        rid = _ACTIVE_RUN_ID or os.environ.get("ZWIRL_RUN_ID") or "run-default"
        ckpt_dir = zdir / "checkpoints" / rid
        ckpt_dir.mkdir(parents=True, exist_ok=True)
        dest = Path(path) if path else ckpt_dir / f"step-{step}.zwirlstate"

        rng_state: Dict[str, Any] = {}
        try:
            import random

            rng_state["python"] = repr(random.getstate())
        except Exception:
            pass

        payload = {
            "schema": 1,
            "run_id": rid,
            "step": int(step),
            "model": model.state_dict() if hasattr(model, "state_dict") else model,
            "optimizer": optimizer.state_dict() if hasattr(optimizer, "state_dict") else optimizer,
            "scheduler": scheduler.state_dict() if hasattr(scheduler, "state_dict") else scheduler,
            "rng": rng_state,
            "extra": extra or {},
        }

        fd, tmp_name = tempfile.mkstemp(dir=str(ckpt_dir), prefix=".tmp-", suffix=".state")
        try:
            with os.fdopen(fd, "w", encoding="utf-8") as f:
                json.dump(payload, f, default=str)
                f.flush()
                os.fsync(f.fileno())
            os.replace(tmp_name, dest)
        except Exception:
            if os.path.exists(tmp_name):
                os.unlink(tmp_name)
            raise

        (ckpt_dir / "latest.json").write_text(
            json.dumps({"step": int(step), "path": str(dest)}), encoding="utf-8"
        )
        return dest
    except Exception:
        return None


def resume(run_id: Optional[str] = None) -> Optional[Dict[str, Any]]:
    """Loads the latest valid saved state for exact resume, or None on a fresh run."""
    try:
        zdir = _ACTIVE_ZWIRL_DIR or _default_zwirl_dir()
        rid = run_id or _ACTIVE_RUN_ID or os.environ.get("ZWIRL_RUN_ID") or "run-default"
        latest = zdir / "checkpoints" / rid / "latest.json"
        if not latest.exists():
            return None
        info = json.loads(latest.read_text(encoding="utf-8"))
        state_path = Path(info["path"])
        if not state_path.exists():
            return None
        return json.loads(state_path.read_text(encoding="utf-8"))
    except Exception:
        return None


def on_preempt(callback: Callable[[], None]) -> None:
    """Registers a callback invoked on preemption/termination signal."""
    with _LOCK:
        _PREEMPT_CALLBACKS.append(callback)


def _trigger_preempt() -> None:
    for cb in list(_PREEMPT_CALLBACKS):
        try:
            cb()
        except Exception:
            pass


def log_text(text: str, name: str) -> Path:
    zdir = _ACTIVE_ZWIRL_DIR or _default_zwirl_dir()
    rid = _ACTIVE_RUN_ID or "run-default"
    art_dir = zdir / "artifacts" / rid
    art_dir.mkdir(parents=True, exist_ok=True)
    out = art_dir / f"{name}.txt"
    out.write_text(text, encoding="utf-8")
    return out


def log_json(data: Dict[str, Any], name: str) -> Path:
    zdir = _ACTIVE_ZWIRL_DIR or _default_zwirl_dir()
    rid = _ACTIVE_RUN_ID or "run-default"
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
    zdir = Path(zwirl_dir) if zwirl_dir else (_ACTIVE_ZWIRL_DIR or _default_zwirl_dir())
    rid = run_id or _ACTIVE_RUN_ID or "run-default"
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
    """Inner-joins two in-memory Zwirl Tables on column `on`."""
    idx_a = table_a.columns.index(on)
    idx_b = table_b.columns.index(on)
    b_map = {r[idx_b]: r for r in table_b.rows}
    out_cols = list(table_a.columns) + [c for i, c in enumerate(table_b.columns) if i != idx_b]
    out = Table(out_cols)
    for ra in table_a.rows:
        key = ra[idx_a]
        if key in b_map:
            rb = b_map[key]
            out.add(*(list(ra) + [v for i, v in enumerate(rb) if i != idx_b]))
    return out


def _open_ml_db(zdir: Path) -> sqlite3.Connection:
    zdir.mkdir(parents=True, exist_ok=True)
    conn = sqlite3.connect(str(zdir / "ml.db"), timeout=5.0)
    conn.execute("PRAGMA journal_mode=WAL;")
    conn.executescript(
        """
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
        row = conn.execute(
            "SELECT version, content_hash FROM ml_artifacts WHERE name=? ORDER BY version DESC LIMIT 1",
            (art_name,),
        ).fetchone()
        if row and row[1] == content_hash:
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
    finally:
        conn.close()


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
) -> None:
    """Computes and logs binned histogram counts without requiring numpy."""
    vals = [float(v) for v in values]
    if not vals or bins <= 0:
        return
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
                size = seg.stat().st_size
                rem = size % 28
                if rem != 0:
                    if fix:
                        with open(seg, "r+b") as f:
                            f.truncate(size - rem)
                        repaired_segments += 1
                    else:
                        warnings.append(f"Torn segment tail: {seg.name} ({rem} bytes)")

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
