"""Startup hook loaded by Python when `zwirl run` sets PYTHONPATH to include this directory."""

from __future__ import annotations

try:
    from zwirl import init
    from zwirl.autolog import install_safe_hooks

    init()
    install_safe_hooks()
except Exception:
    pass
