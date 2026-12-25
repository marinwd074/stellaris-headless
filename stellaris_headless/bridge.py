"""Native named-pipe transport, static DLL builder, fast advancement, and hot LoadSave."""

import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import threading
import time
from math import isfinite
from pathlib import Path

import psutil
import pywintypes
import win32api
import win32con
import win32event
import win32file
import win32pipe
import win32process

from .config import BASE, EXE, GAME_SHA, ROOT, digest
from .state import HeadlessError, require

_SOURCE = ROOT / "native/bridge.cpp"
_CPU_LAB = ROOT / "native/headless_device.cpp"
_DLL = BASE / "bridge.dll"

(
    _PING,
    _READ_BATCH,
    _EXEC_VM,
    _UNHOOK,
    _BATCH_CHECK,
    _SNAP_ECONOMY,
    _SNAP_COUNTRIES,
    _SNAP_STATE,
    _RUN_UNTIL,
    _DRAIN_COMMANDS,
    _EVAL_DYNAMIC,
    _LOAD_SAVE,
    _REBIND,
    _RENDER_MODE,
) = range(1, 15)

RUN_ON_EVENT = 1 << 0
RUN_ON_MONTH = 1 << 1
RUN_ON_IDLE_RESEARCH = 1 << 2
RUN_ON_IDLE_QUEUE = 1 << 3
RUN_ON_IDLE_FLEET = 1 << 4
RUN_ON_COMBAT = 1 << 5
RUN_PAUSE_ON_STOP = 1 << 6

_EMPTY = 0xFFFFFFFF
_MAX_BYTES = 16 << 20
_ERRORS = {
    -1: "invalid bytecode",
    -2: "invalid memory",
    -4: "division error",
    -5: "size limit",
    -7: "world reload in progress",
    -8: "advance cancelled for reload",
}


class RebindTimeout(HeadlessError):
    """LoadSave was accepted, but the bridge timed out waiting for the replacement world."""


def _check_timeout(timeout):
    require(
        type(timeout) in (int, float) and isfinite(timeout) and timeout > 0,
        "Invalid bridge timeout",
    )


def _find_gxx() -> Path:
    env = os.environ.get("STELLARIS_GXX")
    if env and Path(env).is_file():
        return Path(env)
    for cand in (
        Path(r"D:\MSYS2\ucrt64\bin\g++.exe"),
        Path(r"C:\msys64\ucrt64\bin\g++.exe"),
    ):
        if cand.is_file():
            return cand
    found = shutil.which("g++")
    require(
        found, "Need a Windows x64 g++ compiler (e.g. MSYS2 UCRT64) to build bridge.dll"
    )
    return Path(found)


def ensure_bridge_dll() -> Path:
    """Compile a static, zero-external-DLL bridge.dll into work/native/bridge.dll."""
    stamp = _DLL.with_suffix(".sha256")
    key = hashlib.sha256(_SOURCE.read_bytes() + _CPU_LAB.read_bytes()).hexdigest()
    if _DLL.is_file() and stamp.is_file() and stamp.read_text("ascii").strip() == key:
        return _DLL
    compiler = _find_gxx()
    BASE.mkdir(parents=True, exist_ok=True)
    args = [
        str(compiler),
        "-shared",
        "-O3",
        "-std=c++20",
        "-static-libgcc",
        "-static-libstdc++",
        "-static",
        "-o",
        str(_DLL),
        str(_SOURCE),
        str(_CPU_LAB),
        "-lkernel32",
    ]
    result = subprocess.run(
        args,
        check=False,
        cwd=ROOT,
        env={
            **os.environ,
            "PATH": str(compiler.parent) + os.pathsep + os.environ["PATH"],
        },
        capture_output=True,
        creationflags=subprocess.CREATE_NO_WINDOW,
    )
    if result.returncode:
        raise HeadlessError(
            f"Native bridge build failed: {result.stderr.decode(errors='replace')}"
        )
    stamp.write_text(key, encoding="ascii")
    return _DLL


