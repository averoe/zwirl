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
import threading
import time
import unittest
from pathlib import Path
from typing import List, Tuple

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import zwirl  # noqa: E402
from zwirl import _cli  # noqa: E402
from zwirl import autolog, distributed, notebook, optuna_cb  # noqa: E402


REPO_ROOT = Path(__file__).resolve().parents[3]


def _find_native_exe(name: str) -> Path:
    env_key = "ZWIRL_BIN" if name == "zwirl" else "ZWIRL_HUB_BIN"
    if os.environ.get(env_key):
        return Path(os.environ[env_key])
    exe = f"{name}.exe" if os.name == "nt" else name
    sub = "cli" if name == "zwirl" else "hub"
    for preset in ("mingw", "release", "debug", "debug-asan", "win-msvc"):
        cand = REPO_ROOT / "build" / preset / "src" / sub / exe
        if cand.is_file():
            return cand
    return REPO_ROOT / "build" / "mingw" / "src" / sub / exe


ZWIRL_EXE = _find_native_exe("zwirl")
ZWIRL_HUB_EXE = _find_native_exe("zwirl-hub")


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
        self.assertFalse(report["env_matched"])
        self.assertFalse(report["data_matched"])
        self.assertEqual(report["rating"], "Degraded")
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


class Report021BugfixTests(unittest.TestCase):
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

    def test_m2_concurrent_log_artifact_threads(self) -> None:
        art = self.root / "shared.bin"
        art.write_bytes(b"payload-021")

        def _worker(idx: int) -> int:
            p = self.root / f"f_{idx}.bin"
            p.write_bytes(f"data-{idx}".encode("utf-8"))
            res = zwirl.log_artifact(p, name="concurrent-art", zwirl_dir=self.root / ".zwirl", run_id=f"r-{idx}")
            return int(res["version"])

        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            vers = list(pool.map(_worker, range(12)))
        self.assertEqual(sorted(vers), list(range(1, 13)))

    def test_m3_m4_e4_e5_e12_metrics_and_limits(self) -> None:
        zwirl.init(self.root, run_id="run-m34")
        long_name = "m_" + ("x" * 300)
        zwirl.log({long_name: 1.5})
        zwirl.log({long_name: 2.5})
        segs = list((self.root / ".zwirl" / "metrics" / "run-m34").glob("*.seg"))
        self.assertEqual(len(segs), 1)
        pts = _read_seg(segs[0])
        self.assertEqual([p[0] for p in pts], [0, 1])

        with self.assertRaises(ValueError):
            zwirl.log({"loss": 1.0}, step=-1)
        with self.assertRaises(ValueError):
            zwirl.log({"loss": 1.0}, step=1 << 70)
        with self.assertRaises(ValueError):
            zwirl.init(self.root, run_id="r" * 300)

    def test_m6_sklearn_imported_after_hook_and_m9_keep_last(self) -> None:
        zwirl.init(self.root, run_id="run-m9")
        for i in range(5):
            zwirl.save_state(step=i, model={"i": i}, keep_last=2)
        ckpts = list((self.root / ".zwirl" / "checkpoints" / "run-m9").glob("step-*.zwirlstate"))
        self.assertEqual(len(ckpts), 2)

        # RP3: log_dataset records data_hash on ml_runs
        ds = self.root / "train.csv"
        ds.write_text("x,y\n1,2\n", encoding="utf-8")
        dres = zwirl.log_dataset(ds, name="ds1", split="train", run_id="run-m9")
        conn = sqlite3.connect(str(self.root / ".zwirl" / "ml.db"))
        try:
            pj = conn.execute("SELECT params_json FROM ml_runs WHERE run_id='run-m9'").fetchone()[0]
        finally:
            conn.close()
        self.assertEqual(json.loads(pj).get("data_hash"), dres["content_hash"])


