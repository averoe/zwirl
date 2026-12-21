# Zwirl

Zwirl is a local first, offline first machine learning experiment versioning, checkpointing, tracking, and reconstruction platform written in C++20 with a zero dependency Python package.

## Installation

```bash
pip install zwirl
```

This package includes both the `zwirl` Python SDK and the native `zwirl` and `zwirl-hub` CLI binaries.

## Quick Start

```python
import zwirl

zwirl.init(run_id="baseline-1")
with zwirl.session():
    zwirl.log({"loss": 0.42, "val_acc": 0.89}, step=1)
zwirl.save_state(1, {"weights": [1, 2, 3]})
```

```bash
zwirl --help
zwirl runs
zwirl top --once
zwirl reconstruct baseline-1 --resume
zwirl health --fix
```

For full documentation, see the project repository and `Documentation.md`.