def inject_dll(child, dll_path: Path):
    """Inject the verified bridge.dll into an isolated Stellaris 4.6.2 child."""
    require(Path(dll_path).resolve(strict=True) == _DLL, "Unexpected bridge DLL")
    pid_file = None
    try:
        child.modules()
        process = child.handle
        require(
            win32process.GetProcessId(process) == child.process.pid
            and child.profile == child.run / "profile"
            and child.run.resolve().parent == BASE / "runs"
            and digest(EXE) == GAME_SHA,
            "Expected our isolated Stellaris 4.6.2 child",
        )
        data = (str(_DLL) + "\0").encode("utf-16-le")
        remote = win32process.VirtualAllocEx(
            process,
            0,
            len(data),
            win32con.MEM_RESERVE | win32con.MEM_COMMIT,
            win32con.PAGE_READWRITE,
        )
        try:
            written = win32process.WriteProcessMemory(process, remote, data)
            require(written == len(data), "Incomplete bridge path write")
            kernel = win32api.GetModuleHandle("kernel32.dll")
            loader = win32api.GetProcAddress(kernel, "LoadLibraryW")
            pid_file = dll_path.with_name(f"bridge_{child.process.pid}.pid")
            pid_file.write_text(str(os.getpid()), encoding="ascii")
            thread, _ = win32process.CreateRemoteThread(
                process, None, 0, loader, remote, 0
            )
            try:
                if (
                    win32event.WaitForSingleObject(thread, 15000)
                    != win32event.WAIT_OBJECT_0
                ):
                    remote = None
                    raise HeadlessError("Native bridge LoadLibraryW timed out")
                require(
                    win32process.GetExitCodeThread(thread),
                    "Native bridge LoadLibraryW failed",
                )
                pid_file = None
            finally:
                thread.Close()
        finally:
            if remote is not None:
                win32process.VirtualFreeEx(process, remote, 0, win32con.MEM_RELEASE)
    except (pywintypes.error, psutil.Error) as exc:
        raise HeadlessError(f"Cannot load bridge in isolated child: {exc}") from exc
    finally:
        if pid_file is not None:
            pid_file.unlink(missing_ok=True)


