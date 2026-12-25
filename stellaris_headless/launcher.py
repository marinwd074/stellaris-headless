"""Steam-backed isolated launcher, 1..4 worker pool, and HeadlessSession API."""

import ctypes
import os
import shutil
import subprocess
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, contextmanager
from dataclasses import dataclass
from pathlib import Path
from random import choice
from secrets import token_hex
from time import monotonic, perf_counter, sleep

import psutil
import win32event
import win32gui
import win32process

from . import backend, graphics, shader_seed
from .bridge import BridgeTransport
from .config import (
    BASE,
    EXE,
    GAME_SHA,
    SETTINGS,
    digest,
    game_process,
    games,
    write_json,
)
from .lock import exclusive
from .state import HeadlessError, require
from .view import opening

DESIGNS = (
    "humans1_1",
    "humans2",
    "tzynn",
    "yondar",
    "ixidar",
    "chinorr",
    "jehetma",
    "scyldari",
    "kel_azaan",
    "blorg",
    "voor",
    "custodianship_machine_age",
    "orbis",
)

_ACCESS = 0x0010 | 0x0020 | 0x0008 | 0x0400 | 0x100000
_kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
_kernel32.OpenProcess.restype = ctypes.c_void_p
_kernel32.ReadProcessMemory.argtypes = [
    ctypes.c_void_p,
    ctypes.c_void_p,
    ctypes.c_void_p,
    ctypes.c_size_t,
    ctypes.POINTER(ctypes.c_size_t),
]


@dataclass(frozen=True)
class SaveOrigin:
    path: Path
    sha256: str
    design: str = "humans1_1"
    date: str | None = None

    @classmethod
    def from_file(
        cls, path: Path | str, *, design: str = "humans1_1", date: str | None = None
    ):
        p = Path(path).resolve(strict=True)
        require(p.is_file() and p.suffix.lower() == ".sav", f"Expected .sav file: {p}")
        return cls(path=p, sha256=digest(p), design=design, date=date)


def _profile(run: Path, *, uncapped_fps=True, light_assets=True, template=None) -> Path:
    profile = run / "profile"
    (profile / "mod").mkdir(parents=True)
    (profile / "save games/native").mkdir(parents=True)
    text = (
        SETTINGS.replace("refreshCap=60", "refreshCap=0") if uncapped_fps else SETTINGS
    )
    (profile / "settings.txt").write_text(text, encoding="utf-8")
    mods = []
    if light_assets:
        mods.append(graphics.install(profile, template=template))
    write_json(profile / "dlc_load.json", {"disabled_dlcs": [], "enabled_mods": mods})
    return profile


def _game_args(
    profile: Path,
    design: str,
    origin: SaveOrigin | None,
    game_threads: int | None,
    *,
    restore_random: bool,
):
    args = [f"-userdir={profile}"]
    if origin is not None:
        save_dst = profile / "save games/native/start.sav"
        shutil.copyfile(origin.path, save_dst)
        require(digest(save_dst) == origin.sha256, "Save changed during copy")
        args.append("--continuelastsave")
    else:
        args.extend(["-start_game", f"-empire={design}"])
    args.extend(["-windowed", "-settings=settings.txt"])
    if restore_random:
        args.append("-loadrandomseed")
    if game_threads is not None:
        require(
            type(game_threads) is int
            and 4 <= game_threads <= max(4, os.cpu_count() or 4),
            "Game task threads must be between 4 and the logical CPU count",
        )
        args.append(f"-threads={game_threads}")
    return args


def _ensure_steam() -> Path:
    import winreg

    def ready():
        try:
            with winreg.OpenKey(
                winreg.HKEY_CURRENT_USER, r"Software\Valve\Steam\ActiveProcess"
            ) as key:
                pid = winreg.QueryValueEx(key, "pid")[0]
                return (
                    pid
                    and winreg.QueryValueEx(key, "ActiveUser")[0]
                    and psutil.Process(pid).name().lower() == "steam.exe"
                )
        except (FileNotFoundError, psutil.NoSuchProcess):
            return False

    with winreg.OpenKey(winreg.HKEY_CURRENT_USER, r"Software\Valve\Steam") as key:
        steam = Path(winreg.QueryValueEx(key, "SteamExe")[0])
    require(steam.is_file(), "Steam client not found")
    if not ready():
        os.startfile(str(steam))
        deadline = monotonic() + 180
        while not ready():
            require(
                monotonic() < deadline, "Sign in to Steam before launching Stellaris"
            )
            sleep(1)
    return steam


