# Zwirl

Zwirl is a local first, offline first machine learning experiment versioning, crash safe checkpointing, tracking, and state reconstruction platform. Written in C++20 with a zero dependency Python package, Zwirl treats every training run as a content addressed save state stored directly on disk under `.zwirl/` with no required server, database daemon, or cloud account.

For full binary specifications, SQLite schemas, IPC wire protocols, and expected outcomes for every command, see [Documentation.md](Documentation.md).

---

## Why Zwirl

Most experiment trackers store parameters and metrics on a remote server while leaving code, checkpoints, and environment state fragmented across Git commits, local folders, and shell scripts. When a run crashes, gets preempted, or needs to be reproduced months later, reconstructing the exact training state is often impossible.

Zwirl solves this by uniting code snapshots, dependency manifests, hardware telemetry, append only metric segments, validated checkpoints, data tables, and artifact lineage inside one deterministic local store:

1. **Zero Blocking Overhead**: Training scripts never wait on network requests or synchronous database locks. Metrics append to fixed 28 byte CRC32 binary segment files or stream over a local Named Pipe / Unix socket.
2. **Crash Safe by Design**: Torn metric segment tails and interrupted checkpoint writes are detected automatically and recovered without losing previously committed points.
3. **Immutable Provenance**: Recorded parameters and metrics cannot be silently overwritten. Manual annotations, computed columns, external baselines, and CSV imports carry explicit provenance labels and full edit history.
4. **Verified Reproducibility**: Instead of assuming a run can be reproduced, `zwirl reconstruct` checks code, environment, data, and checkpoint integrity and assigns an explicit rating (`Exact setup`, `Equivalent setup`, `Degraded`, or `Unverifiable`).
5. **Works Everywhere**: Runs natively on Windows, Linux, and macOS terminals, over SSH, and inside Jupyter, Google Colab, Kaggle, Lightning Studio, SageMaker, and Paperspace via `pip install zwirl`.

---

## Architecture and Storage Overview

Zwirl combines a high throughput C++20 engine (`zwirl`, `zwirl-hub`) with a pure Python SDK (`sdk/python/zwirl`) that shares the exact same on disk formats.

```text
.zwirl/
  config.toml               Project identifier, owner, and active workspace
  meta.db                   Workspace snapshot DAG and tracked file metadata (SQLite WAL)
  ml.db                     Runs, checkpoints, artifacts, tables, jobs, alerts, registry, sweeps, imports
  objects/<ab>/<62hex>      zstd compressed BLAKE3 content addressed blobs
  metrics/<run_id>/<k>.seg  Append only 28 byte CRC32 binary metric segments
  artifacts/blobs/<sha256>  Deduplicated artifact file blobs
  media/blobs/<hash>        Deduplicated data table media blobs
  reconstructed/<run_id>/   Isolated workspaces and reconstruct_report.json
```