@unittest.skipUnless(ZWIRL_EXE.is_file(), "Native zwirl binary not built")
class Native021E2ETests(unittest.TestCase):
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

    def test_m1_slash_metric_repair_and_r3_subfolder_and_r4(self) -> None:
        self._cli("init", "--owner", "alice", check=True)
        # R3: subfolder invocation
        sub = self.root / "sub" / "nested"
        sub.mkdir(parents=True)
        st = self._cli("status", cwd=sub)
        self.assertEqual(st.returncode, 0, st.stderr)

        # M1: damage val/acc segment and verify health --fix actually truncates it
        zwirl.init(str(self.root), run_id="run-m1")
        zwirl.log({"val/acc": 0.9}, step=1)
        zwirl._close_seg_handles()
        seg = self.root / ".zwirl" / "metrics" / "run-m1" / "val%2Facc.seg"
        orig_sz = seg.stat().st_size
        self.assertEqual(orig_sz, 28)
        seg.write_bytes(seg.read_bytes() + b"JUNK")
        h_bad = self._cli("health")
        self.assertNotEqual(h_bad.returncode, 0)
        h_fix = self._cli("health", "--fix")
        self.assertEqual(h_fix.returncode, 0, h_fix.stdout + h_fix.stderr)
        self.assertEqual(seg.stat().st_size, 28)

        # R4: invalid @step rejected
        self.assertNotEqual(self._cli("reconstruct", "run-m1@-5").returncode, 0)
        self.assertNotEqual(self._cli("reconstruct", "run-m1@99999").returncode, 0)

    def test_s1_s2_save_twice_share_and_fetch(self) -> None:
        p1 = self.root / "proj1"
        p2 = self.root / "proj2"
        hub = self.root / "hub"
        p1.mkdir()
        p2.mkdir()
        self._cli("init", "--owner", "alice", cwd=p1, check=True)
        (p1 / "a.txt").write_text("v1\n", encoding="utf-8")
        self._cli("save", "first", cwd=p1, check=True)
        (p1 / "a.txt").write_text("v2\n", encoding="utf-8")
        self._cli("save", "second", cwd=p1, check=True)
        sh = self._cli("share", "--hub", str(hub), cwd=p1)
        self.assertEqual(sh.returncode, 0, sh.stdout + sh.stderr)

        self._cli("init", "--owner", "bob", cwd=p2, check=True)
        # Read proj1's workspace UUID to fetch
        ws_id = ""
        for line in (p1 / ".zwirl" / "config.toml").read_text(encoding="utf-8").splitlines():
            if "active_workspace_id" in line:
                ws_id = line.split("=")[1].strip().strip("'\"")
        ft = self._cli("fetch", "--hub", str(hub), "--workspace", ws_id, cwd=p2)
        self.assertEqual(ft.returncode, 0, ft.stdout + ft.stderr)

    def test_q1_q3_q6_job_queue_and_e1_atomic_load(self) -> None:
        self._cli("init", "--owner", "alice", check=True)
        # Q1 + Q3 + Q6: submit failing command and run concurrently with 2 runners
        # Q7: quoted single arg without --shell must be rejected
        bad_sub = self._cli("submit", "python -c 'print(1)'")
        self.assertNotEqual(bad_sub.returncode, 0)

        sub = self._cli(
            "submit", "--name", "my run", "--",
            sys.executable, "-c", "import sys; sys.exit(4)"
        )
        self.assertEqual(sub.returncode, 0, sub.stderr)
        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            rcs = list(pool.map(lambda _: self._cli("queue", "--run-next").returncode, range(2)))
        self.assertIn(4, rcs)
        self.assertIn(0, rcs)  # Second runner saw no eligible job

        # E1: file -> directory conflict during load leaves other files untouched
        f1 = self.root / "keep.txt"
        f2 = self.root / "conflict"
        f1.write_text("original\n", encoding="utf-8")
        f2.write_text("file-content\n", encoding="utf-8")
        sv = self._cli("save", "before-dir", check=True)
        snap = sv.stdout.strip().split()[-1]
        f1.write_text("modified\n", encoding="utf-8")
        f2.unlink()
        f2.mkdir()
        (f2 / "inner.txt").write_text("inside\n", encoding="utf-8")
        ld = self._cli("load", snap)
        self.assertNotEqual(ld.returncode, 0)
        self.assertEqual(f1.read_text(encoding="utf-8"), "modified\n")

    @unittest.skipUnless(ZWIRL_HUB_EXE.is_file(), "Native zwirl-hub binary not built")
    def test_d1_malformed_content_length_does_not_crash_hub(self) -> None:
        port = _free_port()
        hub_proc = subprocess.Popen(
            [str(ZWIRL_HUB_EXE), "--host", "127.0.0.1", "--port", str(port), "--data-dir", str(self.root / "hubd")],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            time.sleep(0.4)
            for bad_hdr in (
                b"POST /v1/events HTTP/1.1\r\nHost: localhost\r\nContent-Length: abc\r\n\r\n",
                b"POST /v1/events HTTP/1.1\r\nHost: localhost\r\nContent-Length: 999999999999999999999\r\n\r\n",
            ):
                with socket.create_connection(("127.0.0.1", port), timeout=2.0) as s:
                    s.sendall(bad_hdr)
                    resp = s.recv(1024)
                    self.assertIn(b"400", resp)
            # Hub is still alive
            self.assertIsNone(hub_proc.poll())
        finally:
            hub_proc.terminate()
            hub_proc.wait(timeout=5)
            if hub_proc.stdout:
                hub_proc.stdout.close()
            if hub_proc.stderr:
                hub_proc.stderr.close()

    def test_d2_webhook_delivery_and_g4_multiline_csv(self) -> None:
        import http.server

        received: List[bytes] = []

        class _Handler(http.server.BaseHTTPRequestHandler):
            def do_POST(self) -> None:
                n = int(self.headers.get("Content-Length", "0"))
                received.append(self.rfile.read(n))
                self.send_response(200)
                self.end_headers()

            def log_message(self, fmt: str, *args: object) -> None:
                pass

        srv = http.server.HTTPServer(("127.0.0.1", 0), _Handler)
        t = threading.Thread(target=srv.serve_forever, daemon=True)
        t.start()
        try:
            self._cli("init", "--owner", "alice", check=True)
            port = srv.server_address[1]
            self._cli(
                "alert-add", "--name", "wh", "--condition", "status == failed",
                "--sink", "webhook", "--target", f"http://127.0.0.1:{port}/hook", check=True
            )
            fail_run = self._cli("run", "--", sys.executable, "-c", "import sys; sys.exit(2)")
            self.assertEqual(fail_run.returncode, 2)
            conn = sqlite3.connect(str(self.root / ".zwirl" / "ml.db"))
            try:
                rid = conn.execute("SELECT run_id FROM ml_runs LIMIT 1").fetchone()[0]
            finally:
                conn.close()
            self._cli("diagnose", rid, check=True)
            self.assertGreaterEqual(len(received), 1)
        finally:
            srv.shutdown()
            srv.server_close()

        # G4: multi-line quoted CSV import
        csv_p = self.root / "notes.csv"
        csv_p.write_text(f'run_id,notes\n{rid},"line1\nline2, with comma"\n', encoding="utf-8")
        imp = self._cli("table-import", str(csv_p))
        self.assertEqual(imp.returncode, 0, imp.stdout + imp.stderr)


class Report022BugfixTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        self._old_cwd = os.getcwd()
        os.chdir(self.root)

    def tearDown(self) -> None:
        zwirl._close_seg_handles()
        os.chdir(self._old_cwd)
        self._tmp.cleanup()

    def _cli(self, *args: str, cwd: Path | None = None, check: bool = False) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(ZWIRL_EXE), *args],
            cwd=str(cwd or self.root),
            capture_output=True,
            text=True,
            check=check,
        )

    def test_k8_resume_step_across_processes_and_k9_db_pruning(self) -> None:
        zwirl.init(str(self.root), run_id="run-k8")
        zwirl.log({"loss": 1.0})
        zwirl.log({"loss": 0.8})
        zwirl.save_state(model={"epoch": 1})
        zwirl.save_state(model={"epoch": 2})
        zwirl.save_state(model={"epoch": 3}, keep_last=2)
        zwirl._close_seg_handles()

        # K9: ml_checkpoints only has 2 rows left
        conn = sqlite3.connect(str(self.root / ".zwirl" / "ml.db"))
        try:
            cnt = conn.execute("SELECT COUNT(*) FROM ml_checkpoints WHERE run_id='run-k8'").fetchone()[0]
        finally:
            conn.close()
        self.assertEqual(cnt, 2)

        # K8: fresh Python process with same run_id continues at step 2 instead of 0
        proc = subprocess.run(
            [
                sys.executable, "-c",
                f"import sys; sys.path.insert(0, {repr(str(REPO_ROOT / 'sdk' / 'python'))}); "
                "import zwirl; zwirl.init('.', run_id='run-k8'); zwirl.log({'loss': 0.5})",
            ],
            cwd=str(self.root),
            capture_output=True,
            text=True,
            check=True,
        )
        self.assertEqual(proc.returncode, 0)
        pts = _read_seg(self.root / ".zwirl" / "metrics" / "run-k8" / "loss.seg")
        self.assertEqual([p[0] for p in pts], [0, 1, 2])

    @unittest.skipUnless(ZWIRL_EXE.is_file(), "Native zwirl binary not built")
    def test_k1_k2_gc_safety_and_n1_sdk_checkpoint_verify_and_d5_blob_hash(self) -> None:
        self._cli("init", "--owner", "alice", check=True)
        (self.root / "data.csv").write_text("x,y\n1,2\n", encoding="utf-8")
        # N1 + D8: Python script logs dataset + checkpoint during zwirl run, then reconstruct verifies both
        script = self.root / "train_n1.py"
        script.write_text(
            f"import sys; sys.path.insert(0, {repr(str(REPO_ROOT / 'sdk' / 'python'))})\n"
            "import zwirl\n"
            "zwirl.init('.')\n"
            "zwirl.log_dataset('data.csv', name='ds')\n"
            "zwirl.log({'acc': 0.9}, step=1)\n"
            "zwirl.save_state(step=1, model={'w': [1, 2]})\n",
            encoding="utf-8",
        )
        self._cli("run", "--", sys.executable, str(script), check=True)
        conn = sqlite3.connect(str(self.root / ".zwirl" / "ml.db"))
        try:
            rid = conn.execute("SELECT run_id FROM ml_runs ORDER BY started_at_ms DESC LIMIT 1").fetchone()[0]
        finally:
            conn.close()

        rec = self._cli("--json", "reconstruct", rid, "--resume", check=True)
        rep = json.loads(rec.stdout)
        self.assertTrue(rep["code_restored"], rep)
        self.assertTrue(rep["checkpoint_valid"], rep)
        self.assertTrue(rep["data_matched"], rep)

        # K2: save twice, gc, then share + health --full must succeed
        (self.root / "f.txt").write_text("v1\n", encoding="utf-8")
        self._cli("save", "s1", check=True)
        (self.root / "f.txt").write_text("v2\n", encoding="utf-8")
        self._cli("save", "s2", check=True)
        gc_dry = self._cli("gc", "--dry-run", check=True)
        self.assertIn("Dry-run", gc_dry.stdout)
        self._cli("gc", check=True)
        hub = self.root / "hub_k2"
        sh = self._cli("share", "--hub", str(hub))
        self.assertEqual(sh.returncode, 0, sh.stdout + sh.stderr)

        # D5: replace stored model blob with same-size different bytes -> health --full & model-fetch must fail
        art = self.root / "m.safetensors"
        hdr = b'{"w":{"dtype":"F32","shape":[1],"data_offsets":[0,4]}}'
        art.write_bytes(len(hdr).to_bytes(8, "little") + hdr + b"\x00\x00\x00\x00")
        ares = zwirl.log_artifact(art, name="m_art", kind="checkpoint", zwirl_dir=self.root / ".zwirl", run_id=rid)
        self._cli("model-register", "m_d5", "--run", rid, "--artifact", "m_art:v1", check=True)
        blob_file = self.root / ".zwirl" / "artifacts" / "blobs" / ares["content_hash"]
        # Find the file blob inside blobs dir
        for bf in (self.root / ".zwirl" / "artifacts" / "blobs").iterdir():
            orig = bf.read_bytes()
            bf.write_bytes(bytes([b ^ 0xFF for b in orig]))  # exact same size, different content
        self.assertNotEqual(self._cli("health", "--full").returncode, 0)
        self.assertNotEqual(self._cli("model-fetch", "m_d5:v1").returncode, 0)

    @unittest.skipUnless(ZWIRL_EXE.is_file(), "Native zwirl binary not built")
    def test_k3_conflict_resolve_share_and_k4_subfolder_and_k10(self) -> None:
        p1 = self.root / "p1"
        p2 = self.root / "p2"
        hub = self.root / "hub"
        p1.mkdir()
        p2.mkdir()
        self._cli("init", "--owner", "alice", cwd=p1, check=True)
        (p1 / "shared.txt").write_text("base\n", encoding="utf-8")
        self._cli("save", "base", cwd=p1, check=True)
        self._cli("share", "--hub", str(hub), cwd=p1, check=True)

        # K4: run a script inside a subfolder using relative path
        sub = p1 / "scripts"
        sub.mkdir()
        (sub / "sub_train.py").write_text("print('SUBFOLDER_OK')\n", encoding="utf-8")
        rsub = self._cli("run", "--", sys.executable, "sub_train.py", cwd=sub)
        self.assertEqual(rsub.returncode, 0, rsub.stdout + rsub.stderr)
        self.assertIn("SUBFOLDER_OK", rsub.stdout)

        # K10: invalid webhook URL rejected by alert-add
        self.assertNotEqual(
            self._cli("alert-add", "--name", "bad", "--condition", "status == failed",
                      "--sink", "webhook", "--target", "file:///etc/passwd", cwd=p1).returncode,
            0,
        )

        # K3: create conflict on p1 vs p2, list conflicts, resolve, then share
        ws_id = ""
        for line in (p1 / ".zwirl" / "config.toml").read_text(encoding="utf-8").splitlines():
            if "active_workspace_id" in line:
                ws_id = line.split("=")[1].strip().strip("'\"")
        self._cli("init", "--owner", "bob", cwd=p2, check=True)
        # First p2 fetches & pulls base so p2 shares common ancestor with p1
        self._cli("fetch", "--hub", str(hub), "--workspace", ws_id, cwd=p2, check=True)
        self._cli("pull", "--hub", str(hub), "--workspace", ws_id, cwd=p2, check=True)

        # Push conflicting change from p1
        (p1 / "shared.txt").write_text("alice-edit\n", encoding="utf-8")
        self._cli("save", "alice", cwd=p1, check=True)
        self._cli("share", "--hub", str(hub), cwd=p1, check=True)

        # p2 has its own edit to shared.txt
        (p2 / "shared.txt").write_text("bob-edit\n", encoding="utf-8")
        self._cli("save", "bob", cwd=p2, check=True)
        self._cli("fetch", "--hub", str(hub), "--workspace", ws_id, cwd=p2, check=True)
        pl = self._cli("pull", "--hub", str(hub), "--workspace", ws_id, cwd=p2)
        self.assertNotEqual(pl.returncode, 0)
        self.assertIn("<<<<<<< ours", (p2 / "shared.txt").read_text(encoding="utf-8"))
        confs = self._cli("conflicts", cwd=p2, check=True)
        self.assertIn("shared.txt", confs.stdout)
        self._cli("resolve", "shared.txt", "--ours", cwd=p2, check=True)
        self.assertEqual((p2 / "shared.txt").read_text(encoding="utf-8"), "bob-edit\n")
        self.assertEqual(self._cli("conflicts", cwd=p2, check=True).stdout.strip(), "No open conflicts.")


if __name__ == "__main__":
    unittest.main()
