"""Safe, non-raising autologging hooks for Lightning, Hugging Face, Keras, and scikit-learn."""

from __future__ import annotations

import functools
import os
import time
from typing import Any, Callable, Dict, List, Optional

_ACTIVE_HOOKS: Dict[str, bool] = {}
_HOOK_ERRORS: List[str] = []
_RECORDED_SEEDS: List[Dict[str, Any]] = []
_RECORDED_ARGS: Dict[str, Any] = {}


def enabled_hooks() -> List[str]:
    raw = os.environ.get("ZWIRL_AUTOLOG", "all").strip()
    if raw.lower() in ("0", "false", "off", "none"):
        return []
    if raw.lower() in ("all", "1", "true", ""):
        return ["lightning", "huggingface", "keras", "sklearn", "seeds", "argparse"]
    return [p.strip().lower() for p in raw.split(",") if p.strip()]


def is_rank_zero() -> bool:
    for env_var in ("RANK", "LOCAL_RANK", "SLURM_PROCID"):
        val = os.environ.get(env_var)
        if val is not None and val != "0":
            return False
    return True


def active_hooks() -> Dict[str, bool]:
    return dict(_ACTIVE_HOOKS)


def hook_errors() -> List[str]:
    return list(_HOOK_ERRORS)


def recorded_seeds() -> List[Dict[str, Any]]:
    return list(_RECORDED_SEEDS)


def recorded_args() -> Dict[str, Any]:
    return dict(_RECORDED_ARGS)


def _safe_call(fn: Callable[..., Any], *args: Any, **kwargs: Any) -> None:
    try:
        if is_rank_zero():
            fn(*args, **kwargs)
    except Exception as exc:
        _HOOK_ERRORS.append(str(exc))


def _hook_seeds() -> bool:
    import random

    orig_seed = random.seed

    @functools.wraps(orig_seed)
    def _wrapped_seed(a: Any = None, version: int = 2) -> Any:
        _safe_call(lambda: _RECORDED_SEEDS.append({"library": "python", "seed": a}))
        return orig_seed(a, version=version)

    random.seed = _wrapped_seed  # type: ignore[assignment]

    try:
        import numpy as np  # type: ignore[import-not-found]

        orig_np_seed = np.random.seed

        @functools.wraps(orig_np_seed)
        def _wrapped_np_seed(seed: Any = None) -> Any:
            _safe_call(lambda: _RECORDED_SEEDS.append({"library": "numpy", "seed": seed}))
            return orig_np_seed(seed)

        np.random.seed = _wrapped_np_seed
    except ImportError:
        pass

    try:
        import torch  # type: ignore[import-not-found]

        orig_torch_seed = torch.manual_seed

        @functools.wraps(orig_torch_seed)
        def _wrapped_torch_seed(seed: Any) -> Any:
            _safe_call(lambda: _RECORDED_SEEDS.append({"library": "torch", "seed": seed}))
            return orig_torch_seed(seed)

        torch.manual_seed = _wrapped_torch_seed
    except ImportError:
        pass

    return True


def _hook_argparse() -> bool:
    import argparse

    orig_parse = argparse.ArgumentParser.parse_args

    @functools.wraps(orig_parse)
    def _wrapped_parse(self: argparse.ArgumentParser, args: Any = None, namespace: Any = None) -> Any:
        ns = orig_parse(self, args=args, namespace=namespace)
        def _record() -> None:
            from zwirl import log_json

            _RECORDED_ARGS.update(vars(ns))
            log_json(dict(_RECORDED_ARGS), "parsed_args")

        _safe_call(_record)
        return ns

    argparse.ArgumentParser.parse_args = _wrapped_parse  # type: ignore[method-assign]
    return True


def hook_lightning_module(pl_module: Any) -> bool:
    """Attaches a Zwirl callback to PyTorch Lightning Trainer if available."""
    try:
        Trainer = getattr(pl_module, "Trainer", None)
        if Trainer is None or getattr(Trainer, "_zwirl_hooked", False):
            return Trainer is not None

        orig_init = Trainer.__init__

        @functools.wraps(orig_init)
        def _wrapped_init(self: Any, *args: Any, **kwargs: Any) -> None:
            orig_init(self, *args, **kwargs)
            def _attach() -> None:
                from zwirl import log

                callbacks = getattr(self, "callbacks", None)
                if isinstance(callbacks, list):
                    class _ZwirlLightningCb:
                        def on_train_batch_end(self, trainer: Any, pl_mod: Any, outputs: Any, batch: Any, batch_idx: int) -> None:
                            metrics = getattr(trainer, "callback_metrics", {})
                            numeric = {k: float(v) for k, v in metrics.items() if isinstance(v, (int, float))}
                            if numeric:
                                log(numeric, step=int(getattr(trainer, "global_step", batch_idx)))

                    callbacks.append(_ZwirlLightningCb())

            _safe_call(_attach)

        Trainer.__init__ = _wrapped_init
        Trainer._zwirl_hooked = True
        return True
    except Exception as exc:
        _HOOK_ERRORS.append(f"lightning: {exc}")
        return False


