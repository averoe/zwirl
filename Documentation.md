# Zwirl Documentation

Technical reference, storage schemas, wire protocols, CLI specifications, SDK APIs, and expected outcomes for Zwirl.

## Table of Contents

1. [Core Architecture and Storage Layout](#core-architecture-and-storage-layout)
2. [Binary Formats, Schemas, and IPC Protocol](#binary-formats-schemas-and-ipc-protocol)
3. [Installation and Building](#installation-and-building)
4. [CLI Reference and Expected Outcomes](#cli-reference-and-expected-outcomes)
5. [Run Lifecycle, Checkpoints, and Diagnostics](#run-lifecycle-checkpoints-and-diagnostics)
6. [Results Table, Seed Statistics, and Reports](#results-table-seed-statistics-and-reports)
7. [Artifacts, Figures, Histograms, and Data Tables](#artifacts-figures-histograms-and-data-tables)
8. [State Reconstruction and Reproducibility Ratings](#state-reconstruction-and-reproducibility-ratings)
9. [Local GPU and Resource Job Queue](#local-gpu-and-resource-job-queue)
10. [Alerts and Secret Redaction](#alerts-and-secret-redaction)
11. [Model Registry, RBAC, and Audit Chain](#model-registry-rbac-and-audit-chain)
12. [CI Regression Gate](#ci-regression-gate)
13. [Hyperparameter Sweeps and Optuna](#hyperparameter-sweeps-and-optuna)
14. [Importers](#importers)
15. [Health Check and Redacted Support Bundle](#health-check-and-redacted-support-bundle)
16. [Terminal Live Dashboard and Hardware Telemetry](#terminal-live-dashboard-and-hardware-telemetry)
17. [Distributed Training Coordination](#distributed-training-coordination)
18. [Python SDK Reference](#python-sdk-reference)
19. [Notebook Support (Jupyter, Colab, Kaggle)](#notebook-support-jupyter-colab-kaggle)
20. [Scale Benchmarks and Release Packaging](#scale-benchmarks-and-release-packaging)

---

## Core Architecture and Storage Layout

### C++20 Modules (`src/`)

| Module | Library / Binary | Responsibility |
| --- | --- | --- |
| `src/core` | `zwirl_core` | UUIDv7 IDs, BLAKE3 (`b3:...`) hashing, `TreeObject`, `SnapshotRecord`, `StateMetadata` |
| `src/store` | `zwirl_store` | zstd compressed `ObjectStore`, SQLite WAL `MetaDb`, `FastCdcChunker`, garbage collection |
| `src/capture` | `zwirl_capture` | `efsw` file watcher, `.zwirlignore`, `SecretScanner`, `HookRunner` |
| `src/merge` | `zwirl_merge` | Three way tree, line, and `tree-sitter` structural merge for workspace sync |
| `src/agent` | `zwirl_agent` | `WorkspaceAgent`, `IpcServer` / `IpcClient` (Windows Named Pipe / POSIX Unix socket) |
| `src/sync` | `zwirl_sync` | `LocalHub`, `HttpSyncHub`, `SyncEngine` |
| `src/security` | `zwirl_security` | RBAC policy engine, 72h offline leases, hash chained audit logs |
| `src/hub` | `zwirl_hub_lib`, `zwirl-hub` | Standalone HTTP/1.1 sync server with persistent SQLite WAL storage and CORS |
| `src/ml` | `zwirl_ml` | `RunManager`, `MetricStore`, `CheckpointValidator`, `ResultsTable`, `ArtifactStore`, `ReconstructEngine`, `JobQueue`, `DataTableStore`, `AlertManager`, `DiagnosticsEngine`, `ModelRegistry`, `RegressionGate`, `SweepController`, `ImporterEngine`, `HealthChecker`, `DistributedCoordinator`, `HardwareTelemetrySampler`, `TerminalDashboard` |
| `src/cli` | `zwirl` | Command line interface |

### On Disk Store (`.zwirl/`)

```text
.zwirl/
  config.toml               Project ID, owner, active workspace
  meta.db                   Workspace snapshot DAG and file metadata (SQLite WAL)
  ml.db                     Runs, checkpoints, artifacts, tables, jobs, alerts, registry, sweeps, imports, distributed state (SQLite WAL)
  objects/<ab>/<62hex>      zstd compressed BLAKE3 content addressed blobs
  metrics/<run_id>/<k>.seg  Append only 28 byte CRC32 binary metric segments
  artifacts/blobs/<sha256>  Deduplicated artifact file blobs
  media/blobs/<hash>        Deduplicated data table media blobs
  tables/<run_id>/<n>.jsonl Python Table logs
  runs/<run_id>/output.log  Captured stdout/stderr logs
  reconstructed/<run_id>/   Isolated workspaces and `reconstruct_report.json`
```

---

## Binary Formats, Schemas, and IPC Protocol

### Metric Segment Record (`.seg`)

Fixed 28 byte little endian record per metric point:

| Offset | Size | Type | Field |
| --- | --- | --- | --- |
| 0 | 8 | `int64` | `step` |
| 8 | 8 | `int64` | `timestamp_ms` |
| 16 | 8 | `float64` | `value` |
| 24 | 4 | `uint32` | `crc32` (IEEE 802.3 over bytes 0..23) |

Behavior:
* Writes only append 28 byte frames.
* Reads stop at the first record whose CRC32 fails or whose trailing bytes are `< 28` (torn tail).
* `repair_series` truncates the file to the last valid 28 byte boundary and returns truncated byte count.

### SQLite Tables in `.zwirl/ml.db`

* `ml_runs`, `ml_checkpoints`: run lifecycle, code snapshot hash, final seal hash, params/env/hardware/git JSON, stdout/stderr hashes, exit code, checkpoint paths and BLAKE3 hashes.
* `ml_table_cells`, `ml_table_edits`, `ml_external_rows`: manual/imported cell overrides, full edit audit trail (`old_value`, `new_value`, `source`, `note`, `edited_at_ms`), external baseline rows.
* `ml_artifacts`, `ml_lineage`, `ml_histograms`, `ml_confusion_matrices`: versioned artifact manifests, `input`/`output` run lineage edges, histogram bin edges/counts, confusion matrices.
* `ml_data_tables`, `ml_data_table_rows`: step versioned data table columns, row values JSON, and media digest references.
* `ml_jobs`: job queue state (`queued`, `running`, `succeeded`, `failed`, `cancelled`), priority, resource requirements, `after_job_id`, `every_sec`, `retry_count`.
* `ml_alert_rules`, `ml_alert_queue`: alert conditions, cooldowns, HMAC signatures, retry backoff queue.
* `ml_diagnostics`: stored run diagnostic findings (`severity`, `code`, `message`, `suggestion`).
* `ml_model_versions`, `ml_model_aliases`, `ml_promotion_requests`, `ml_registry_audit`: immutable model versions, aliases, promotion workflow, hash chained audit log.
* `ml_sweeps`, `ml_sweep_trials`, `ml_sweep_intermediates`: sweep definitions, deterministic trial parameters, intermediate values for median pruning.
* `ml_imports`: idempotency map `(source_kind, source_run_id) -> zwirl_run_id`.
* `ml_dist_metrics`, `ml_dist_barriers`: rank metric values and checkpoint barrier arrivals.

### Agent IPC Protocol (`zwirl watch`)

Transport: Windows Named Pipe `\\.\pipe\zwirl-<blake2b_16>` or POSIX Unix socket `/tmp/zwirl-<blake2b_16>.sock`, newline delimited JSON.

| Method | Required Params | Response |
| --- | --- | --- |
| `ml.log_metric` | `run_id`, `points: [{key, step, timestamp_ms, value}]` | `{"ok": true, "appended": N}` |
| `ml.set_params` | `run_id`, `params` (JSON object) | `{"ok": true}` |
| `ml.register_checkpoint` | `run_id`, `step`, `path`, `metric_value` | `{"ok": true, "checkpoint_id": "..."}` |

---

## Installation and Building

### C++20 Engine and CLI

Requirements: CMake 3.24+, Ninja, vcpkg, C++20 compiler (GCC 13+, Clang 16+, or MSVC 2022). Compiler flags enforce `-Wall -Wextra -Wpedantic -Werror -Wconversion -Wsign-conversion` (GCC/Clang) or `/W4 /WX` (MSVC).

Windows (WinLibs MinGW):

```powershell
. .\scripts\dev-env.ps1
cmake --preset mingw
cmake --build --preset mingw
ctest --preset mingw --output-on-failure
```

Linux / macOS / MSVC:

```bash
cmake --preset default
cmake --build --preset default
ctest --preset default --output-on-failure
```

Expected outcome: produces `zwirl` (`zwirl.exe`), `zwirl-hub` (`zwirl-hub.exe`), and `zwirl_tests` (`zwirl_tests.exe`); `ctest` passes 53/53 test suites.

### Python SDK (`sdk/python`)

```bash
cd sdk/python
python -m unittest discover -s tests -v
```

Expected outcome: 0 external dependencies required; 10/10 unit tests pass.

---

## CLI Reference and Expected Outcomes

Global options: `--json` (machine readable JSON output), `-C, --path <dir>` (project root, default `.`), `--hub <path_or_url>`, `--token <bearer>`.

### Project, Agent, and Live Dashboard

| Command | Flags / Args | Expected Outcome & Exit Code |
| --- | --- | --- |
| `zwirl init` | `--owner <name>` | Initializes `.zwirl/meta.db` and `.zwirl/ml.db`, scans initial files, prints project UUIDv7. Exit `0`. |
| `zwirl status` | | Prints project ID, active workspace, tracked file count, and recent run count. Exit `0`. |
| `zwirl watch` | `--tui`, `--sample-ms <int>` (default `2000`) | Runs file watcher, IPC server, and background `HardwareTelemetrySampler`; with `--tui`, renders live dashboard. Exit `0` on `SIGINT`/`SIGTERM`. |
| `zwirl top` | `--run <id>`, `--once`, `--ascii`, `--refresh <ms>` | Renders live ANSI/ASCII dashboard with sparklines, hardware stats, queue, and alerts. `--once` prints 1 frame and exits `0`. |

### Runs, Comparison, and Diagnostics

| Command | Flags / Args | Expected Outcome & Exit Code |
| --- | --- | --- |
| `zwirl run` | `--exp <name>`, `--name <run>`, `<command...>` | Creates preflight code snapshot + env/hardware record, runs child command, captures stdout/stderr, writes `final_seal`, returns child exit code. |
| `zwirl runs` (alias `table`) | `--exp <name>`, `-n, --limit <int>` | Lists runs ordered by `started_at_ms DESC`. Exit `0`. |
| `zwirl show` | `<run_id>` | Prints run status, command, snapshot/seal hashes, metric series (`last`, `min`, `max`, `n`), and diagnostics. Exit `0` (or `1` if missing). |
| `zwirl compare` | `<run_a> <run_b>` | Prints shared metric series last values and `b - a` deltas. Exit `0` (or `1` if run missing). |
| `zwirl diagnose` | `<run_id>`, `--divergence <float>` (default `5.0`) | Evaluates diagnostic rules, stores findings in `ml_diagnostics`, triggers matching alerts, prints findings. Exit `0`. |

### Results Table and Reports

| Command | Flags / Args | Expected Outcome & Exit Code |
| --- | --- | --- |
| `zwirl table-set` | `<run_id> <col> <val>`, `--note <text>` | Writes `manual` cell and appends edit history. Fails with exit `1` if `<col>` is a reserved `recorded` column (`run_id`, `status`, `params.*`, `metrics.*`). |
| `zwirl table-import` | `<file.csv>` | Merges non reserved columns by `run_id` with source `imported`; never overwrites `recorded` values. Prints imported cell count. Exit `0`. |
| `zwirl report` | `--format html\|csv\|md\|latex`, `-o <file>`, `--query <expr>`, `--sort <col>` | Filters/sorts table and writes report (HTML includes source badges and seed stats). Exit `0`. |

### Reconstruction and DAG Workspaces

| Command | Flags / Args | Expected Outcome & Exit Code |
| --- | --- | --- |
| `zwirl reconstruct` | `<state>`, `--view` (default), `--resume` | Resolves `run_id`, `run_id@step`, or snapshot hash. `--view` inspects state at `<= step`. `--resume` creates `.zwirl/reconstructed/<run_id>/reconstruct_report.json` with rating. Exit `0`. |
| `zwirl save` | `<message>`, `--exec <cmd>` | Saves workspace snapshot (and optional execution state). Exit `0`. |
| `zwirl load` | `<snapshot>`, `--recreate-env` | Restores workspace files and prints/recreates environment lock. Exit `0`. |
| `zwirl start` | `<name>`, `--from <snapshot>` | Forks a new workspace branch. Exit `0`. |
| `zwirl switch` | `<name>` | Switches active workspace. Exit `0`. |
| `zwirl graph` | | Prints snapshot DAG nodes and kinds (`normal`, `checkpoint`, `merge`, `exec`). Exit `0`. |
| `zwirl share` | | Syncs local workspace with `--hub` (local dir or HTTP URL). Exit `0`. |

### Job Queue, Alerts, Registry, Gate, Sweeps, Importers, Health

| Command | Flags / Args | Expected Outcome & Exit Code |
| --- | --- | --- |
| `zwirl submit` | `<cmd>`, `--name`, `--priority`, `--gpus`, `--cpus`, `--mem`, `--after`, `--every`, `--retries` | Persists job in `ml_jobs` and prints `job_id`. Exit `0`. |
| `zwirl queue` | `--run-next` | Lists jobs ordered by priority + FIFO, or executes next eligible unblocked job with `--run-next`. Exit `0`. |
| `zwirl cancel` | `<job_id>` | Marks `queued` or `running` job as `cancelled`. Exit `0`. |
| `zwirl alert-add` | `--name`, `--condition`, `--sink`, `--target`, `--secret-env` | Redacts secret patterns and stores rule in `ml_alert_rules`. Exit `0`. |
| `zwirl alert-list` | | Lists configured rules and queued/delivered alert events. Exit `0`. |
| `zwirl model-register` | `<name>`, `--run`, `--artifact`, `--hash`, `--actor`, `--card` | Registers immutable version `vN` and appends audit chain entry. Exit `0`. |
| `zwirl model-promote` | `<name>`, `--version`, `--stage`, `--actor`, `--reason` | Creates pending promotion request. Exit `0`. |
| `zwirl model-approve` | `<request_id>`, `--actor`, `--role` | Approves promotion if `role` is `maintainer`/`admin` and `actor != requested_by`. Exit `0` (or `1` on denial). |
| `zwirl model-fetch` | `<ref>` (`name:vN`, `name@alias`, `name@stage`) | Prints resolved version, stage, and `run_id`. Exit `0` (or `1` if not found). |
| `zwirl gate` | `--metric`, `--baseline`, `--candidate`, `--tolerance`, `--direction`, `--format`, `--seed-group`, `--min-seeds` | Evaluates regression gate. Exit `0` only on `Pass`; exit `1` on `Fail` or `Inconclusive`. |
| `zwirl sweep-create` | `<sweep_id>`, `--metric`, `--direction`, `--max-trials`, `--space <json>` | Idempotently creates or resumes sweep. Exit `0`. |
| `zwirl sweep-next` | `<sweep_id>` | Samples and persists next `trial_index` without duplicating prior trials. Exit `0`. |
| `zwirl import` | `--from mlflow\|dvc\|tensorboard\|wandb\|csv`, `<source_path>`, `--dry-run` | Imports runs/metrics idempotently; prints `Discovered`, `Imported`, `Skipped`, `Metrics`. Exit `0`. |
| `zwirl health` (alias `doctor`) | `--fix`, `--full`, `--report <path>` | Checks storage, segments, objects, orphaned runs, and secrets; `--fix` repairs safely; `--report` writes redacted JSON bundle. Exit `0` if healthy, `1` otherwise. |

---

## Run Lifecycle, Checkpoints, and Diagnostics

### Checkpoint Validation (`CheckpointValidator`)

1. `Safetensors` (`.safetensors`): reads 8 byte little endian header length `N`, verifies `8 + N <= file_size`, validates header starts with `{` and parses cleanly.
2. `PyTorchZip` (`.pt`, `.pth`, `.ckpt`): scans tail for ZIP End of Central Directory signature `PK\x05\x06`.
3. `Generic`: verifies regular non empty file.

Invalid or truncated checkpoints are rejected before registration.

### Configurable Diagnostics (`DiagnosticsEngine`)

Default `DiagnosticConfig`:
* `divergence_factor = 5.0` -> `NAN_INF_METRIC` (critical) and `LOSS_DIVERGENCE` (critical if `last_val > first_val * 5.0`)
* `grad_norm_threshold = 100.0` -> `GRADIENT_EXPLOSION` (warning)
* `plateau_window = 10`, `plateau_epsilon = 1e-6` -> `METRIC_PLATEAU` (info)
* `run.dropped_metrics > 0` -> `DROPPED_METRICS` (warning)
* `warn_missing_checkpoint` -> `NO_CHECKPOINTS` (warning)

Findings are stored in `ml_diagnostics` and forwarded to `AlertManager` if attached.

---

## Results Table, Seed Statistics, and Reports

* **Cell Provenance**: `recorded` (immutable), `manual`, `computed`, `external`, `imported`.
* **Query Syntax**: conjunctions separated by `and` (case insensitive), supporting `=`, `!=`, `>`, `<`, `>=`, `<=` on numeric or string columns (e.g. `status=finished and metrics.val_acc.max>0.9`).
* **Computed Columns**: arithmetic expressions over column names and literals (`+`, `-`, `*`, `/`), e.g. `metrics.val_acc.last - 0.75`.
* **Seed Statistics**: `compute_seed_stats(rows, group_by_col, metric_col)` computes `count`, `mean`, sample `stddev`, 95% CI (`mean +/- 1.96 * stddev / sqrt(n)`), and `low_sample_warning = (count < 5)`.
* **Exports**: CSV, GitHub Flavored Markdown, LaTeX `tabular`, and self contained HTML with CSS source badges.

---

## Artifacts, Figures, Histograms, and Data Tables

* **`ArtifactStore`**: hashes every file into `.zwirl/artifacts/blobs/<sha256>`, creates a sorted manifest JSON, hashes the manifest, and deduplicates identical versions. `use_artifact(run_id, "name:v1")` logs `input` lineage; `log_artifact` logs `output` lineage.
* **`DataTableStore`**: stores up to thousands of rows per `(run_id, table_name, step)`. Shared `MediaRef` digests in `.zwirl/media/blobs/<hash>` are written once across any number of rows. `join_tables` inner joins two runs' tables on `join_col`.

---

## State Reconstruction and Reproducibility Ratings

`ReconstructEngine::resume_state` writes `<workspace>/reconstruct_report.json` with:

| Rating | Condition |
| --- | --- |
| `Exact setup` | Code snapshot exists in `ObjectStore`, environment matches, data matches, and latest checkpoint `<= step` is valid |
| `Equivalent setup` | Code, data, and checkpoint match/validate, but environment differs or was not locked |
| `Degraded` | Only code snapshot OR only checkpoint is available |
| `Unverifiable` | Neither code snapshot nor valid checkpoint is available |

---

## Local GPU and Resource Job Queue

* **Scheduling**: `priority DESC, created_at_ms ASC`, skipping jobs whose `after_job_id` has not `Succeeded`, whose `next_run_at_ms > now`, or whose `gpus_required` / `cpus_required` / `memory_mb_required` exceed `ResourcePool`.
* **Retry Policy**: retries up to `max_retries` on `preempted` or `oom`; fast deterministic failures (`runtime_ms < 2000` without preemption/OOM) transition immediately to `Failed` without retry.
* **Recurring Jobs**: jobs with `every_sec > 0` enqueue their next execution at `now + every_sec * 1000` upon `Succeeded`.

---

## Alerts and Secret Redaction

* **Condition Syntax**: `status == failed`, `diagnostic == critical`, or `<metric> > <threshold>` (`==`, `!=`, `>`, `<`, `>=`, `<=`).
* **Sinks**: `webhook`, `slack`, `discord`, `teams`, `smtp`, `desktop`, `command`.
* **Security**: `AlertManager::redact_secrets` masks `xoxb-`, `ghp_`, `sk-`, `hooks.slack.com/services/`, and `discord.com/api/webhooks/` tokens. `sign_payload_hex` signs payloads using the secret read from `secret_env_var`.
* **Offline Retry**: failed deliveries reschedule with exponential backoff `1000ms * 2^min(attempts, 6)`, marking `failed` after 5 attempts.

---

## Model Registry, RBAC, and Audit Chain

* **Separation of Duties**: `approve_promotion` rejects if `approver == requested_by`.
* **RBAC**: `approve_promotion` requires `approver_role` in `{"maintainer", "admin"}` and `gate_passed == true`.
* **Audit Chain**: each entry stores `prev_hash` (starting at `GENESIS`) and `entry_hash = BLAKE3(prev_hash|actor|action|target|detail|timestamp_ms)`. `verify_audit_chain()` recomputes every link.

---

## CI Regression Gate

* **Baseline Resolution**: accepts explicit `run_id`, `latest`, or `ModelRegistry` reference (`model@production`, `model:v1`).
* **Seed Aware Evaluation**: when `seed_group_param` is set, averages all runs sharing that parameter value and requires `baseline_n >= min_seeds` and `candidate_n >= min_seeds`.
* **Formats**: `text`, `json`, `md`, `junit` (JUnit `<testsuite>` XML with `<failure>` / `<skipped>` nodes).
* **Workflow Template**: `.github/workflows/zwirl-gate-example.yml`.

---

## Hyperparameter Sweeps and Optuna

* **Deterministic Sampling**: Halton low discrepancy sequence indexed by `trial_index` supports `float`, `int`, and `categorical` specs; restarting `SweepController` and calling `create_sweep` resumes cleanly without duplicate trials.
* **Median Pruning**: `report_intermediate(sweep_id, trial_index, step, value)` prunes when `>= 2` peer trials exist at `step` and the value is worse than the peer median.
* **Optuna Callback**: `zwirl.optuna_cb.ZwirlOptunaCallback(metric_name="objective")` logs trial scalar + JSON params without requiring Optuna at import time.

---

## Importers

* **Idempotency**: `(source_kind, source_run_id)` is persisted in `ml_imports`. Re running `import_from` skips already imported runs (`runs_imported = 0`, `runs_skipped = N`).
* **Dry Run**: `dry_run = true` returns exact discovered run, param, and metric counts without writing to `ml.db` or `MetricStore`.

---

## Health Check and Redacted Support Bundle

`HealthChecker::run_deep_check` checks:
1. Storage writability and recursive `*.tmp` cleanup under `.zwirl/`.
2. Metric segment alignment (truncating torn tails not divisible by 28 bytes when `fix = true`).
3. Object store BLAKE3 verification (sample of 25, or all with `full_verify = true`).
4. Orphaned `Open` runs (marked `Lost` when `fix = true`).
5. `SecretScanner::scan` over top level workspace files.

`write_support_bundle` applies `AlertManager::redact_secrets` and replaces `project_root` occurrences with `<PROJECT_ROOT>`.

---

## Terminal Live Dashboard and Hardware Telemetry

* **`HardwareTelemetrySampler`**:
  * Windows: `GlobalMemoryStatusEx`, `GetSystemTimes`, `GetProcessIoCounters`.
  * Linux/Unix: `/proc/meminfo`, `/proc/stat`.
  * NVIDIA GPU (optional): `nvidia-smi --query-gpu=utilization.gpu,memory.used,memory.total --format=csv,noheader,nounits`.
  * Logs `sys.cpu_pct`, `sys.ram_used_mb`, `sys.disk_read_mb`, `sys.disk_write_mb`, `sys.gpu_util_pct`, `sys.vram_used_mb`, `sys.vram_peak_mb`.
  * Diagnostics: `NEAR_VRAM_OOM` (`>= 92%` VRAM), `NEAR_RAM_OOM` (`>= 92%` RAM), `DATALOADER_BOTTLENECK` (`gpu_util < 25%` while `cpu_pct > 75%` or `disk_read_mb > 500`).
* **`TerminalDashboard`**: renders hardware summary, recent runs, downsampled metric sparklines (Unicode blocks or `--ascii`), `JobQueue` entries, and `AlertManager` events.

---

## Distributed Training Coordination

* **C++ (`zwirl::ml::DistributedCoordinator`) & Python (`zwirl.distributed.DistributedCoordinator`)**:
  * Reads `RANK`, `LOCAL_RANK`, `WORLD_SIZE`, `MASTER_ADDR`.
  * `report_rank_metric` / `log_reduced`: buffers per rank values in `ml_dist_metrics`; once `count >= world_size`, computes `mean` or `sum` and appends a single point to `MetricStore`.
  * `arrive_checkpoint_barrier` / `checkpoint_barrier`: records each rank's checkpoint digest in `ml_dist_barriers`; once all ranks arrive, returns `released = true` and `coherent_digest` (`b3:...`).

---

## Python SDK Reference

Location: `sdk/python/zwirl` (`pyproject.toml` requires Python `>= 3.9`, zero runtime dependencies).

* `zwirl.init(project_root=None, run_id=None) -> Path`
* `zwirl.log(metrics: Dict[str, float], step: int = 0) -> None`
* `zwirl.save_state(state: Dict[str, Any], step: int = 0, path: Optional[Path] = None) -> Path`
* `zwirl.resume(path: Optional[Path] = None) -> Optional[Dict[str, Any]]`
* `zwirl.on_preempt(callback: Callable[[], None]) -> None`
* `zwirl.log_text(text: str, name: str) -> Path`, `zwirl.log_json(data: Dict[str, Any], name: str) -> Path`
* `zwirl.Image(path_or_data, mime_type="image/png")`, `zwirl.Table(columns)`, `zwirl.log_table(name, table, step=0, zwirl_dir=None, run_id=None) -> Path`, `zwirl.join_tables(table_a, table_b, on) -> Table`
* `zwirl.log_artifact(path, name=None, kind="file", metadata=None, zwirl_dir=None, run_id=None) -> Dict`
* `zwirl.use_artifact(ref: str, zwirl_dir=None, run_id=None) -> Dict`
* `zwirl.log_figure(fig_or_path, name, step=0, zwirl_dir=None, run_id=None) -> Dict`
* `zwirl.install_matplotlib_hook() -> bool`
* `zwirl.log_histogram(key, values, bins=20, step=0, zwirl_dir=None, run_id=None) -> None`
* `zwirl.log_confusion_matrix(key, labels, matrix, step=0, zwirl_dir=None, run_id=None) -> None`
* `zwirl.health(zwirl_dir=None, fix=False) -> Dict`
* `zwirl.autolog.install_safe_hooks() -> Dict[str, bool]` (respects `ZWIRL_AUTOLOG=off` and rank 0 checks)

---

## Notebook Support (Jupyter, Colab, Kaggle)

Location: `sdk/python/zwirl/notebook.py` (`%load_ext zwirl`).

* `detect_platform() -> str` (`"colab"`, `"kaggle"`, `"jupyter"`, `"local"`)
* `platform_limits(platform=None) -> Dict[str, Any]`
* `get_secret(name, default=None) -> Optional[str]`
* `SessionTracker`: `record_cell(source, exec_count)`, `out_of_order_flagged`, `code_hash()`, `should_stop(margin_seconds)`
* `mirror_pack(zwirl_dir, mirror_dir, seq=1) -> Path`: creates `.tar.gz` snapshot + `manifest.json` + `lease.json`
* `resume_latest(mirror_dir, target_zwirl_dir) -> bool`: extracts latest valid mirror pack safely (`filter="data"`)

---

## Scale Benchmarks and Release Packaging

* **Benchmark Script**: `python scripts/benchmark_ml.py --points 100000 --series 10` measures sustained ingestion throughput, `28.0` bytes/point segment overhead, and optional MLflow comparison.
* **Install Smoke Test**: `python scripts/install_smoke_test.py` verifies `zwirl.init`, `zwirl.log`, `zwirl.health`, and `zwirl --help`.
* **Release Workflow**: `.github/workflows/release.yml` builds native binaries (`zwirl`, `zwirl-hub`) and platform Python wheels (`manylinux_2_17_x86_64`, `macosx_11_0_x86_64`, `win_amd64`) with bundled binaries, plus `SHA256SUMS` on `v*` tags.