See [Core Architecture and Storage Layout](Documentation.md#core-architecture-and-storage-layout) and [Binary Formats, Schemas, and IPC Protocol](Documentation.md#binary-formats-schemas-and-ipc-protocol) for full details.

---

## Key Capabilities

1. **Zero Effort Run Capture (`zwirl run`)**: Automatically snapshots uncommitted code, captures installed dependencies and hardware metadata, streams stdout and stderr logs, and seals each completed run. See [Run Lifecycle, Checkpoints, and Diagnostics](Documentation.md#run-lifecycle-checkpoints-and-diagnostics).
2. **Crash Safe Metric Segments (`MetricStore`)**: Writes 28 byte little endian CRC32 records with min/max bucket downsampling and automatic torn tail repair. See [Metric Segment Record](Documentation.md#metric-segment-record-seg).
3. **Checkpoint Validation and Atomic Resume**: Validates `.safetensors` JSON headers and PyTorch `.pt` / `.pth` / `.ckpt` ZIP End of Central Directory records before registration. Python `zwirl.save_state()` and `zwirl.resume()` use atomic `temp -> flush -> rename` writes. See [Checkpoint Validation](Documentation.md#checkpoint-validation-checkpointvalidator).
4. **Save, Load, and Per User DAG Forking**: Branch, restore, and inspect experiment states independently using `zwirl save`, `zwirl load`, `zwirl start`, `zwirl switch`, and `zwirl graph`. See [Reconstruction and DAG Workspaces](Documentation.md#reconstruction-and-dag-workspaces).
5. **Results Table, Seed Statistics, and Reports**: Combines recorded runs with manual annotations, computed arithmetic columns, external baselines, and CSV imports. Computes seed group mean, standard deviation, and 95% confidence intervals (flagging `n < 5`), and exports to HTML, CSV, Markdown, and LaTeX. See [Results Table, Seed Statistics, and Reports](Documentation.md#results-table-seed-statistics-and-reports).
6. **Versioned Artifacts, Figures, and Data Tables**: Stores content deduplicated artifact manifests (`name:vN`, `latest`), tracks input/output lineage, logs histograms and confusion matrices, wraps `matplotlib` `savefig`, and deduplicates shared images across thousands of table rows. See [Artifacts, Figures, Histograms, and Data Tables](Documentation.md#artifacts-figures-histograms-and-data-tables).
7. **State Reconstruction (`zwirl reconstruct`)**: Inspects (`--view`) or rebuilds (`--resume`) any `run_id`, `run_id@step`, or snapshot hash into an isolated workspace with a `reconstruct_report.json` reproducibility report. See [State Reconstruction and Reproducibility Ratings](Documentation.md#state-reconstruction-and-reproducibility-ratings).
8. **Local GPU and Resource Job Queue**: Priority + FIFO scheduler with `CUDA_VISIBLE_DEVICES` GPU slot allocation, CPU/RAM limits, job dependencies (`--after`), recurring intervals (`--every`), and automatic retry on preemption or OOM without retrying fast deterministic script errors. See [Local GPU and Resource Job Queue](Documentation.md#local-gpu-and-resource-job-queue).
9. **Configurable Diagnostics and Alerts**: Detects NaN/Inf metrics, loss divergence, gradient explosion, plateaus, dropped metrics, and missing checkpoints. Evaluates alert rules with cooldowns, HMAC payload signing, secret redaction, and offline retry across Webhook, Slack, Discord, Teams, SMTP, Desktop, and Command sinks. See [Alerts and Secret Redaction](Documentation.md#alerts-and-secret-redaction).
10. **Model Registry and CI Regression Gate**: Manages immutable model versions, stages (`staging`, `production`, `archived`), aliases, model cards, separation of duties + RBAC approvals, hash chained audit logs, and seed aware CI regression gates (`text`, `json`, `md`, `junit`). See [Model Registry, RBAC, and Audit Chain](Documentation.md#model-registry-rbac-and-audit-chain) and [CI Regression Gate](Documentation.md#ci-regression-gate).
11. **Hyperparameter Sweeps and Importers**: Deterministic Halton sweeps with median pruning and `ZwirlOptunaCallback`, plus idempotent `--dry-run` importers for MLflow, DVC, TensorBoard (`tfevents`), Weights & Biases, and CSV. See [Hyperparameter Sweeps and Optuna](Documentation.md#hyperparameter-sweeps-and-optuna) and [Importers](Documentation.md#importers).
12. **Terminal Live Dashboard and Hardware Telemetry**: SSH friendly live dashboard (`zwirl top`, `zwirl watch --tui`) with Unicode/ASCII sparklines, queue status, active alerts, and background CPU/RAM/GPU/VRAM/disk sampling that flags near OOM and data loader bottlenecks. See [Terminal Live Dashboard and Hardware Telemetry](Documentation.md#terminal-live-dashboard-and-hardware-telemetry).
13. **Distributed Training Coordination**: Rank aware `mean` and `sum` metric reduction across `RANK=0..N` and synchronized checkpoint barriers for DDP, FSDP, and DeepSpeed runs. See [Distributed Training Coordination](Documentation.md#distributed-training-coordination).
14. **Notebook Integration (`%load_ext zwirl`)**: Platform and quota detection, secure secret lookup, cell execution order tracking, and `.tar.gz` mirror packing/resume for Colab and Kaggle session resets. See [Notebook Support](Documentation.md#notebook-support-jupyter-colab-kaggle).

---

## Installation

### Python Package (Recommended)

```bash
pip install zwirl
```

On Windows, the `zwirl` wheel bundles both the zero dependency Python SDK and the native `zwirl.exe` and `zwirl-hub.exe` binaries so the CLI works immediately in your IDE or terminal. On Linux, macOS, Colab, and Kaggle, the Python SDK runs with zero external dependencies.

### Building C++20 Engine and CLI from Source

Prerequisites: CMake 3.24+, Ninja, vcpkg, and a C++20 compiler (GCC 13+, Clang 16+, or MSVC 2022).

```powershell
# Windows (WinLibs MinGW)
. .\scripts\dev-env.ps1
cmake --preset mingw
cmake --build --preset mingw
ctest --preset mingw --output-on-failure
```

```bash
# Linux / macOS / MSVC
cmake --preset default
cmake --build --preset default
ctest --preset default --output-on-failure
```

```bash
# Python SDK unit tests
cd sdk/python
python -m unittest discover -s tests -v
```

See [Installation and Building](Documentation.md#installation-and-building) for compiler flags and test details.

---

## Quick Start Walkthrough

### 1. Initialize and Run an Experiment from the CLI

```bash
zwirl init --owner alice
zwirl run --exp baseline -- python train.py
zwirl runs --exp baseline
zwirl show <run_id>
```

### 2. Track Metrics, Checkpoints, Artifacts, and Tables in Python

```python
import zwirl
from zwirl.distributed import DistributedCoordinator

zwirl.init(run_id="resnet-seed-1")

# Pooled segment handles for high throughput metric logging
with zwirl.session():
    for step in range(1, 101):
        zwirl.log({"loss": 1.0 / step, "val_acc": 0.5 + 0.004 * step}, step=step)

# Atomic crash safe state save and resume (with optional checkpoint pruning)
zwirl.save_state(step=100, model={"epoch": 10}, extra={"lr": 1e-3}, keep_last=3)
state = zwirl.resume()

# Dataset fingerprinting and content deduplicated artifacts
zwirl.log_dataset("data/train.csv", name="train_split", split="train")
zwirl.log_artifact("checkpoints/model.safetensors", name="resnet_weights", kind="model")
img = zwirl.Image("samples/pred_0.png")
tbl = zwirl.Table(["sample_id", "prediction", "image"])
tbl.add("id-0", "cat", img)
zwirl.log_table("eval_samples", tbl, step=100)

# Optional distributed rank reduction and checkpoint barrier
dist = DistributedCoordinator("resnet-seed-1")
dist.log_reduced({"loss": 0.12}, step=100, reduce="mean")
dist.checkpoint_barrier(step=100, digest="b3:rank_ckpt")
```

### 3. Notebook Usage (Jupyter, Google Colab, Kaggle)

```python
%load_ext zwirl
import zwirl
from zwirl.notebook import SessionTracker, mirror_pack, resume_latest

zwirl.init(run_id="colab-run-1")
tracker = SessionTracker("colab-session")
tracker.record_cell("train_one_epoch()", exec_count=1)

# Save .zwirl/ snapshot to persistent Drive or Kaggle output before timeout
mirror_pack(".zwirl", "/content/drive/MyDrive/zwirl_mirror", seq=1)
```

See [Python SDK Reference](Documentation.md#python-sdk-reference) and [Notebook Support](Documentation.md#notebook-support-jupyter-colab-kaggle) for the full API.

---

## Essential CLI Commands

| Workflow | Command | Description |
| --- | --- | --- |
| Project | `zwirl init --owner alice` | Initialize `.zwirl/` store in current directory |
| Live Dashboard | `zwirl top [--once] [--ascii]` | Open terminal dashboard with sparklines, GPU, queue, alerts |
| Background Agent | `zwirl watch [--tui] [--sample-ms 2000]` | Watch files, serve IPC, and sample hardware telemetry |
| Run & Inspect | `zwirl run --exp baseline -- python train.py` | Execute command with preflight snapshot and final seal |
| Compare | `zwirl compare <run_a> <run_b> [--json]` | Compare shared metric series and deltas |
| Reconstruct | `zwirl reconstruct <run_id>@500 --resume` | Rebuild state at step and write reproducibility report |
| Table & Reports | `zwirl report --format html --group-by seed -o report.html` | Export HTML, CSV, Markdown, or LaTeX experiment report with seed stats |
| Job Queue | `zwirl submit --gpus 1 --priority 10 -- python train.py` | Submit job to local GPU/CPU/RAM queue (`zwirl queue --run-next`) |
| Diagnostics | `zwirl diagnose <run_id>` | Detect NaN/Inf, divergence, plateaus, and trigger alerts |
| Model Registry | `zwirl model-register clf --run <id> --artifact clf:v1` | Register immutable model version (`model-promote`, `model-approve`, `audit-verify`) |
| CI Gate | `zwirl gate --metric val_acc --baseline <id> --format junit` | Fail CI if candidate regresses beyond tolerance |
| Sweeps | `zwirl sweep-create sw1 --metric loss --direction min` | Create/resume sweep (`sweep-next`, `sweep-report`, `sweep-best`) |
| Sync & Hub | `zwirl share`, `zwirl fetch`, `zwirl pull` | Push, fetch, and merge workspace snapshots with a local or HTTP hub |
| Importers | `zwirl import --from mlflow ./mlruns --dry-run` | Idempotently import MLflow, DVC, TensorBoard, W&B, or CSV |
| Health & GC | `zwirl health --fix --full --report bundle.json`, `zwirl gc` | Repair torn segments, verify objects/audit chain, and collect garbage |

See [CLI Reference and Expected Outcomes](Documentation.md#cli-reference-and-expected-outcomes) for all flags, exit codes, and expected outputs.

---

## License

Zwirl is licensed under the [Apache License, Version 2.0](LICENSE).
