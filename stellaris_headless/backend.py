"""Windowless CPU-only graphics backend, execution throttling control, and CoW source sharing."""

import ctypes as ct
import mmap
import os
import struct
from contextlib import contextmanager, suppress
from ctypes import wintypes as wt
from time import sleep

import pywintypes

from .bridge import ensure_bridge_dll, inject_dll
from .config import BASE
from .state import require

FIELDS = (
    "enabled",
    "factory",
    "probe",
    "device",
    "chain",
    "presents",
    "allocated",
    "live",
    "maps",
    "mapped_kib",
    "unsupported",
    "dummy",
    "pumps",
    "quit",
    "draws",
    "window_arg",
    "real_window",
    "imports_bound",
    "windows_driver",
    "first_error",
    "contexts",
    "buffers",
    "textures",
    "views",
    "shader_objects",
    "misc_objects",
    "sample_count",
)

_kernel = ct.WinDLL("kernel32", use_last_error=True)
_kernel.OpenProcess.restype = wt.HANDLE


def counters(section) -> dict[str, int]:
    """Read live counters published by the in-process CPU graphics backend."""
    data = dict(
        zip(FIELDS, struct.unpack_from(f"<{len(FIELDS)}i", section), strict=True)
    )
    data.update(
        zip(
            (
                "skipped_vertices",
                "deferred",
                "omitted_frames",
                "reused_mesh",
                "mesh_miss",
                "trim_active",
                "trigger_lines",
                "effect_lines",
                "lines_active",
            ),
            struct.unpack_from("<9i", section, 128),
            strict=True,
        )
    )
    data["catalog_passes"] = struct.unpack_from("<i", section, 43 * 4)[0]
    data["world_blocks"] = struct.unpack_from("<i", section, 63 * 4)[0]
    data.update(
        zip(
            (
                "reload_stage",
                "load_requests",
                "wait_generation",
                "wait_world",
                "wait_player",
                "wait_candidate",
                "wait_frames",
                "rebound",
                "load_frames",
            ),
            struct.unpack_from("<9i", section, 51 * 4),
            strict=True,
        )
    )
    return data


def frame_probe(child, binding):
    """Reject busy/transition frames using the same 4.6.2 guards as current_world."""
    base = child.base
    game, idler, _, _ = binding
    generation = child.ptr(base + 0x335A370)
    require(
        not child.ptr(base + 0x335A378)
        and not child.read(base + 0x335A380, 1)[0]
        and not child.ptr(base + 0x335A3B8)
        and child.ptr(base + 0x335A3D0) == idler
        and child.ptr(idler) == base + 0x259DCA0
        and child.ptr(game) == base + 0x2537FF0,
        "World in transition",
    )
    app = child.ptr(idler + 0x140)
    require(
        child.ptr(app) == base + 0x2531000
        and child.ptr(app + 8) == idler
        and not child.ptr(idler + 0xF70),
        "Invalid game application",
    )
    busy = (
        child.read(app + 0x10, 1)[0]
        or child.ptr(app + 0xB8)
        or child.read(idler + 0x5D0, 1)[0]
    )
    frame = None if busy else child.ptr(app + 0x420)
    require(child.ptr(base + 0x335A370) == generation, "Generation changed")
    return generation, app, frame


def _power_state(handle):
    power = (wt.DWORD * 3)(1, 0, 0)
    if not _kernel.GetProcessInformation(
        wt.HANDLE(handle), 4, ct.byref(power), ct.sizeof(power)
    ):
        raise ct.WinError(ct.get_last_error())
    return list(power)


def _set_power(pid: int, target: list[int]):
    handle = _kernel.OpenProcess(0x0600, False, pid)
    if not handle:
        raise ct.WinError(ct.get_last_error())
    try:
        data = (wt.DWORD * 3)(*target)
        if not _kernel.SetProcessInformation(
            wt.HANDLE(handle), 4, ct.byref(data), ct.sizeof(data)
        ):
            raise ct.WinError(ct.get_last_error())
    finally:
        _kernel.CloseHandle(wt.HANDLE(handle))


@contextmanager
def disable_execution_throttling(child):
    """Disable Windows EcoQoS execution-speed throttling for one game process."""
    pid = child.process.pid
    saved = None
    try:
        saved = _power_state(child.handle)
        version, control, state = saved
        if version == 1 and not (control & 1):
            _set_power(pid, [1, control | 1, state & ~1])
        else:
            saved = None
    except OSError:
        saved = None
    try:
        yield
    finally:
        if saved is not None and child.process.returncode is None:
            with suppress(OSError, pywintypes.error):
                if child.process.poll() is None:
                    _set_power(pid, saved)


def attach(stack, child, dll=None, *, trim=True, catalog=True, speed_mode=True):
    """Attach the verified CPU-only windowless graphics backend to an isolated child."""
    child.check(full=True)
    require(
        child.run.parent == BASE / "runs" and child.process.args.count("-dx11") == 1,
        "Headless CPU backend requires an isolated -dx11 bridge session",
    )
    if dll is None:
        dll = ensure_bridge_dll()
    pid = child.process.pid
    owner = os.getpid()
    memory = stack.enter_context(
        mmap.mmap(-1, 2 << 20, tagname=rf"Local\StellarisCpuLab_{owner}_{pid}")
    )
    require(not any(memory[:]), "Headless CPU backend mapping collision")
    struct.pack_into("<5I", memory, 27 * 4, int(trim), 0, pid, owner, 462)
    struct.pack_into("<I", memory, 42 * 4, int(catalog))
    if speed_mode:
        stack.enter_context(disable_execution_throttling(child))
    inject_dll(child, dll)
    state = counters(memory)
    for _ in range(100):
        state = counters(memory)
        if state["enabled"] or state["unsupported"]:
            break
        sleep(0.01)
    require(state["enabled"] == 1, f"Headless CPU backend setup failed: {state}")
    return memory
