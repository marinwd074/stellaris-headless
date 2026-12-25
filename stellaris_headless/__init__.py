"""Windowless zero-VRAM CPU backend and multi-instance launcher for Stellaris 4.6.2."""

from .backend import attach, counters, disable_execution_throttling, frame_probe
from .bridge import BridgeTransport, RebindTimeout, ensure_bridge_dll
from .launcher import (
    DESIGNS,
    HeadlessPool,
    HeadlessSession,
    SaveOrigin,
    launch,
    launch_extra,
)
from .state import HeadlessError

__all__ = [
    "DESIGNS",
    "BridgeTransport",
    "HeadlessError",
    "HeadlessPool",
    "HeadlessSession",
    "RebindTimeout",
    "SaveOrigin",
    "attach",
    "counters",
    "disable_execution_throttling",
    "ensure_bridge_dll",
    "frame_probe",
    "launch",
    "launch_extra",
]
