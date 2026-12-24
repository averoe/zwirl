"""End-to-end and unit regression tests for Zwirl bug report resolutions (N1-N36, P1-P28)."""

from __future__ import annotations

import concurrent.futures
import json
import os
import random
import socket
import sqlite3
import struct
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from typing import List, Tuple

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import zwirl  # noqa: E402
from zwirl import _cli  # noqa: E402
from zwirl import autolog, distributed, notebook, optuna_cb  # noqa: E402


REPO_ROOT = Path(__file__).resolve().parents[3]
ZWIRL_EXE = REPO_ROOT / "build" / "mingw" / "src" / "cli" / "zwirl.exe"
ZWIRL_HUB_EXE = REPO_ROOT / "build" / "mingw" / "src" / "hub" / "zwirl-hub.exe"


def _free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def _read_seg(seg_path: Path) -> List[Tuple[int, int, float]]:
    data = seg_path.read_bytes()
    out: List[Tuple[int, int, float]] = []
    for off in range(0, len(data) - (len(data) % 28), 28):
        step, ts, val, _crc = struct.unpack("<qqdI", data[off : off + 28])
        out.append((step, ts, val))
    return out


class PythonBugfixTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        self._old_cwd = os.getcwd()
        os.chdir(self.root)
        zwirl.init(self.root)

    def tearDown(self) -> None:
        zwirl._close_seg_handles()
        os.chdir(self._old_cwd)
        self._tmp.cleanup()

    def test_p1_no_path_fallback(self) -> None:
        fake_dir = self.root / "fakepath"
        fake_dir.mkdir()
        exe_name = "zwirl.exe" if os.name == "nt" else "zwirl"
        (fake_dir / exe_name).write_text("echo loop\n", encoding="utf-8")
        old_path = os.environ.get("PATH", "")
        try:
            os.environ["PATH"] = str(fake_dir) + os.pathsep + old_path
            bin_dir = Path(_cli.__file__).resolve().parent / "bin"
            if not (bin_dir / exe_name).exists():
                self.assertIsNone(_cli._find_binary("zwirl"))
        finally:
            os.environ["PATH"] = old_path

    def test_p3_p4_p17_p18_save_and_resume_state(self) -> None:
        zwirl.init(self.root, run_id="run-state-1")
        random.seed(12345)
        expected_next = random.random()
        random.seed(12345)

        payload = {"weights": [1, 2, 3], "nested": {"lr": 1e-4}}
        ckpt_path = zwirl.save_state(
            step=10,
            model=payload,
            extra={"epoch": 1},
        )
        self.assertTrue(Path(ckpt_path).exists())

        # Mutate RNG state before resume
        random.random()
        random.random()

        # P4: bad destination raises
        with self.assertRaises(Exception):
            zwirl.save_state(step=1, model=object(), path=str(self.root / "nonexistent_parent" / "\x00bad"))

        # P18: corrupt latest.json falls back to step-10.zwirlstate
        ckpt_dir = self.root / ".zwirl" / "checkpoints" / "run-state-1"
        (ckpt_dir / "latest.json").write_text("{corrupt json", encoding="utf-8")
        loaded = zwirl.resume("run-state-1", restore_rng=True)
        self.assertIsNotNone(loaded)
        assert loaded is not None
        self.assertEqual(loaded["step"], 10)
        self.assertEqual(loaded["extra"]["epoch"], 1)
        self.assertEqual(loaded["model"], payload)
        # P17: Python RNG state restored
        self.assertAlmostEqual(random.random(), expected_next)

        # N10 / N11: run and checkpoint registered in ml.db
        db_path = self.root / ".zwirl" / "ml.db"
        conn = sqlite3.connect(str(db_path))
        try:
            runs = conn.execute("SELECT run_id FROM ml_runs WHERE run_id = ?", ("run-state-1",)).fetchall()
            ckpts = conn.execute("SELECT step FROM ml_checkpoints WHERE run_id = ?", ("run-state-1",)).fetchall()
        finally:
            conn.close()
        self.assertEqual(len(runs), 1)
        self.assertEqual(len(ckpts), 1)
        self.assertEqual(ckpts[0][0], 10)

    def test_p9_p10_p11_p12_p14_p22_metrics_and_safety(self) -> None:
        zwirl.init(self.root, run_id="run-m1")
        # P9: val/acc and val_acc do not collide
        zwirl.log({"val/acc": 0.81, "val_acc": 0.42}, step=1)
        s_slash = _read_seg(self.root / ".zwirl" / "metrics" / "run-m1" / "val%2Facc.seg")
        s_under = _read_seg(self.root / ".zwirl" / "metrics" / "run-m1" / "val_acc.seg")
        self.assertEqual(len(s_slash), 1)
        self.assertEqual(len(s_under), 1)
        self.assertAlmostEqual(s_slash[0][2], 0.81)
        self.assertAlmostEqual(s_under[0][2], 0.42)

        # P11: non-numeric metric does not discard subsequent metrics
        zwirl.log({"bad": "not-a-number", "good": 3.5}, step=2)  # type: ignore[dict-item]
        s_good = _read_seg(self.root / ".zwirl" / "metrics" / "run-m1" / "good.seg")
        self.assertAlmostEqual(s_good[0][2], 3.5)

        # P10: >10000 metrics logged without dropping
        zwirl.init(self.root, run_id="run-m2")
        for i in range(10500):
            zwirl.log({"loss": float(i)}, step=i)
        self.assertEqual(len(_read_seg(self.root / ".zwirl" / "metrics" / "run-m2" / "loss.seg")), 10500)

        # P12: corrupt record in middle of segment detected & backed up on fix
        zwirl.init(self.root, run_id="run-m1")
        zwirl.log({"good": 4.5}, step=3)
        zwirl._close_seg_handles()
        seg_path = self.root / ".zwirl" / "metrics" / "run-m1" / "good.seg"
        raw = bytearray(seg_path.read_bytes())
        raw[10] ^= 0xFF
        seg_path.write_bytes(bytes(raw))
        report_ro = zwirl.health(fix=False)
        self.assertFalse(report_ro["healthy"])
        report_fix = zwirl.health(fix=True)
        self.assertTrue(seg_path.with_suffix(".seg.bak").exists())
        self.assertGreaterEqual(report_fix["repaired_segments"], 1)

        # P14: path traversal rejected
        with self.assertRaises(ValueError):
            zwirl.log({"loss": 1.0}, step=1, run_id="../escape")
        with self.assertRaises(ValueError):
            zwirl.log_table("../escape", zwirl.Table(["a"]))

        # P22: log_histogram filters NaN without crashing
        hist = zwirl.log_histogram("grads", [1.0, float("nan"), 2.0, float("inf")], step=1)
        self.assertEqual(hist["non_finite"], 2)

    def test_p6_p7_p20_p23_p24_notebook_and_mirror(self) -> None:
        # P20
        limits = notebook.platform_limits("local")
        self.assertIn("storage", limits)
        self.assertEqual(notebook.get_secret("NONEXISTENT_ZWIRL_SECRET", "fallback"), "fallback")

        # P23
        self.assertEqual(notebook.parse_duration_seconds("2d"), 2 * 86400.0)
        with self.assertRaises(ValueError):
            notebook.parse_duration_seconds("abc")

        # P6 & P7: mirror_pack with str paths preserves ml.db and media
        zwirl.init(self.root, run_id="run-mirror")
        zwirl.log({"loss": 0.25}, step=1)
        media_dir = self.root / ".zwirl" / "media"
        media_dir.mkdir(parents=True, exist_ok=True)
        (media_dir / "sample.bin").write_bytes(b"imgdata")

        mirror_dir = self.root / "mirror_dir"
        pack_path = notebook.mirror_pack(str(self.root / ".zwirl"), str(mirror_dir))
        self.assertTrue(pack_path.exists())
        restore_dir = self.root / "restored" / ".zwirl"
        self.assertTrue(notebook.resume_latest(str(mirror_dir), str(restore_dir)))
        self.assertTrue((restore_dir / "ml.db").exists())
        self.assertEqual((restore_dir / "media" / "sample.bin").read_bytes(), b"imgdata")

        # P24: corrupt mirror pack returns False cleanly instead of crashing
        pack_path.write_bytes(b"not a tar archive")
        self.assertFalse(notebook.resume_latest(mirror_dir, self.root / "restored_bad"))

    def test_p8_p15_p19_p21_p25_p28_misc(self) -> None:
        # P8: distributed coordinator run_id
        zwirl.init(self.root, run_id="run-other")
        coord = distributed.DistributedCoordinator("run-dist-9", rank=0, world_size=1, zwirl_dir=self.root / ".zwirl")
        coord.log_reduced({"loss": 0.5}, step=1)
        self.assertEqual(len(_read_seg(self.root / ".zwirl" / "metrics" / "run-dist-9" / "loss.seg")), 1)

        # P15 & P25: argparse redaction + idempotent hooks
        import argparse
        zwirl.init(self.root, run_id="run-hooks")
        parser = argparse.ArgumentParser()
        parser.add_argument("--api_key", default="secret-123")
        parser.add_argument("--lr", type=float, default=0.01)
        autolog.install_safe_hooks()
        autolog.install_safe_hooks()
        args = parser.parse_args([])
        self.assertEqual(args.lr, 0.01)
        if autolog.recorded_args():
            self.assertEqual(autolog.recorded_args().get("api_key"), "***REDACTED***")

        # P19: invalid .pt rejected
        bad_pt = self.root / "junk.pt"
        bad_pt.write_bytes(b"not a zip or pickle")
        with self.assertRaises(ValueError):
            zwirl.log_artifact(bad_pt, name="bad-ckpt", kind="checkpoint")

        # P21: join_tables preserves duplicates
        t1 = zwirl.Table(["run_id", "a"])
        t1.add("r1", 1)
        t1.add("r1", 2)
        t2 = zwirl.Table(["run_id", "b"])
        t2.add("r1", 10)
        joined = zwirl.join_tables(t1, t2, on="run_id")
        self.assertEqual(len(joined.rows), 2)

        # P28: Optuna pruned trial with value=None skipped cleanly
        cb = optuna_cb.ZwirlOptunaCallback(metric_name="val_loss")

        class _FakeTrial:
            number = 0
            value = None
            params = {"lr": 0.1}
            state = "PRUNED"

        cb(None, _FakeTrial())


