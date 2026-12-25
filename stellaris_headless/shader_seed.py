"""Reuse only identical, paired DX11 shader files from two completed local runs."""

import json
import re
from hashlib import sha256
from pathlib import Path
from time import perf_counter

from .config import BASE, GAME_SHA
from .state import require

_SHADER = re.compile(r"dx11_win32/[pv]s_5_0/[0-9A-F]{24}")


def _source(session: str):
    require(re.fullmatch("[0-9a-f]{16}", session), "Invalid cache source")
    run = BASE / "runs" / session
    folder = run / "profile/shadercache"
    require(folder.resolve() == folder and folder.is_dir(), "Invalid shader directory")
    pack = json.loads((run / "startup-pack.json").read_bytes())
    require(
        pack["mode"] == "light"
        and pack["game_sha"] == GAME_SHA
        and not pack.get("seed")
        and json.loads((run / "shutdown.json").read_bytes())
        == {"reason": "window", "exit": 0},
        "Expected a clean cold light-assets run",
    )
    return folder


def _pair(folder: Path, stem: str):
    files = [folder / (stem + ext) for ext in (".bin", ".scache")]
    if not all(p.is_file() for p in files):
        return None
    for p in files:
        require(
            p.resolve() == p and p.stat().st_nlink == 1 and p.stat().st_size <= 2**20,
            "Unsafe shader cache",
        )
    data = tuple(p.read_bytes() for p in files)
    require(data[0].startswith(b"DXBC") and data[1], "Unknown shader format")
    return data


def _collect_pair_dirs(left: Path, right: Path) -> dict[str, bytes]:
    result = {}
    for file in sorted(left.rglob("*.bin")):
        stem = file.relative_to(left).with_suffix("").as_posix()
        if not _SHADER.fullmatch(stem):
            continue
        data = _pair(left, stem)
        if not data or data != _pair(right, stem):
            continue
        for ext, payload in zip((".bin", ".scache"), data, strict=True):
            result[stem + ext] = payload
    return result


def collect(sessions):
    require(
        len(sessions) == 2 and sessions[0] != sessions[1],
        "Two independent cache sources required",
    )
    left, right = map(_source, sessions)
    result = _collect_pair_dirs(left, right)
    fingerprint = sha256()
    for name, payload in result.items():
        fingerprint.update(name.encode() + sha256(payload).digest())
    require(result, "No identical shader pairs")
    return result, {
        "sessions": list(sessions),
        "files": len(result),
        "sha256": fingerprint.hexdigest(),
    }


def stage(profile: Path, seed: dict) -> float:
    started = perf_counter()
    dest = profile / "shadercache"
    require(dest.resolve() == dest and not dest.exists(), "Expected a new shader cache")
    files, actual = collect(seed["sessions"])
    require(actual == seed, "Changed shader seed")
    dest.mkdir()
    for name, data in files.items():
        p = dest / name
        p.parent.mkdir(parents=True, exist_ok=True)
        with p.open("xb") as stream:
            stream.write(data)
    return perf_counter() - started


def load_verified_cache(*, runs_dir: Path | None = None, max_scan: int = 16):
    """Load DX11 shader pairs verified identical across two recent clean local runs."""
    runs = BASE / "runs" if runs_dir is None else runs_dir
    if not runs.is_dir():
        return {}
    candidates = []
    for run in sorted(runs.iterdir(), key=lambda p: p.stat().st_mtime, reverse=True):
        if len(candidates) >= max_scan:
            break
        if not re.fullmatch("[0-9a-f]{16}", run.name):
            continue
        shut = run / "shutdown.json"
        cache = run / "profile/shadercache"
        if not (shut.is_file() and cache.is_dir()):
            continue
        try:
            meta = json.loads(shut.read_bytes())
        except (OSError, ValueError):
            continue
        if meta != {"reason": "window", "exit": 0}:
            continue
        if any(cache.rglob("*.bin")):
            candidates.append(cache)
        if len(candidates) >= 2:
            files = _collect_pair_dirs(candidates[-2], candidates[-1])
            if files:
                return files
    return {}


def stage_verified_cache(
    profile: Path,
    *,
    runs_dir: Path | None = None,
    max_scan: int = 16,
    preloaded: dict[str, bytes] | None = None,
) -> int:
    """Copy DX11 shaders verified identical across two recent clean local runs."""
    dest = profile / "shadercache"
    if dest.exists():
        return 0
    files = (
        preloaded
        if preloaded is not None
        else load_verified_cache(runs_dir=runs_dir, max_scan=max_scan)
    )
    if not files:
        return 0
    dest.mkdir()
    for name, data in files.items():
        p = dest / name
        p.parent.mkdir(parents=True, exist_ok=True)
        with p.open("xb") as stream:
            stream.write(data)
    return len(files)