def hook_huggingface_module(tf_module: Any) -> bool:
    """Attaches a Zwirl callback to Hugging Face transformers.Trainer if available."""
    try:
        Trainer = getattr(tf_module, "Trainer", None)
        if Trainer is None or getattr(Trainer, "_zwirl_hooked", False):
            return Trainer is not None

        orig_init = Trainer.__init__

        @functools.wraps(orig_init)
        def _wrapped_init(self: Any, *args: Any, **kwargs: Any) -> None:
            orig_init(self, *args, **kwargs)
            def _attach() -> None:
                from zwirl import log

                class _ZwirlHFCb:
                    def on_log(self, _args: Any, state: Any, _control: Any, logs: Optional[Dict[str, Any]] = None, **kw: Any) -> None:
                        if logs:
                            numeric = {k: float(v) for k, v in logs.items() if isinstance(v, (int, float))}
                            if numeric:
                                log(numeric, step=int(getattr(state, "global_step", 0)))

                if hasattr(self, "add_callback"):
                    self.add_callback(_ZwirlHFCb())

            _safe_call(_attach)

        Trainer.__init__ = _wrapped_init
        Trainer._zwirl_hooked = True
        return True
    except Exception as exc:
        _HOOK_ERRORS.append(f"huggingface: {exc}")
        return False


def hook_keras_module(keras_module: Any) -> bool:
    """Wraps Keras Model.fit to record per-epoch metrics safely."""
    try:
        Model = getattr(keras_module, "Model", None)
        if Model is None or getattr(Model, "_zwirl_hooked", False):
            return Model is not None

        orig_fit = Model.fit

        @functools.wraps(orig_fit)
        def _wrapped_fit(self: Any, *args: Any, **kwargs: Any) -> Any:
            history = orig_fit(self, *args, **kwargs)
            def _record() -> None:
                from zwirl import log

                hist = getattr(history, "history", None)
                if isinstance(hist, dict):
                    epochs = max((len(v) for v in hist.values() if isinstance(v, list)), default=0)
                    for ep in range(epochs):
                        step_metrics = {
                            k: float(v[ep])
                            for k, v in hist.items()
                            if isinstance(v, list) and ep < len(v) and isinstance(v[ep], (int, float))
                        }
                        if step_metrics:
                            log(step_metrics, step=ep + 1)

            _safe_call(_record)
            return history

        Model.fit = _wrapped_fit
        Model._zwirl_hooked = True
        return True
    except Exception as exc:
        _HOOK_ERRORS.append(f"keras: {exc}")
        return False


def hook_sklearn_module(base_module: Any) -> bool:
    """Wraps scikit-learn estimator fit to log params and fit time."""
    try:
        BaseEstimator = getattr(base_module, "BaseEstimator", None)
        if BaseEstimator is None or getattr(BaseEstimator, "_zwirl_hooked", False):
            return BaseEstimator is not None

        orig_fit = BaseEstimator.fit

        @functools.wraps(orig_fit)
        def _wrapped_fit(self: Any, *args: Any, **kwargs: Any) -> Any:
            t0 = time.monotonic()
            result = orig_fit(self, *args, **kwargs)
            dt = time.monotonic() - t0

            def _record() -> None:
                from zwirl import log, log_json

                params = self.get_params() if hasattr(self, "get_params") else {}
                log_json(
                    {"estimator": type(self).__name__, "params": params, "fit_time_s": dt},
                    f"sklearn_{type(self).__name__}",
                )
                log({"sklearn/fit_time_s": dt}, step=1)

            _safe_call(_record)
            return result

        BaseEstimator.fit = _wrapped_fit
        BaseEstimator._zwirl_hooked = True
        return True
    except Exception as exc:
        _HOOK_ERRORS.append(f"sklearn: {exc}")
        return False


def install_safe_hooks() -> Dict[str, bool]:
    """Installs non-blocking hooks; failures are caught and never raised into user code."""
    targets = set(enabled_hooks())
    for name in targets:
        _ACTIVE_HOOKS[name] = False
        try:
            if name == "seeds":
                _ACTIVE_HOOKS[name] = _hook_seeds()
            elif name == "argparse":
                _ACTIVE_HOOKS[name] = _hook_argparse()
            elif name == "lightning":
                for mod_name in ("lightning.pytorch", "pytorch_lightning"):
                    try:
                        mod = __import__(mod_name, fromlist=["Trainer"])
                        if hook_lightning_module(mod):
                            _ACTIVE_HOOKS[name] = True
                            break
                    except ImportError:
                        continue
            elif name == "huggingface":
                try:
                    mod = __import__("transformers", fromlist=["Trainer"])
                    _ACTIVE_HOOKS[name] = hook_huggingface_module(mod)
                except ImportError:
                    pass
            elif name == "keras":
                for mod_name in ("keras", "tensorflow.keras"):
                    try:
                        mod = __import__(mod_name, fromlist=["Model"])
                        if hook_keras_module(mod):
                            _ACTIVE_HOOKS[name] = True
                            break
                    except ImportError:
                        continue
            elif name == "sklearn":
                try:
                    mod = __import__("sklearn.base", fromlist=["BaseEstimator"])
                    _ACTIVE_HOOKS[name] = hook_sklearn_module(mod)
                except ImportError:
                    pass
        except Exception as exc:
            _HOOK_ERRORS.append(f"{name}: {exc}")
            _ACTIVE_HOOKS[name] = False
    return dict(_ACTIVE_HOOKS)
