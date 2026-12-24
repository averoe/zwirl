"""Distributed training coordination (DDP / FSDP / DeepSpeed) for Zwirl ML."""

from __future__ import annotations

import hashlib
import os
import sqlite3
import time
from pathlib import Path
from typing import Dict, Optional, Tuple

import zwirl


def detect_distributed_env() -> Dict[str, int | str]:
    """Detects standard PyTorch DDP / FSDP / Accelerate / DeepSpeed env vars."""
    rank = int(os.environ.get("RANK", "0"))
    local_rank = int(os.environ.get("LOCAL_RANK", str(rank)))
    world_size = max(1, int(os.environ.get("WORLD_SIZE", "1")))
    master_addr = os.environ.get("MASTER_ADDR", "127.0.0.1")
    return {
        "rank": rank,
        "local_rank": local_rank,
        "world_size": world_size,
        "master_addr": master_addr,
    }


class DistributedCoordinator:
    """Rank-aware metric reduction and checkpoint barrier coordinator backed by SQLite WAL."""

    def __init__(
        self,
        run_id: str,
        rank: Optional[int] = None,
        world_size: Optional[int] = None,
        zwirl_dir: Optional[Path] = None,
    ) -> None:
        env = detect_distributed_env()
        self.run_id = run_id
        self.rank = int(env["rank"]) if rank is None else int(rank)
        self.world_size = max(1, int(env["world_size"]) if world_size is None else int(world_size))
        self.zdir = Path(zwirl_dir) if zwirl_dir else (Path.cwd() / ".zwirl")
        self.zdir.mkdir(parents=True, exist_ok=True)
        self._db_path = self.zdir / "ml.db"
        self._init_schema()

    def _connect(self) -> sqlite3.Connection:
        conn = sqlite3.connect(str(self._db_path), timeout=10.0)
        conn.execute("PRAGMA journal_mode=WAL;")
        return conn

    def _init_schema(self) -> None:
        conn = self._connect()
        try:
            conn.executescript(
                """
                CREATE TABLE IF NOT EXISTS ml_dist_metrics (
                    run_id TEXT NOT NULL,
                    series TEXT NOT NULL,
                    step INTEGER NOT NULL,
                    rank INTEGER NOT NULL,
                    value REAL NOT NULL,
                    PRIMARY KEY (run_id, series, step, rank)
                );
                CREATE TABLE IF NOT EXISTS ml_dist_barriers (
                    run_id TEXT NOT NULL,
                    step INTEGER NOT NULL,
                    rank INTEGER NOT NULL,
                    digest TEXT NOT NULL,
                    arrived_at_ms INTEGER NOT NULL,
                    PRIMARY KEY (run_id, step, rank)
                );
                """
            )
            conn.commit()
        finally:
            conn.close()

    def log_reduced(
        self, metrics: Dict[str, float], step: int, reduce: str = "mean"
    ) -> Dict[str, Tuple[bool, float]]:
        """Reports this rank's metrics and commits the reduced value when all ranks arrive."""
        results: Dict[str, Tuple[bool, float]] = {}
        conn = self._connect()
        committed_payload: Dict[str, float] = {}
        try:
            for key, val in metrics.items():
                conn.execute(
                    "INSERT OR REPLACE INTO ml_dist_metrics (run_id, series, step, rank, value) VALUES (?, ?, ?, ?, ?)",
                    (self.run_id, key, int(step), self.rank, float(val)),
                )
            conn.commit()
            for key in metrics:
                row = conn.execute(
                    "SELECT COUNT(*), COALESCE(SUM(value), 0.0) FROM ml_dist_metrics WHERE run_id=? AND series=? AND step=?",
                    (self.run_id, key, int(step)),
                ).fetchone()
                cnt = int(row[0]) if row else 0
                total = float(row[1]) if row else 0.0
                if cnt >= self.world_size:
                    reduced = total if reduce == "sum" else (total / float(cnt))
                    committed_payload[key] = reduced
                    results[key] = (True, reduced)
                else:
                    results[key] = (False, 0.0)
        finally:
            conn.close()

        if committed_payload:
            zwirl.log(committed_payload, step=step, run_id=self.run_id)
        return results

    def checkpoint_barrier(
        self, step: int, digest: str, timeout_sec: float = 0.0
    ) -> Dict[str, object]:
        """Registers rank checkpoint arrival and returns coherent manifest digest once all ranks arrive."""
        deadline = time.monotonic() + max(0.0, timeout_sec)
        while True:
            conn = self._connect()
            try:
                conn.execute(
                    "INSERT OR REPLACE INTO ml_dist_barriers (run_id, step, rank, digest, arrived_at_ms) VALUES (?, ?, ?, ?, ?)",
                    (self.run_id, int(step), self.rank, digest, int(time.time() * 1000)),
                )
                conn.commit()
                rows = conn.execute(
                    "SELECT rank, digest FROM ml_dist_barriers WHERE run_id=? AND step=? ORDER BY rank ASC",
                    (self.run_id, int(step)),
                ).fetchall()
            finally:
                conn.close()

            if len(rows) >= self.world_size:
                material = ";".join(f"{r}:{d}" for r, d in rows)
                coherent = "b3:" + hashlib.sha256(material.encode("utf-8")).hexdigest()
                return {
                    "released": True,
                    "arrived_ranks": len(rows),
                    "world_size": self.world_size,
                    "coherent_digest": coherent,
                }
            if time.monotonic() >= deadline:
                return {
                    "released": False,
                    "arrived_ranks": len(rows),
                    "world_size": self.world_size,
                    "coherent_digest": "",
                }
            time.sleep(0.05)