@unittest.skipUnless(ZWIRL_EXE.is_file(), "Native zwirl.exe not built")
class NativeCliE2ETests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _cli(self, *args: str, cwd: Path | None = None, check: bool = False) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(ZWIRL_EXE), *args],
            cwd=str(cwd or self.root),
            capture_output=True,
            text=True,
            check=check,
        )

    def test_n1_n3_n4_n6_n7_n8_n27_run_gate_reconstruct_and_corrupt(self) -> None:
        init_res = self._cli("init", "--owner", "alice")
        self.assertEqual(init_res.returncode, 0, init_res.stderr)

        script = self.root / "train.py"
        script.write_text(
            "import os, sys\n"
            f"sys.path.insert(0, {repr(str(REPO_ROOT / 'sdk' / 'python'))})\n"
            "import zwirl\n"
            "rid = os.environ.get('ZWIRL_RUN_ID')\n"
            "assert rid, 'ZWIRL_RUN_ID missing'\n"
            "print('HELLO_LIVE_OUTPUT')\n"
            "zwirl.log({'val/loss': 0.125}, step=1)\n",
            encoding="utf-8",
        )
        orig_bytes = script.read_bytes()

        run_res = self._cli("run", "--exp", "e2e", "--", sys.executable, str(script))
        self.assertEqual(run_res.returncode, 0, run_res.stdout + run_res.stderr)
        self.assertIn("HELLO_LIVE_OUTPUT", run_res.stdout)

        conn = sqlite3.connect(str(self.root / ".zwirl" / "ml.db"))
        try:
            row = conn.execute("SELECT run_id, exit_code FROM ml_runs ORDER BY started_at_ms DESC LIMIT 1").fetchone()
        finally:
            conn.close()
        self.assertIsNotNone(row)
        run_id, exit_code = row
        self.assertEqual(exit_code, 0)

        # N8: output.log captured
        out_log = self.root / ".zwirl" / "runs" / run_id / "output.log"
        self.assertTrue(out_log.is_file())
        self.assertIn("HELLO_LIVE_OUTPUT", out_log.read_text(encoding="utf-8"))

        # N1: gate sees SDK metric under run_id
        gate_res = self._cli(
            "gate",
            "--metric",
            "val/loss",
            "--baseline",
            run_id,
            "--candidate",
            run_id,
            "--direction",
            "min",
        )
        self.assertEqual(gate_res.returncode, 0, gate_res.stdout + gate_res.stderr)

        # N27: compare --json emits valid JSON
        cmp_res = self._cli("compare", run_id, run_id, "--json")
        self.assertEqual(cmp_res.returncode, 0, cmp_res.stderr)
        json.loads(cmp_res.stdout)

        # N4: non-zero exit code propagated accurately
        fail_res = self._cli("run", "--", sys.executable, "-c", "import sys; sys.exit(3)")
        self.assertEqual(fail_res.returncode, 3)

        # N3: mutate workspace file, then reconstruct --resume materializes verified snapshot byte-for-byte
        script.write_text("# corrupted workspace edit\n", encoding="utf-8")
        rec_res = self._cli("--json", "reconstruct", run_id, "--resume")
        self.assertEqual(rec_res.returncode, 0, rec_res.stdout + rec_res.stderr)
        report = json.loads(rec_res.stdout)
        self.assertTrue(report["code_restored"])
        self.assertEqual(report["rating"], "Exact setup")
        restored_script = Path(report["workspace_dir"]) / "train.py"
        self.assertTrue(restored_script.is_file())
        self.assertEqual(restored_script.read_bytes(), orig_bytes)

        # N3: corrupt stored objects and verify reconstruct reports Degraded/Unverifiable
        obj_files = [p for p in (self.root / ".zwirl" / "objects").rglob("*") if p.is_file()]
        self.assertTrue(obj_files)
        for obj in obj_files:
            obj.write_bytes(b"garbage_corrupt_bytes")
        rec_bad = self._cli("--json", "reconstruct", run_id, "--resume")
        bad_report = json.loads(rec_bad.stdout)
        self.assertFalse(bad_report["code_restored"])
        self.assertNotEqual(bad_report["rating"], "Exact setup")

    def test_n2_eight_parallel_runs(self) -> None:
        self._cli("init", "--owner", "alice", check=True)
        (self.root / "noop.py").write_text("print('ok')\n", encoding="utf-8")

        def _one(idx: int) -> int:
            res = self._cli("run", "--exp", f"par-{idx}", "--", sys.executable, "noop.py")
            return res.returncode

        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            codes = list(pool.map(_one, range(8)))
        self.assertEqual(codes, [0] * 8)

    def test_n14_n15_n16_n17_n18_registry_security(self) -> None:
        self._cli("init", "--owner", "alice", check=True)
        self._cli("model-role", "alice", "admin", check=True)
        self._cli("model-role", "bob", "admin", check=True)

        # N17: non-existent run rejected
        bad_reg = self._cli("model-register", "m1", "--run", "no-such-run", "--artifact", "missing.pt")
        self.assertNotEqual(bad_reg.returncode, 0)

        # Create real run + valid artifact
        (self.root / "t.py").write_text("print(1)\n", encoding="utf-8")
        self._cli("run", "--", sys.executable, "t.py", check=True)
        conn = sqlite3.connect(str(self.root / ".zwirl" / "ml.db"))
        try:
            run_id = conn.execute("SELECT run_id FROM ml_runs LIMIT 1").fetchone()[0]
        finally:
            conn.close()
        art = self.root / "model.safetensors"
        header = b'{"w":{"dtype":"F32","shape":[1],"data_offsets":[0,4]}}'
        art.write_bytes(len(header).to_bytes(8, "little") + header + b"\x00\x00\x00\x00")
        zwirl.log_artifact(art, name="m1-art", kind="checkpoint", zwirl_dir=self.root / ".zwirl", run_id=run_id)
        self._cli("model-register", "m1", "--run", run_id, "--artifact", "m1-art:v1", check=True)

        # N18: invalid stage / version rejected
        self.assertNotEqual(self._cli("model-promote", "m1", "--version", "99", "--stage", "production", "--actor", "alice").returncode, 0)
        self.assertNotEqual(self._cli("model-promote", "m1", "--version", "1", "--stage", "bogus", "--actor", "alice").returncode, 0)

        # Valid request by alice
        prom = self._cli("model-promote", "m1", "--version", "1", "--stage", "staging", "--actor", "alice")
        self.assertEqual(prom.returncode, 0, prom.stdout + prom.stderr)

        req_id = ""
        for tok in prom.stdout.replace("(", " ").replace(")", " ").split():
            if tok.startswith("promo-") or tok.startswith("req-"):
                req_id = tok
                break
        self.assertTrue(req_id, prom.stdout)

        # N14: case-insensitive self-approval blocked
        self_app = self._cli("model-approve", req_id, "--actor", "ALICE")
        self.assertNotEqual(self_app.returncode, 0)

        # Bob approves
        ok_app = self._cli("model-approve", req_id, "--actor", "bob")
        self.assertEqual(ok_app.returncode, 0, ok_app.stdout + ok_app.stderr)

        # N16: second approval rejected
        dup_app = self._cli("model-approve", req_id, "--actor", "bob")
        self.assertNotEqual(dup_app.returncode, 0)

    @unittest.skipUnless(ZWIRL_HUB_EXE.is_file(), "Native zwirl-hub.exe not built")
    def test_n5_n20_http_hub_share(self) -> None:
        # N20: non-loopback without token refuses to start
        no_tok = subprocess.run(
            [str(ZWIRL_HUB_EXE), "--host", "0.0.0.0", "--port", str(_free_port()), "--data-dir", str(self.root / "badhub")],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertNotEqual(no_tok.returncode, 0)

        port = _free_port()
        hub_data = self.root / "hubdata"
        hub_proc = subprocess.Popen(
            [str(ZWIRL_HUB_EXE), "--host", "127.0.0.1", "--port", str(port), "--token", "secret123", "--data-dir", str(hub_data)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            time.sleep(0.5)
            self._cli("init", "--owner", "alice", check=True)
            (self.root / "code.py").write_text("x = 1\n", encoding="utf-8")
            self._cli("save", "initial", check=True)

            share_res = self._cli("share", "--hub", f"http://127.0.0.1:{port}", "--token", "secret123")
            self.assertEqual(share_res.returncode, 0, share_res.stdout + share_res.stderr)
            self.assertFalse((self.root / "http:").exists())
            self.assertTrue((hub_data / "objects").exists())
        finally:
            hub_proc.terminate()
            hub_proc.wait(timeout=5)
            if hub_proc.stdout:
                hub_proc.stdout.close()
            if hub_proc.stderr:
                hub_proc.stderr.close()


if __name__ == "__main__":
    unittest.main()
