import argparse
import os
import random
import tempfile
import types
import unittest
from pathlib import Path

import zwirl
from zwirl import autolog, notebook


class ZwirlMlPythonTests(unittest.TestCase):
    def test_log_save_state_and_resume(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            zwirl.init(project_root=tmp, run_id="run-test-1")
            zwirl.log({"loss": 0.42, "acc": 0.88}, step=1)
            seg = Path(tmp) / ".zwirl" / "metrics" / "run-test-1" / "loss.seg"
            self.assertTrue(seg.exists())
            self.assertEqual(seg.stat().st_size, 28)

            saved = zwirl.save_state(
                step=1,
                model={"w": [1, 2, 3]},
                optimizer={"lr": 0.001},
                extra={"best": 0.88},
            )
            self.assertIsNotNone(saved)
            restored = zwirl.resume("run-test-1")
            self.assertIsNotNone(restored)
            assert restored is not None
            self.assertEqual(restored["step"], 1)
            self.assertEqual(restored["extra"]["best"], 0.88)

    def test_table_and_artifacts(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            zwirl.init(project_root=tmp, run_id="run-test-2")
            t = zwirl.Table(["id", "image", "pred"])
            t.add(0, zwirl.Image("img0.png"), "cat")
            out = zwirl.log_table("val_preds", t, step=5)
            self.assertTrue(out.exists())

            art = zwirl.log_json({"f1": 0.91}, "eval")
            self.assertTrue(art.exists())

    def test_stage5_autolog_hooks_lightning_hf_keras_sklearn(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            zwirl.init(project_root=tmp, run_id="run-autolog")

            # 1. Mock Lightning
            pl_mod = types.ModuleType("mock_pl")

            class MockPLTrainer:
                def __init__(self) -> None:
                    self.callbacks = []
                    self.callback_metrics = {"val_loss": 0.25}
                    self.global_step = 10

            pl_mod.Trainer = MockPLTrainer  # type: ignore[attr-defined]
            self.assertTrue(autolog.hook_lightning_module(pl_mod))
            tr = pl_mod.Trainer()
            self.assertEqual(len(tr.callbacks), 1)
            tr.callbacks[0].on_train_batch_end(tr, None, None, None, 0)

            # 2. Mock Hugging Face Trainer
            hf_mod = types.ModuleType("mock_hf")

            class MockHFTrainer:
                def __init__(self) -> None:
                    self._cbs = []

                def add_callback(self, cb: object) -> None:
                    self._cbs.append(cb)

            hf_mod.Trainer = MockHFTrainer  # type: ignore[attr-defined]
            self.assertTrue(autolog.hook_huggingface_module(hf_mod))
            hf = hf_mod.Trainer()
            self.assertEqual(len(hf._cbs), 1)
            hf._cbs[0].on_log(None, types.SimpleNamespace(global_step=20), None, logs={"eval_acc": 0.93})

            # 3. Mock Keras Model
            keras_mod = types.ModuleType("mock_keras")

            class MockKerasModel:
                def fit(self, *args: object, **kwargs: object) -> object:
                    return types.SimpleNamespace(history={"loss": [0.9, 0.4]})

            keras_mod.Model = MockKerasModel  # type: ignore[attr-defined]
            self.assertTrue(autolog.hook_keras_module(keras_mod))
            keras_mod.Model().fit()

            # 4. Mock scikit-learn BaseEstimator
            sk_mod = types.ModuleType("mock_sk")

            class MockEstimator:
                def get_params(self) -> dict:
                    return {"C": 1.0}

                def fit(self, X: object, y: object) -> "MockEstimator":
                    return self

            sk_mod.BaseEstimator = MockEstimator  # type: ignore[attr-defined]
            self.assertTrue(autolog.hook_sklearn_module(sk_mod))
            sk_mod.BaseEstimator().fit([1, 2], [0, 1])

            # Verify metrics were written to .zwirl/metrics/run-autolog/
            mdir = Path(tmp) / ".zwirl" / "metrics" / "run-autolog"
            self.assertTrue((mdir / "val_loss.seg").exists())
            self.assertTrue((mdir / "eval_acc.seg").exists())
            self.assertTrue((mdir / "loss.seg").exists())
            self.assertTrue((mdir / "sklearn%2Ffit_time_s.seg").exists())

            # 5. Rank-0 check
            os.environ["RANK"] = "1"
            self.assertFalse(autolog.is_rank_zero())
            os.environ["RANK"] = "0"
            self.assertTrue(autolog.is_rank_zero())
            os.environ.pop("RANK", None)

    def test_stage5_seeds_and_argparse_and_off_switch(self) -> None:
        os.environ["ZWIRL_AUTOLOG"] = "0"
        self.assertEqual(autolog.enabled_hooks(), [])
        os.environ.pop("ZWIRL_AUTOLOG", None)

        with tempfile.TemporaryDirectory() as tmp:
            zwirl.init(project_root=tmp, run_id="run-seeds")
            hooks = autolog.install_safe_hooks()
            self.assertTrue(hooks.get("seeds"))
            self.assertTrue(hooks.get("argparse"))

            random.seed(1234)
            self.assertTrue(any(s["seed"] == 1234 for s in autolog.recorded_seeds()))

            parser = argparse.ArgumentParser()
            parser.add_argument("--lr", type=float, default=0.01)
            ns = parser.parse_args(["--lr", "0.005"])
            self.assertEqual(ns.lr, 0.005)
            self.assertEqual(autolog.recorded_args().get("lr"), 0.005)

    def test_stage6_notebook_session_mirror_and_resume(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            zdir = zwirl.init(project_root=tmp, run_id="run-nb")
            zwirl.log({"loss": 0.1}, step=1)

            sess = notebook.SessionTracker("nb-test")
            sess.record_cell("x = 1", exec_count=1)
            sess.record_cell("y = x + 1", exec_count=2)
            self.assertFalse(sess.out_of_order_flagged)
            sess.record_cell("x = 99", exec_count=1)  # Out-of-order re-run
            self.assertTrue(sess.out_of_order_flagged)
            self.assertTrue(sess.code_hash().startswith("b3:"))

            sess.set_limit("1h")
            self.assertFalse(sess.should_stop(margin_seconds=60.0))

            mirror_dir = Path(tmp) / "drive_mirror"
            pack = notebook.mirror_pack(zdir, mirror_dir, seq=1)
            self.assertTrue(pack.exists())
            self.assertTrue((mirror_dir / "manifest.json").exists())
            self.assertTrue((mirror_dir / "lease.json").exists())

            # Restore into a fresh .zwirl directory (simulating killed Colab/Kaggle session)
            restored_zdir = Path(tmp) / "new_session" / ".zwirl"
            self.assertTrue(notebook.resume_latest(mirror_dir, restored_zdir))
            self.assertTrue((restored_zdir / "metrics" / "run-nb" / "loss.seg").exists())

    def test_stage8_artifacts_figures_histograms_and_confusion_matrix(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            zwirl.init(project_root=tmp, run_id="run-art")
            ds_dir = Path(tmp) / "ds"
            ds_dir.mkdir()
            (ds_dir / "train.csv").write_text("x,y\n1,2\n", encoding="utf-8")

            r1 = zwirl.log_artifact(ds_dir, name="toy-ds", kind="dataset")
            self.assertEqual(r1["version"], 1)
            self.assertFalse(r1["deduplicated"])

            r1_dup = zwirl.log_artifact(ds_dir, name="toy-ds", kind="dataset")
            self.assertEqual(r1_dup["version"], 1)
            self.assertTrue(r1_dup["deduplicated"])

            (ds_dir / "train.csv").write_text("x,y\n1,2\n3,4\n", encoding="utf-8")
            r2 = zwirl.log_artifact(ds_dir, name="toy-ds", kind="dataset")
            self.assertEqual(r2["version"], 2)

            used = zwirl.use_artifact("toy-ds:v1")
            self.assertEqual(used["version"], 1)

            fig_path = Path(tmp) / "curve.png"
            fig_path.write_bytes(b"\x89PNG\r\n\x1a\nfake")
            fig_res = zwirl.log_figure(fig_path, "loss_curve", step=5)
            self.assertEqual(fig_res["name"], "fig/loss_curve")

            zwirl.log_histogram("grad_norm", [0.1, 0.2, 0.4, 0.9], bins=4, step=5)
            zwirl.log_confusion_matrix("eval_cm", ["neg", "pos"], [[10, 1], [2, 12]], step=5)

    def test_stage11_shared_image_dedup_and_join(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            zdir = zwirl.init(project_root=tmp, run_id="run-dt")
            shared_img = zwirl.Image(b"SHARED_PNG_BYTES")
            tbl = zwirl.Table(["sample_id", "img"])
            for i in range(5000):
                tbl.add(f"s-{i}", shared_img)
            zwirl.log_table("preds", tbl, step=0)
            blobs = list((zdir / "media" / "blobs").iterdir())
            self.assertEqual(len(blobs), 1)

            gt = zwirl.Table(["sample_id", "label"])
            gt.add("s-42", "cat")
            joined = zwirl.join_tables(tbl, gt, on="sample_id")
            self.assertEqual(len(joined.rows), 1)
            self.assertEqual(joined.rows[0][2], "cat")

    def test_stage16_optuna_callback(self) -> None:
        from zwirl.optuna_cb import ZwirlOptunaCallback

        with tempfile.TemporaryDirectory() as tmp:
            zdir = zwirl.init(project_root=tmp, run_id="run-optuna")

            class _FakeTrial:
                number = 3
                value = 0.125
                params = {"lr": 0.001, "batch_size": 32}
                state = "COMPLETE"

            cb = ZwirlOptunaCallback(metric_name="val_loss")
            cb(None, _FakeTrial())
            self.assertTrue((zdir / "metrics" / "run-optuna" / "val_loss.seg").exists())
            self.assertTrue((zdir / "artifacts" / "run-optuna" / "optuna_trial_3.json").exists())

    def test_distributed_rank_reduction_and_checkpoint_barrier(self) -> None:
        from zwirl.distributed import DistributedCoordinator

        with tempfile.TemporaryDirectory() as tmp:
            zdir = zwirl.init(project_root=tmp, run_id="run-ddp")
            r0 = DistributedCoordinator("run-ddp", rank=0, world_size=2, zwirl_dir=zdir)
            r1 = DistributedCoordinator("run-ddp", rank=1, world_size=2, zwirl_dir=zdir)

            res0 = r0.log_reduced({"loss": 0.9}, step=1, reduce="mean")
            self.assertFalse(res0["loss"][0])
            res1 = r1.log_reduced({"loss": 0.3}, step=1, reduce="mean")
            self.assertTrue(res1["loss"][0])
            self.assertAlmostEqual(res1["loss"][1], 0.6, places=6)

            b0 = r0.checkpoint_barrier(step=1, digest="b3:r0")
            self.assertFalse(b0["released"])
            b1 = r1.checkpoint_barrier(step=1, digest="b3:r1")
            self.assertTrue(b1["released"])
            self.assertTrue(str(b1["coherent_digest"]).startswith("b3:"))

    def test_cli_shim_finds_bundled_binary(self) -> None:
        from zwirl import _cli

        with tempfile.TemporaryDirectory() as tmp:
            fake_pkg = Path(tmp) / "zwirl"
            bin_dir = fake_pkg / "bin"
            bin_dir.mkdir(parents=True)
            exe_name = "zwirl.exe" if os.name == "nt" else "zwirl"
            (bin_dir / exe_name).write_text("stub", encoding="utf-8")

            orig_file = _cli.__file__
            try:
                _cli.__file__ = str(fake_pkg / "_cli.py")
                found = _cli._find_binary("zwirl")
                self.assertIsNotNone(found)
                self.assertEqual(found.name, exe_name)
            finally:
                _cli.__file__ = orig_file


if __name__ == "__main__":
    unittest.main()
