# Zwirl

Zwirl is a local first, offline first machine learning experiment versioning, crash safe checkpointing, tracking, and state reconstruction platform. Built on a C++20 storage and synchronization engine paired with a zero dependency Python SDK, Zwirl stores every training run as a content addressed save state directly inside `.zwirl/` with no required server, database daemon, or cloud account.

## Installation

```bash
pip install zwirl
```

On Windows (`win_amd64`), the wheel bundles the zero dependency Python SDK alongside the native `zwirl` and `zwirl-hub` CLI binaries. On Linux, macOS, Google Colab, and Kaggle, the Python SDK runs out of the box with zero external dependencies, and you can optionally build the native C++20 CLI from source.

## Key Features

1. **Zero Blocking Metric Logging**: `zwirl.log()` and `zwirl.session()` write 28 byte CRC32 binary segment records directly to `.zwirl/metrics/` without network round trips or database locks.
2. **Crash Safe Checkpoints and Atomic Resume**: `zwirl.save_state()` and `zwirl.resume()` perform atomic temporary file writes, validate PyTorch ZIP and Safetensors headers, capture and restore Python, NumPy, PyTorch, and CUDA RNG states, and support automatic checkpoint pruning via `keep_last`.
3. **Zero Effort Framework Autologging**: Automatic, non blocking hooks for PyTorch Lightning, Hugging Face Transformers, Keras, scikit learn, `argparse`, and random seeds via `zwirl.autolog`.
4. **Versioned Artifacts, Datasets, and Data Tables**: Content deduplicated artifacts (`name:vN`), dataset fingerprinting with `zwirl.log_dataset()`, histograms, confusion matrices, `matplotlib` figure capture, and shared media deduplication in `zwirl.Table`.
5. **Notebook and Cloud Session Resilience**: Built in IPython extension (`%load_ext zwirl`) for Jupyter, Colab, and Kaggle with session timer tracking and `.tar.gz` mirror packing and recovery across kernel resets.
6. **Distributed Training Coordination**: Rank aware `mean` and `sum` metric reduction and synchronized checkpoint barriers across DDP, FSDP, and DeepSpeed workers (`zwirl.distributed`).
7. **Reproducible State Reconstruction and CI Gates**: `zwirl reconstruct` rebuilds recorded code snapshots and verifies checkpoint and manifest hashes, while `zwirl gate` checks candidate runs against baselines across seeds.
8. **Local GPU Job Queue, Diagnostics, Alerts, and Model Registry**: Priority and dependency aware job scheduling (`submit`, `queue`, `cancel`), automatic divergence and NaN detection (`diagnose`), signed webhook/Slack/Discord/Teams/command alerts, Halton hyperparameter sweeps with Optuna support, and an audited model registry.

## Python Quick Start

```python
import zwirl

zwirl.init(run_id="baseline_1")

with zwirl.session():
    for step in range(100):
        loss = 1.0 / (step + 1)
        zwirl.log({"train/loss": loss, "val/acc": 1.0 - loss}, step=step)

zwirl.save_state(
    step=100,
    model={"weights": [1, 2, 3]},
    extra={"best_acc": 0.99},
    keep_last=3,
)

state = zwirl.resume("baseline_1")
```

### Dataset Fingerprinting and Artifacts

```python
import zwirl

zwirl.init(run_id="exp_data")
zwirl.log_dataset("data/train.csv", name="training_split", split="train")
zwirl.log_artifact("outputs/model.safetensors", name="ckpt", kind="checkpoint")
```

### Notebook Extension (Colab / Kaggle / Jupyter)

```python
%load_ext zwirl
from zwirl import notebook

notebook.session("9h")
# Periodically pack .zwirl store to Google Drive or Kaggle working storage
notebook.mirror_pack(".zwirl", "/content/drive/MyDrive/zwirl_mirror")
```

## Native CLI Quick Reference

```bash
zwirl init
zwirl run --exp baseline -- python train.py
zwirl runs
zwirl show <run_id>
zwirl compare <run_a> <run_b> --json
zwirl reconstruct <run_id> --resume
zwirl gate --metric val/acc --baseline <run_a> --candidate <run_b>
zwirl top --once
zwirl health --full --fix
zwirl share --hub http://127.0.0.1:7432 --token <token>
zwirl fetch --hub http://127.0.0.1:7432 --token <token>
zwirl pull --hub http://127.0.0.1:7432 --token <token>
```

## Storage Layout

```text
.zwirl/
  config.toml               Project identifier, owner, and active workspace
  meta.db                   Workspace snapshot DAG and tracked file metadata
  ml.db                     Runs, checkpoints, artifacts, tables, jobs, alerts, registry
  objects/<ab>/<62hex>      zstd compressed BLAKE3 content addressed blobs
  metrics/<run_id>/<k>.seg  Append only 28 byte CRC32 binary metric segments
  artifacts/blobs/<sha256>  Deduplicated artifact and dataset file blobs
  media/blobs/<hash>        Deduplicated data table media blobs
  reconstructed/<run_id>/   Restored workspaces and reconstruct_report.json
```

## Documentation and Source

* Repository: https://github.com/averoe/Zwirl
* Full Reference Documentation: https://github.com/averoe/Zwirl/blob/main/Documentation.md
* Issue Tracker: https://github.com/averoe/Zwirl/issues
* License: Apache 2.0
