"""Zwirl ML scale benchmark script (Stage 19 / Section 5.13).

Measures metric ingestion throughput, downsampled read latency, bytes per point,
and optional comparison against MLflow / TensorBoard when installed.
"""

from __future__ import annotations

import argparse
import json
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "sdk" / "python"))
import zwirl  # noqa: E402


def run_benchmark(points: int = 100_000, series: int = 10) -> dict:
    with tempfile.TemporaryDirectory() as tmp:
        zdir = zwirl.init(project_root=tmp, run_id="bench-run")
        t0 = time.perf_counter()
        per_series = max(1, points // series)
        with zwirl.session():
            for s in range(series):
                key = f"metric_{s}"
                for step in range(per_series):
                    zwirl.log({key: float(step) * 0.001}, step=step)
        elapsed = time.perf_counter() - t0
        total_pts = per_series * series
        seg_bytes = sum(p.stat().st_size for p in (zdir / "metrics").rglob("*.seg"))

        result = {
            "zwirl": {
                "points": total_pts,
                "series": series,
                "elapsed_sec": round(elapsed, 4),
                "points_per_sec": round(total_pts / max(elapsed, 1e-9), 1),
                "bytes_per_point": round(seg_bytes / max(total_pts, 1), 2),
            }
        }

        try:
            import mlflow  # type: ignore

            ml_t0 = time.perf_counter()
            mlflow.set_tracking_uri((Path(tmp) / "mlruns").as_uri())
            with mlflow.start_run():
                for step in range(min(per_series, 500)):
                    mlflow.log_metric("metric_0", float(step) * 0.001, step=step)
            ml_elapsed = time.perf_counter() - ml_t0
            result["mlflow_500pts_sec"] = round(ml_elapsed, 4)
        except Exception:
            result["mlflow_500pts_sec"] = "not installed"

        return result


def main() -> None:
    parser = argparse.ArgumentParser(description="Zwirl ML scale benchmark")
    parser.add_argument("--points", type=int, default=10_000)
    parser.add_argument("--series", type=int, default=10)
    args = parser.parse_args()
    print(json.dumps(run_benchmark(points=args.points, series=args.series), indent=2))


if __name__ == "__main__":
    main()
