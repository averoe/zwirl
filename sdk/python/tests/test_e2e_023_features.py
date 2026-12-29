import json
import os
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import zwirl  # noqa: E402

ROOT = Path(__file__).resolve().parents[3]
ZWIRL_BIN = ROOT / "build" / "mingw" / "src" / "cli" / "zwirl.exe"


@unittest.skipUnless(ZWIRL_BIN.exists(), "zwirl.exe not built")
class Features023Tests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="zwirl_023_feat_"))
        subprocess.run([str(ZWIRL_BIN), "init"], cwd=self.tmp, check=True, capture_output=True)

    def tearDown(self) -> None:
        zwirl._close_seg_handles()
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_g1_g5_f5_e9_audit_trace_diff_export(self) -> None:
        # G1: non-admin cannot grant admin after bootstrap
        r_ok = subprocess.run(
            [str(ZWIRL_BIN), "model-role", "bob", "viewer", "--actor", "admin"],
            cwd=self.tmp, capture_output=True, text=True,
        )
        self.assertEqual(r_ok.returncode, 0, r_ok.stderr)
        r_deny = subprocess.run(
            [str(ZWIRL_BIN), "model-role", "bob", "admin", "--actor", "bob"],
            cwd=self.tmp, capture_output=True, text=True,
        )
        self.assertNotEqual(r_deny.returncode, 0)

        # D6: audit-verify passes
        r_aud = subprocess.run(
            [str(ZWIRL_BIN), "audit-verify"], cwd=self.tmp, capture_output=True, text=True
        )
        self.assertEqual(r_aud.returncode, 0, r_aud.stderr)

        # G5: corrupt TensorBoard file fails import
        tb_bad = self.tmp / "events.out.tfevents.bad"
        tb_bad.write_bytes(b"not-a-valid-tfrecord")
        r_tb = subprocess.run(
            [str(ZWIRL_BIN), "import", "--from", "tensorboard", str(tb_bad)],
            cwd=self.tmp, capture_output=True, text=True,
        )
        self.assertNotEqual(r_tb.returncode, 0)

        # RP3 + run --data + trace + diff + export/import-bundle + F5
        ds = self.tmp / "train.csv"
        ds.write_text("x,y\n1,2\n", encoding="utf-8")
        r1 = subprocess.run(
            [str(ZWIRL_BIN), "--json", "run", "--data", str(ds), "--", sys.executable, "-c", "pass"],
            cwd=self.tmp, capture_output=True, text=True,
        )
        self.assertEqual(r1.returncode, 0, r1.stderr)
        run1_id = json.loads(r1.stdout)["run_id"]

        r2 = subprocess.run(
            [str(ZWIRL_BIN), "--json", "run", "--", sys.executable, "-c", "pass"],
            cwd=self.tmp, capture_output=True, text=True,
        )
        self.assertEqual(r2.returncode, 0, r2.stderr)
        run2_id = json.loads(r2.stdout)["run_id"]

        # trace --json finds dataset artifact
        r_tr = subprocess.run(
            [str(ZWIRL_BIN), "trace", str(ds), "--json"],
            cwd=self.tmp, capture_output=True, text=True,
        )
        self.assertEqual(r_tr.returncode, 0, r_tr.stderr)
        tr_j = json.loads(r_tr.stdout)
        self.assertEqual(len(tr_j["matches"]), 1)
        self.assertEqual(tr_j["matches"][0]["producing_run"], run1_id)

        # diff --json compares run1 & run2
        r_df = subprocess.run(
            [str(ZWIRL_BIN), "diff", run1_id, run2_id, "--json"],
            cwd=self.tmp, capture_output=True, text=True,
        )
        self.assertEqual(r_df.returncode, 0, r_df.stderr)
        self.assertEqual(json.loads(r_df.stdout)["run_a"], run1_id)

        # export & import-bundle
        bundle = self.tmp / "b.json"
        r_ex = subprocess.run(
            [str(ZWIRL_BIN), "export", run1_id, "-o", str(bundle)],
            cwd=self.tmp, capture_output=True, text=True,
        )
        self.assertEqual(r_ex.returncode, 0, r_ex.stderr)
        r_im = subprocess.run(
            [str(ZWIRL_BIN), "import-bundle", str(bundle)],
            cwd=self.tmp, capture_output=True, text=True,
        )
        self.assertEqual(r_im.returncode, 0, r_im.stderr)

        # F5: invalid report --query fails
        r_q = subprocess.run(
            [str(ZWIRL_BIN), "report", "--query", "garbage !!"],
            cwd=self.tmp, capture_output=True, text=True,
        )
        self.assertNotEqual(r_q.returncode, 0)

        # E9: corrupt ml.db recovers cleanly
        (self.tmp / ".zwirl" / "ml.db").write_bytes(b"corrupt-db-bytes")
        r_rec = subprocess.run(
            [str(ZWIRL_BIN), "runs"],
            cwd=self.tmp, capture_output=True, text=True,
        )
        self.assertEqual(r_rec.returncode, 0, r_rec.stderr)

    def test_python_sdk_parity_functions(self) -> None:
        zwirl.init(project_root=str(self.tmp), run_id="run-parity-1")
        ds = self.tmp / "data.txt"
        ds.write_text("abc", encoding="utf-8")
        art = zwirl.log_dataset(ds, split="train")
        self.assertIn("content_hash", art)
        zwirl.log({"loss": 0.25}, step=1)
        rows = zwirl.search_runs(query="run_id = run-parity-1")
        self.assertTrue(any(r["run_id"] == "run-parity-1" for r in rows))
        xgb_cb = zwirl.xgboost_callback()
        xgb_cb.after_iteration(None, 2, {"val": {"rmse": [0.12]}})
        lgb_cb = zwirl.lightgbm_callback()
        class _Env:
            iteration = 3
            evaluation_result_list = [("val", "l2", 0.08)]
        lgb_cb(_Env())
        st_path = zwirl.save_training_state({"w": [1, 2]}, epoch=3, step=3, sampler_pos=42)
        self.assertTrue(st_path.exists())
        restored = zwirl.restore_training_state({}, step=3)
        self.assertEqual(restored["sampler_pos"], 42)


if __name__ == "__main__":
    unittest.main()