def _steam_client() -> Path:
    import winreg

    require(
        EXE.is_file() and digest(EXE) == GAME_SHA,
        "Wrong or missing Stellaris 4.6.2 executable",
    )
    require(not games(), "Stellaris is already running")
    steam = _ensure_steam()
    with winreg.OpenKey(
        winreg.HKEY_CURRENT_USER, r"Software\Valve\Steam\Apps\281990"
    ) as key:
        deadline = monotonic() + 8
        while True:
            require(not games(), "Stellaris is already running")
            if winreg.QueryValueEx(key, "Running")[0] == 0:
                break
            remaining = deadline - monotonic()
            require(
                remaining > 0,
                "Steam Running flag did not clear within 8s. Close Paradox Launcher.",
            )
            sleep(min(0.2, remaining))
    return steam


def _wait_game(profile: Path):
    deadline = monotonic() + 60
    while True:
        try:
            return game_process(profile, exe=EXE)
        except (HeadlessError, psutil.NoSuchProcess) as exc:
            if monotonic() >= deadline:
                raise HeadlessError(
                    f"Timed out waiting for Stellaris from Steam: {exc}"
                ) from exc
            sleep(0.25)


class _SteamProcess:
    def __init__(self, proc, handle):
        self._proc = proc
        self._handle = handle
        self.pid = proc.pid
        self.args = proc.cmdline()
        self.returncode = None

    def poll(self):
        return self._wait(0)

    def wait(self, timeout=None):
        ms = win32event.INFINITE if timeout is None else max(0, int(timeout * 1000))
        if self._wait(ms) is None:
            raise subprocess.TimeoutExpired(self.args, timeout)
        return self.returncode

    def _wait(self, ms):
        if self.returncode is None:
            if (
                win32event.WaitForSingleObject(self._handle, ms)
                == win32event.WAIT_TIMEOUT
            ):
                return None
            self.returncode = win32process.GetExitCodeProcess(self._handle)
        return self.returncode

    def terminate(self):
        self._proc.terminate()


def _check_group(*children):
    running = {p.pid: p for p in games()}
    require(
        len(running) == len(children)
        and set(running) == {c.process.pid for c in children}
        and len({c.profile for c in children}) == len(children),
        "Unexpected parallel game processes",
    )
    for child in children:
        proc = running[child.process.pid]
        require(
            child.process.poll() is None
            and win32process.GetProcessId(child.handle) == proc.pid
            and proc.create_time() == child.created
            and Path(proc.exe()) == EXE
            and child.profile.resolve() == child.run / "profile"
            and child.run.parent == BASE / "runs"
            and [a for a in proc.cmdline() if a.lower().startswith("-userdir")]
            == [f"-userdir={child.profile}"],
            "Changed parallel child or profile",
        )


