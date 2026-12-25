"""Paths, verified 4.6.2 binary hash, calendar helpers, and process guards."""

import json
import os
from hashlib import file_digest
from pathlib import Path

import psutil

from .state import require

ROOT = Path(__file__).resolve().parents[1]
BASE = ROOT / "work/native"
GAME_SHA = "acacab222b23eac42b350ce6f0eb951b036cde3c6f282625dee33b2b3e710f38"


def _detect_game_dir() -> Path:
    env = os.environ.get("STELLARIS_GAME_DIR")
    if env:
        return Path(env)
    for cand in (
        Path(r"D:\SteamLibrary\steamapps\common\Stellaris"),
        Path(r"C:\Program Files (x86)\Steam\steamapps\common\Stellaris"),
    ):
        if (cand / "stellaris.exe").is_file():
            return cand
    return Path(r"D:\SteamLibrary\steamapps\common\Stellaris")


GAME = _detect_game_dir()
EXE = GAME / "stellaris.exe"

SETTINGS = """language="l_english"
graphics={ size={ x=1280 y=720 } gui_scale=1.000000 fullScreen=no borderless=no refreshCap=60 }
master_volume=0.000000
tutorial=0
galaxy_config_sp={ template="tiny" }
"""

AREAS = ("physics", "society", "engineering")
RESOURCES = (
    "energy",
    "minerals",
    "food",
    "physics_research",
    "society_research",
    "engineering_research",
    "influence",
    "unity",
    "consumer_goods",
    "alloys",
    "trade",
    "volatile_motes",
    "exotic_gases",
    "rare_crystals",
    "sr_living_metal",
    "sr_zro",
    "sr_dark_matter",
    "nanites",
    "minor_artifacts",
    "astral_threads",
)


def digest(path: Path) -> str:
    with path.open("rb") as f:
        return file_digest(f, "sha256").hexdigest()


def write_json(path: Path, value) -> None:
    path.write_text(json.dumps(value, indent=2, ensure_ascii=False), encoding="utf-8")


def stamp(n: int) -> str:
    year, within = divmod(n, 360)
    month, offset = divmod(within, 30)
    return f"{2200 + year}.{1 + month:02d}.{1 + offset:02d}"


def games():
    return [
        p
        for p in psutil.process_iter(["name"])
        if (p.info["name"] or "").lower() == "stellaris.exe"
    ]


def game_process(profile: Path, *, exe: Path | None = None):
    running = games()
    require(len(running) == 1, "Need exactly one isolated Stellaris process")
    process = running[0]
    require(
        Path(process.exe()) == (exe or EXE)
        and [a for a in process.cmdline() if a.lower().startswith("-userdir")]
        == [f"-userdir={profile}"],
        "Wrong game or profile",
    )
    return process
