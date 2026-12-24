"""Optuna callback for logging trials to Zwirl ML without requiring Optuna at import time."""

from __future__ import annotations

from typing import Any
import zwirl


class ZwirlOptunaCallback:
    """Logs Optuna study trial parameters and objective values into Zwirl."""

    def __init__(self, metric_name: str = "objective") -> None:
        self.metric_name = metric_name

    def __call__(self, study: Any, trial: Any) -> None:
        try:
            if getattr(trial, "value", None) is None:
                return
            zwirl.log(
                {
                    self.metric_name: float(trial.value),
                    "trial_number": float(trial.number),
                },
                step=int(trial.number),
            )
            zwirl.log_json(
                {
                    "trial_number": int(trial.number),
                    "params": dict(trial.params),
                    "value": trial.value,
                    "state": str(trial.state),
                },
                name=f"optuna_trial_{trial.number}",
            )
        except Exception:
            pass