class Child:
    def __init__(
        self,
        profile: Path,
        design: str,
        origin: SaveOrigin | None,
        *,
        steam: Path,
        game_threads: int | None = 4,
        restore_random: bool = False,
        force_dx11: bool = True,
    ):
        self._setup(profile, design, origin)
        self.game_threads = game_threads
        self.restore_random = restore_random
        args = [
            "-applaunch",
            "281990",
            *_game_args(
                profile, design, origin, game_threads, restore_random=restore_random
            ),
        ]
        if force_dx11:
            args.append("-dx11")
        os.startfile(str(steam), arguments=subprocess.list2cmdline(args))
        self._bind(_wait_game(self.profile))

    def _setup(self, profile: Path, design: str, origin: SaveOrigin | None):
        self._group = ()
        self.run = profile.parent
        self.profile = profile
        self.design = design
        self.origin = origin
        self.base = None
        self.headless = True
        self.headless_memory = None
        self.asset_template = None
        self.shader_cache_data = None
        self._buf8 = ctypes.create_string_buffer(8)
        self._cnt = ctypes.c_size_t()

    def _bind(self, proc):
        self.created = proc.create_time()
        self.handle = _kernel32.OpenProcess(_ACCESS, False, proc.pid)
        if not self.handle:
            raise ctypes.WinError(ctypes.get_last_error())
        try:
            self.process = _SteamProcess(proc, self.handle)
            self.check(full=True)
        except BaseException:
            _kernel32.CloseHandle(self.handle)
            raise

    def check(self, *, full: bool = False):
        require(self.process.poll() is None, "Isolated game exited")
        if not full:
            return
        if self._group:
            _check_group(*self._group)
            return
        proc = game_process(self.profile, exe=EXE)
        require(
            proc.pid == self.process.pid
            and self.created == proc.create_time()
            and f"-userdir={self.profile}" in proc.cmdline(),
            "Changed native child",
        )

    def modules(self) -> int:
        self.check()
        handles = win32process.EnumProcessModules(self.handle)
        for mod in handles:
            if Path(win32process.GetModuleFileNameEx(self.handle, mod)) == EXE:
                self.base = int(mod)
                return self.base
        raise HeadlessError("Could not locate stellaris.exe base address")

    def read(self, address: int, size: int) -> bytes:
        buf = ctypes.create_string_buffer(size)
        ok = _kernel32.ReadProcessMemory(
            self.handle, ctypes.c_void_p(address), buf, size, ctypes.byref(self._cnt)
        )
        if not ok or self._cnt.value != size:
            raise HeadlessError(f"ReadProcessMemory failed at {address:#x} ({size}B)")
        return buf.raw

    def ptr(self, address: int) -> int:
        ok = _kernel32.ReadProcessMemory(
            self.handle,
            ctypes.c_void_p(address),
            self._buf8,
            8,
            ctypes.byref(self._cnt),
        )
        if not ok or self._cnt.value != 8:
            raise HeadlessError(f"Pointer read failed at {address:#x}")
        return int.from_bytes(self._buf8.raw, "little")

    def integer(self, address: int) -> int:
        return int.from_bytes(self.read(address, 4), "little")

    def private_bytes(self) -> int:
        return psutil.Process(self.process.pid).memory_info().private

    def close(self) -> str:
        try:
            if self.process.poll() is not None:
                return "window"
            try:
                self.process.wait(timeout=15)
                return "window"
            except subprocess.TimeoutExpired:
                pass
            hwnds = []

            def collect(hwnd, _):
                if win32process.GetWindowThreadProcessId(hwnd)[1] == self.process.pid:
                    hwnds.append(hwnd)

            win32gui.EnumWindows(collect, None)
            for hwnd in hwnds:
                win32gui.PostMessage(hwnd, 0x0010, 0, 0)
            try:
                self.process.wait(timeout=15)
                return "window"
            except subprocess.TimeoutExpired:
                self.process.terminate()
                self.process.wait(timeout=15)
                return "terminated"
        finally:
            if self.handle:
                _kernel32.CloseHandle(self.handle)
                self.handle = None


