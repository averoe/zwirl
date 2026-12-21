# Zwirl

Zwirl is a local first, offline first machine learning experiment versioning, checkpointing, tracking, and reconstruction platform written in C++20 with a zero dependency Python package.

A training run in Zwirl is a content addressed save state containing the code snapshot, dependency manifests, hardware telemetry, append only metric segments, validated checkpoints, logs, and artifacts stored under `.zwirl/` with no required server or account.

For full technical specifications, schemas, API references, and expected outcomes, see [Documentation.md](Documentation.md).

---

## Key Features

1. **Zero Effort Run Capture (`zwirl run`)**: Captures uncommitted code, dependencies, hardware metadata, stdout/stderr logs, and seals each completed run. See [Run Lifecycle](Documentation.md#run-lifecycle-checkpoints-and-diagnostics).
2. **Crash Safe Metric Segments (`MetricStore`)**: Append only 28 byte CRC32 binary segment files with min/max downsampling and torn tail recovery. See [Metric Segments](Documentation.md#crash-safe-metric-segments-metricstore).
3. **Checkpoint Validation and Atomic Resume**: Validates `.safetensors` headers and PyTorch ZIP archives before registration, with atomic `zwirl.save_state()` and `zwirl.resume()` in Python. See [Checkpoint Validation](Documentation.md#checkpoint-validation-checkpointvalidator).
4. **Save, Load, and Per User DAG Forking**: Branch, restore, and inspect experiment states independently using `zwirl save`, `zwirl load`, `zwirl start`, `zwirl switch`, and `zwirl graph`. See [State Reconstruction](Documentation.md#state-reconstruction-and-workspaces).
5. **Results Table, Seed Statistics, and Reports**: Combines recorded metrics with manual annotations, computed expressions, external baselines, CSV imports, 95% confidence intervals, and HTML/CSV/Markdown/LaTeX exports. See [Results Table](Documentation.md#results-table-seed-statistics-and-reports).
6. **Versioned Artifacts, Figures, and Data Tables**: Content deduplicated artifact manifests (`name:vN`, `latest`), input/output lineage, histograms, confusion matrices, and shared media data tables. See [Artifacts and Data Tables](Documentation.md#artifacts-figures-histograms-and-data-tables).
7. **State Reconstruction (`zwirl reconstruct`)**: Inspect (`--view`) or rebuild (`--resume`) any `run_id`, `run_id@step`, or snapshot hash with reproducibility ratings (`Exact setup`, `Equivalent setup`, `Degraded`, `Unverifiable`). See [Reproducibility Ratings](Documentation.md#state-reconstruction-and-reproducibility-ratings).
8. **Local GPU and Resource Job Queue**: Priority + FIFO scheduling with GPU slot allocation, job dependencies (`--after`), recurring schedules (`--every`), and automatic retry on preemption or OOM. See [Job Queue](Documentation.md#local-gpu-and-resource-job-queue).
9. **Alerts and Configurable Diagnostics**: Detects NaN/Inf, loss divergence, gradient explosion, and plateaus, dispatching redacted, HMAC signed alerts across Webhook, Slack, Discord, Teams, SMTP, Desktop, and Command sinks. See [Alerts](Documentation.md#alerts-and-secret-redaction).
10. **Model Registry and CI Regression Gate**: Immutable model versions, stages, aliases, separation of duties + RBAC approvals, hash chained audit logs, and seed aware CI gates (`text`, `json`, `md`, `junit`). See [Model Registry](Documentation.md#model-registry-rbac-and-audit-chain) and [CI Regression Gate](Documentation.md#ci-regression-gate).
11. **Sweeps, Importers, and Health Bundles**: Deterministic hyperparameter sweeps with median pruning (`ZwirlOptunaCallback`), idempotent importers (MLflow, DVC, TensorBoard, W&B, CSV), and deep health checks with redacted support bundles. See [Importers](Documentation.md#importers) and [Health Check](Documentation.md#health-check-and-redacted-support-bundle).
12. **Terminal Live Dashboard, Telemetry, and Distributed Coordination**: Live SSH dashboard (`zwirl top`, `zwirl watch --tui`), background CPU/RAM/GPU/VRAM/disk telemetry with near OOM and data loader bottleneck detection, and rank aware DDP/FSDP/DeepSpeed coordination. See [Live Dashboard and Telemetry](Documentation.md#terminal-live-dashboard-and-hardware-telemetry) and [Distributed Training](Documentation.md#distributed-training-coordination).
13. **Python and Notebook SDK**: Pure Python `zwirl` package with bundled native CLI binaries (`zwirl`, `zwirl-hub`) and `%load_ext zwirl` for Jupyter, Colab, Kaggle, Lightning, SageMaker, and Paperspace. See [Python SDK](Documentation.md#python-sdk-reference) and [Notebook Support](Documentation.md#notebook-support-jupyter-colab-kaggle).

---

## Quick Start

### Building and Testing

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

For Python test commands, see [Installation and Building](Documentation.md#installation-and-building).

### Essential Commands

```bash
zwirl init --owner alice
zwirl run --exp baseline -- python train.py
zwirl runs --exp baseline
zwirl show <run_id>
zwirl compare <run_a> <run_b>
zwirl top --once --ascii
zwirl reconstruct <run_id>@500 --resume
zwirl report --format html -o report.html
zwirl submit "python train.py" --gpus 1 --priority 10
zwirl gate --metric val_acc --baseline <run_a> --tolerance 0.005 --format junit
zwirl import --from mlflow ./mlruns --dry-run
zwirl health --fix --full --report support_bundle.json
```

See [CLI Reference and Expected Outcomes](Documentation.md#cli-reference-and-expected-outcomes) for all subcommands, flags, and expected outputs.

---

## License

Zwirl is licensed under the [Apache License, Version 2.0](LICENSE).