class BridgeTransport:
    """Ordered named-pipe client to the in-process native bridge."""

    _reloading = False
    binding = None

    def __init__(self, child, *, timeout: float = 30.0):
        _check_timeout(timeout)
        self.child = child
        self.timeout = timeout
        self._lock = threading.RLock()
        self._pipe = None
        self._event = win32event.CreateEvent(None, True, False, None)
        child.check()
        dll = ensure_bridge_dll()
        pid = child.process.pid
        self._cancel_advance = win32event.CreateEvent(
            None, True, False, rf"Local\stellaris_cancel_advance_{pid}"
        )
        name = rf"\\.\pipe\stellaris_bridge_{pid}"
        deadline = time.monotonic() + timeout
        loaded = False
        try:
            while self._pipe is None:
                try:
                    self._pipe = win32file.CreateFile(
                        name,
                        win32file.GENERIC_READ | win32file.GENERIC_WRITE,
                        0,
                        None,
                        win32file.OPEN_EXISTING,
                        win32file.FILE_FLAG_OVERLAPPED,
                        None,
                    )
                except pywintypes.error as exc:
                    if exc.winerror not in (2, 231):
                        raise HeadlessError(f"Cannot open native pipe: {exc}") from exc
                    if not loaded and exc.winerror == 2:
                        inject_dll(child, dll)
                        loaded = True
                    require(
                        time.monotonic() < deadline, "Native bridge pipe unavailable"
                    )
                    time.sleep(0.01)
            require(
                win32pipe.GetNamedPipeServerProcessId(self._pipe) == pid,
                "Wrong bridge server",
            )
            while True:
                base, server, tid, hooked = struct.unpack("<QIII", self._request(_PING))
                require(
                    (base, server, hooked) == (child.base, pid, 1),
                    "Wrong native bridge or hook",
                )
                if tid:
                    self.main_tid = tid
                    break
                require(time.monotonic() < deadline, "No game-thread pump observed")
                time.sleep(0.01)
        except BaseException:
            self._disconnect()
            raise

    @property
    def connected(self) -> bool:
        return self._pipe is not None

    def _disconnect(self):
        if self._pipe is not None:
            self._pipe.Close()
            self._pipe = None
        if self._event is not None:
            self._event.Close()
            self._event = None
        if self._cancel_advance is not None:
            self._cancel_advance.Close()
            self._cancel_advance = None

    def _transfer(self, size, deadline, data=None):
        offset = 0
        buffer = data if data is not None else bytearray(size)
        view = memoryview(buffer)
        ov = pywintypes.OVERLAPPED()
        ov.hEvent = self._event
        while offset < size:
            win32event.ResetEvent(self._event)
            operation = win32file.WriteFile if data is not None else win32file.ReadFile
            error, _ = operation(self._pipe, view[offset:], ov)
            if error == 997:
                ms = max(0, int((deadline - time.monotonic()) * 1000))
                if (
                    win32event.WaitForSingleObject(self._event, ms)
                    != win32event.WAIT_OBJECT_0
                ):
                    win32file.CancelIo(self._pipe)
                    win32event.WaitForSingleObject(self._event, win32event.INFINITE)
                    raise HeadlessError("Native bridge I/O timed out, result unknown")
            count = win32file.GetOverlappedResult(self._pipe, ov, False)
            require(count, "Native pipe closed, result unknown")
            offset += count
        return bytes(buffer)

    def _request(self, command: int, payload: bytes = b"", *, timeout=None) -> bytes:
        require(len(payload) <= _MAX_BYTES, "Native request too large")
        if self._reloading and command not in (_PING, _UNHOOK, _LOAD_SAVE, _REBIND):
            raise HeadlessError("Native world reload in progress")
        with self._lock:
            require(self._pipe is not None, "Native bridge is closed")
            wait_s = self.timeout if timeout is None else timeout
            _check_timeout(wait_s)
            timeout_ms = max(1, int(wait_s * 1000))
            packet = struct.pack("<III", command, len(payload), timeout_ms) + payload
            deadline = time.monotonic() + wait_s + 1
            try:
                self._transfer(len(packet), deadline, packet)
                status, size = struct.unpack("<iI", self._transfer(8, deadline))
                require(size <= _MAX_BYTES, "Invalid native response length")
                result = self._transfer(size, deadline)
            except (pywintypes.error, HeadlessError) as exc:
                self._disconnect()
                raise HeadlessError(
                    f"Bridge I/O failed, result unknown: {exc}"
                ) from exc
            if status == -3:
                if command == _REBIND:
                    raise RebindTimeout("Rebind timeout, world remains blocked")
                raise HeadlessError("Native bridge timeout, result unknown")
            if status:
                reason = _ERRORS.get(status, f"quit {status}")
                raise HeadlessError(f"Native bridge {reason}")
            return result

    def render_mode(
        self, binding, *, skip: bool, simulation_loop: bool = False
    ) -> dict:
        mode = int(skip) | (int(simulation_loop) << 1)
        payload = struct.pack("<4QB", *binding, mode)
        return json.loads(self._request(_RENDER_MODE, payload))

    def snap_state(self, binding, *, mode: str = "fair", country_id=None) -> dict:
        require(mode in ("fair", "observer"), f"Unknown mode: {mode!r}")
        cid = _EMPTY if country_id is None else country_id
        payload = struct.pack("<QQQQBI", *binding, 1 if mode == "observer" else 0, cid)
        return json.loads(self._request(_SNAP_STATE, payload))

    def snap_economy(self, binding, *, country_id=None) -> dict:
        cid = _EMPTY if country_id is None else country_id
        payload = struct.pack("<QQQQI", *binding, cid)
        return json.loads(self._request(_SNAP_ECONOMY, payload))

    def snap_countries(self, binding, *, mode: str = "fair") -> list[dict]:
        require(mode in ("fair", "observer"), f"Unknown mode: {mode!r}")
        payload = struct.pack("<QQQQB", *binding, 1 if mode == "observer" else 0)
        return json.loads(self._request(_SNAP_COUNTRIES, payload))

    def run_until(
        self,
        binding,
        *,
        max_days: int = 30,
        on_event: bool = False,
        on_month: bool = False,
        on_idle_research: bool = False,
        on_idle_queue: bool = False,
        on_idle_fleet: bool = False,
        on_combat: bool = False,
        pause_on_stop: bool = True,
        speed: int | None = 4,
        ticks_per_turn: int = 4,
        timeout: float | None = None,
    ) -> dict:
        require(type(max_days) is int and 1 <= max_days <= 3600, "Invalid max_days")
        require(
            type(ticks_per_turn) is int and 1 <= ticks_per_turn <= 8,
            "ticks_per_turn must be 1..8",
        )
        require(
            speed is None or (type(speed) is int and 0 <= speed <= 4),
            "Speed must be 0..4 or None",
        )
        flags = 0
        for enabled, bit in (
            (on_event, RUN_ON_EVENT),
            (on_month, RUN_ON_MONTH),
            (on_idle_research, RUN_ON_IDLE_RESEARCH),
            (on_idle_queue, RUN_ON_IDLE_QUEUE),
            (on_idle_fleet, RUN_ON_IDLE_FLEET),
            (on_combat, RUN_ON_COMBAT),
            (pause_on_stop, RUN_PAUSE_ON_STOP),
        ):
            if enabled:
                flags |= bit
        payload = struct.pack(
            "<QQQQIIBBH",
            *binding,
            max_days,
            flags,
            0xFF if speed is None else speed,
            0 if ticks_per_turn == 1 else ticks_per_turn,
            0,
        )
        wait = max(self.timeout, max_days * 0.5 + 15.0) if timeout is None else timeout
        _check_timeout(wait)
        return json.loads(self._request(_RUN_UNTIL, payload, timeout=wait))

    def load_save(self, save_rel_path: str, *, timeout_s: float = 45.0) -> dict:
        """Hot-reload a private save in-process (~1.5-2.5s) and rebind the new world."""
        _check_timeout(timeout_s)
        require(
            isinstance(save_rel_path, str)
            and re.fullmatch(r"save games/native/[^/\\:\x00]+\.sav", save_rel_path),
            "Invalid private save path",
        )
        path = save_rel_path.encode("utf-8")
        require(not self._reloading, "Native world reload in progress")
        win32event.SetEvent(self._cancel_advance)
        with self._lock:
            win32event.ResetEvent(self._cancel_advance)
            require(not self._reloading, "Native world reload in progress")
            self._reloading = True
            self.binding = None
            old = json.loads(self._request(_LOAD_SAVE, path, timeout=timeout_s))
            generation = old.get("old_generation")
            require(
                type(generation) is int and 0 <= generation < 2**64,
                "Invalid LoadSave generation",
            )
            new = json.loads(
                self._request(_REBIND, struct.pack("<Q", generation), timeout=timeout_s)
            )
            require(
                type(new.get("generation")) is int
                and generation < new["generation"] < 2**64,
                "Rebind generation did not advance",
            )
            binding = tuple(new.get(k) for k in ("game", "idler", "db", "country"))
            require(
                all(
                    type(p) is int and 0 < p < 2**64 for p in (*binding, new.get("app"))
                )
                and new["app"] == old.get("application"),
                "Invalid Rebind pointers",
            )
            self.binding = binding
            self._reloading = False
            return {
                **old,
                **new,
                "binding": binding,
                "new_generation": new["generation"],
            }

    def close(self):
        with self._lock:
            if self._pipe is None:
                return
            try:
                self._request(_UNHOOK)
            finally:
                self._disconnect()