class _DirectChild(Child):
    """Additional isolated child launched under the Steam primary's writer lock."""

    def __init__(
        self,
        primary: Child,
        profile: Path,
        design: str,
        origin: SaveOrigin | None,
        *,
        game_threads: int | None = None,
        renderer: str = "-dx11",
    ):
        self._setup(profile, design, origin)
        self.game_threads = (
            primary.game_threads if game_threads is None else game_threads
        )
        self.restore_random = primary.restore_random
        primary.check(full=True)
        require(digest(EXE) == GAME_SHA, "Wrong Stellaris executable")
        self._direct = subprocess.Popen(
            [
                str(EXE),
                *_game_args(
                    profile,
                    design,
                    origin,
                    self.game_threads,
                    restore_random=self.restore_random,
                ),
                renderer,
            ],
            cwd=EXE.parent,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        self._group = (*(primary._group or (primary,)), self)
        try:
            proc = psutil.Process(self._direct.pid)
            require(
                self._direct.poll() is None and proc.ppid() == os.getpid(),
                "Lost direct child",
            )
            self._bind(proc)
        except BaseException:
            if self._direct.poll() is None:
                self._direct.terminate()
                self._direct.wait(timeout=15)
            raise


@contextmanager
def launch(
    design: str = "humans1_1",
    *,
    origin: SaveOrigin | None = None,
    light_assets: bool = True,
    game_threads: int | None = 4,
    restore_random: bool = False,
    headless_trim: bool = True,
    headless_catalog: bool = True,
    speed_mode: bool = True,
):
    """Launch the primary headless Steam child inside a fresh isolated profile."""
    if design == "random":
        design = choice(DESIGNS)
    require(design in DESIGNS, f"Unsupported vanilla empire: {design}")
    require(not origin or design == origin.design, "Origin empire mismatch")
    with exclusive():
        steam = _steam_client()
        run = BASE / "runs" / token_hex(8)
        require(run.resolve() == run, "Redirected native path")
        run.mkdir(parents=True)
        template = (
            graphics.cached_template(deferred_audio=True) if light_assets else None
        )
        profile = _profile(
            run, uncapped_fps=True, light_assets=light_assets, template=template
        )
        shader_data = shader_seed.load_verified_cache()
        shader_seed.stage_verified_cache(profile, preloaded=shader_data)
        with ExitStack() as stack:
            child = Child(
                profile,
                design,
                origin,
                steam=steam,
                game_threads=game_threads,
                restore_random=restore_random,
                force_dx11=True,
            )
            child.asset_template = template
            child.shader_cache_data = shader_data
            try:
                child.headless_memory = backend.attach(
                    stack,
                    child,
                    trim=headless_trim,
                    catalog=headless_catalog,
                    speed_mode=speed_mode,
                )
                yield child
            finally:
                reason = child.close()
                write_json(
                    run / "shutdown.json",
                    {"reason": reason, "exit": child.process.returncode},
                )


@contextmanager
def launch_extra(
    primary: Child,
    *,
    origin: SaveOrigin | None = None,
    light_assets: bool = True,
    game_threads: int | None = None,
    headless_trim: bool = True,
    headless_catalog: bool = True,
    speed_mode: bool = True,
):
    """Launch up to 3 additional headless children under the Steam primary's lock (max 4 total)."""
    previous = primary._group
    require(
        (not previous or previous[0] is primary) and len(previous) < 4,
        "Expected the Steam owner and at most four games",
    )
    run = BASE / "runs" / token_hex(8)
    require(run.resolve() == run, "Redirected native path")
    run.mkdir(parents=True)
    profile = _profile(
        run,
        uncapped_fps=True,
        light_assets=light_assets,
        template=primary.asset_template if light_assets else None,
    )
    preloaded = getattr(primary, "shader_cache_data", None)
    shader_seed.stage_verified_cache(
        profile, preloaded=preloaded if isinstance(preloaded, dict) else None
    )
    with ExitStack() as stack:
        extra = _DirectChild(
            primary,
            profile,
            primary.design,
            origin,
            game_threads=game_threads,
        )
        members = previous or (primary,)
        for child in members:
            child._group = (*members, extra)
        try:
            extra.headless_memory = backend.attach(
                stack,
                extra,
                trim=headless_trim,
                catalog=headless_catalog,
                speed_mode=speed_mode,
            )
            yield extra
        finally:
            try:
                reason = extra.close()
                extra._direct.wait(timeout=1)
                write_json(
                    run / "shutdown.json",
                    {"reason": reason, "exit": extra.process.returncode},
                )
            finally:
                for child in members:
                    child._group = previous


class HeadlessSession:
    """High-level controller for one running headless Stellaris instance."""

    def __init__(self, child: Child, binding):
        self.child = child
        self.binding = binding
        self.bridge = BridgeTransport(child)
        self.bridge.binding = binding

    def counters(self) -> dict[str, int]:
        return backend.counters(self.child.headless_memory)

    def read_state(self, *, mode: str = "fair") -> dict:
        return self.bridge.snap_state(self.binding, mode=mode)

    def read_fair(self) -> dict:
        return self.read_state(mode="fair")

    def read_economy(self) -> dict:
        return self.bridge.snap_economy(self.binding)

    def advance(
        self,
        days: int = 30,
        *,
        ticks_per_turn: int = 4,
        simulation_loop: bool = True,
        on_event: bool = False,
        on_month: bool = False,
    ) -> dict:
        with self.without_rendering(simulation_loop=simulation_loop):
            return self.bridge.run_until(
                self.binding,
                max_days=days,
                ticks_per_turn=ticks_per_turn,
                on_event=on_event,
                on_month=on_month,
            )

    def reload_save(self, save_path: Path | str) -> dict:
        src = Path(save_path).resolve(strict=True)
        expected = digest(src)
        name = f"hot_{token_hex(6)}.sav"
        dst = self.child.profile / "save games/native" / name
        shutil.copyfile(src, dst)
        require(digest(dst) == expected, "Save changed during staging")
        res = self.bridge.load_save(f"save games/native/{name}")
        self.binding = res["binding"]
        return res

    @contextmanager
    def without_rendering(self, *, simulation_loop: bool = True):
        stats = self.bridge.render_mode(
            self.binding, skip=True, simulation_loop=simulation_loop
        )
        try:
            yield stats
        finally:
            end = self.bridge.render_mode(
                self.binding, skip=False, simulation_loop=False
            )
            stats.update(end)

    def close(self):
        self.bridge.close()


class HeadlessPool:
    """Context manager launching 1..4 parallel headless sessions with ordered teardown."""

    def __init__(
        self,
        workers: int = 1,
        *,
        empire: str = "humans1_1",
        origin: SaveOrigin | None = None,
        light_assets: bool = True,
        game_threads: int = 4,
        restore_random: bool = False,
    ):
        require(1 <= workers <= 4, "workers must be 1..4")
        self.workers = workers
        self.empire = empire
        self.origin = origin
        self.light_assets = light_assets
        self.game_threads = game_threads
        self.restore_random = restore_random
        self._stack = ExitStack()
        self.sessions: list[HeadlessSession] = []
        self.cold_start_s: float = 0.0

    def __enter__(self) -> list[HeadlessSession]:
        t0 = perf_counter()
        children: list[Child] = []
        sessions: list[HeadlessSession | None] = [None] * self.workers

        def close_slot(idx: int):
            s = sessions[idx]
            if s is not None:
                sessions[idx] = None
                s.close()

        try:
            primary = self._stack.enter_context(
                launch(
                    self.empire,
                    origin=self.origin,
                    light_assets=self.light_assets,
                    game_threads=self.game_threads,
                    restore_random=self.restore_random,
                )
            )
            children.append(primary)
            self._stack.callback(close_slot, 0)
            for i in range(1, self.workers):
                extra = self._stack.enter_context(
                    launch_extra(
                        primary,
                        origin=self.origin,
                        light_assets=self.light_assets,
                        game_threads=self.game_threads,
                    )
                )
                children.append(extra)
                self._stack.callback(close_slot, i)

            probe = (
                backend.frame_probe
                if (self.origin is not None and self.restore_random)
                else None
            )

            def open_one(idx: int):
                c = children[idx]
                binding = opening(c, frame_probe=probe)
                sessions[idx] = HeadlessSession(c, binding)

            with ThreadPoolExecutor(max_workers=self.workers) as pool:
                list(pool.map(open_one, range(self.workers)))

            self.sessions = [s for s in sessions if s is not None]
            self.cold_start_s = perf_counter() - t0
            return self.sessions
        except BaseException:
            self._stack.close()
            raise

    def __exit__(self, exc_type, exc, tb):
        return self._stack.__exit__(exc_type, exc, tb)
