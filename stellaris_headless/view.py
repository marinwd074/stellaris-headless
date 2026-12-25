"""Read-only world binding, clock, research deck, and opening readiness checks."""

import re
from dataclasses import dataclass
from time import monotonic, sleep

from .config import AREAS, stamp
from .state import HeadlessError, require

DAY_ONE = 62808000


def identifier(child, record: int) -> str:
    address = record + 0x20
    n, cap = child.ptr(address + 16), child.ptr(address + 24)
    require(0 < n <= cap <= 4096 and n <= 256, "Invalid definition name length")
    data = child.read(address if cap < 16 else child.ptr(address), n)
    require(re.fullmatch(rb"[A-Za-z0-9_.-]+", data), "Invalid definition name")
    return data.decode("ascii")


def world(child):
    game = child.ptr(child.base + 0x3359B98)
    app = child.ptr(child.base + 0x335A3D8)
    db = child.ptr(child.base + 0x335A1E8)
    require(game and app and db and child.integer(db + 0x20) > 0, "No player world")
    country = child.ptr(child.ptr(db + 0x18) + 8)
    require(
        country
        and child.integer(country + 0x20) == 0
        and child.ptr(country + 0x1AB0) == country,
        "Wrong country or research owner",
    )
    return game, app, db, country


def clock(child, binding):
    game, app, _, _ = binding
    require(world(child) == binding, "Native world changed")
    raw = child.integer(game + 0xC0)
    speed = child.integer(app + 0x590)
    paused, locked = child.read(app + 0x594, 2)
    require(
        raw >= DAY_ONE
        and (raw - DAY_ONE) % 24 == 0
        and 0 <= speed <= 5
        and paused in (0, 1)
        and locked in (0, 1),
        "Unrecognized native clock",
    )
    return {
        "date": stamp((raw - DAY_ONE) // 24),
        "raw": raw,
        "speed": speed,
        "paused": bool(paused),
        "locked": bool(locked),
    }


@dataclass(frozen=True)
class Field:
    array: int
    options: tuple
    queued: int
    auto: bool
    active: str | None

    @property
    def keys(self):
        return [key for key, _ in self.options]


def research(child, binding):
    source = binding[3] + 0x1AA0
    flags = child.read(source + 8, 1)[0]
    fields = {}
    for j, area in enumerate(AREAS):
        offset = source + 24 * j
        array = child.ptr(offset + 0x110)
        count = child.integer(offset + 0x11C)
        queued = child.integer(offset + 0x5C)
        require(
            0 <= count <= 128 and 0 <= queued <= 64, "Invalid player research vectors"
        )
        options = []
        for k in range(count):
            item = child.ptr(array + 8 * k)
            name = identifier(child, item)
            require(name.startswith("tech_"), "Unexpected research definition")
            options.append((name, item))
        require(len(dict(options)) == count, "Duplicate technology in one field")
        active = None
        if queued:
            head = child.ptr(offset + 0x50)
            definition = child.ptr(head + 0x18)
            if definition and definition != child.ptr(child.base + 0x3358040):
                active = identifier(child, definition)
        fields[area] = Field(
            array, tuple(options), queued, bool(flags & 1 << j), active
        )
    return fields


def opening(child, *, frame_probe=None, timing=None):
    """Wait until the game reaches a stable paused opening frame."""
    log = child.profile / "logs/game.log"
    resuming = child.origin is not None
    stable_seconds, minimum_wait = (8, 14) if resuming else (4, 8)
    if frame_probe is not None:
        require(resuming and child.restore_random, "Frame probe requires a seeded save")
        stable_seconds, minimum_wait = 0.75, 0
    marker = "Game Version:" if resuming else "Generating World!"
    expected = child.origin.date if resuming else "2200.01.01"
    started = monotonic()
    deadline = started + 240
    previous, stable, first = None, 0, None
    last_frame, count = None, 0
    while monotonic() < deadline:
        sleep(0.05 if frame_probe is not None else 0.5)
        child.check()
        if not log.is_file() or marker not in log.read_text(
            "utf-8-sig", errors="replace"
        ):
            continue
        if first is None:
            first = monotonic()
            child.modules()
        try:
            binding = world(child)
            info = clock(child, binding)
            fields = research(child, binding)
            frame = frame_probe(child, binding) if frame_probe is not None else None
        except HeadlessError:
            previous = None
            continue
        if resuming and expected and info["date"] != expected:
            previous = None
            continue
        if not resuming:
            require(info["date"] == expected, "Game date changed during startup")
        if (
            not info["paused"]
            or info["locked"]
            or not all(f.options or (resuming and f.queued) for f in fields.values())
        ):
            previous = None
            continue
        if timing is not None:
            timing.setdefault("first_paused", monotonic() - started)
        observation = (binding, info, fields, frame[:2] if frame_probe else None)
        if observation != previous:
            stable, previous = monotonic(), observation
            last_frame, count = None, 0
        if frame_probe is not None:
            current = frame[2]
            if current is None:
                if timing is not None:
                    timing["busy"] = timing.get("busy", 0) + 1
                continue
            if last_frame is not None and current < last_frame:
                previous = None
                continue
            if current != last_frame:
                last_frame, count = current, count + 1
            if count < 3:
                continue
        if (
            monotonic() - stable >= stable_seconds
            and monotonic() - first >= minimum_wait
        ):
            child.modules()
            if timing is not None:
                timing.update(
                    valid_frames=count,
                    stable_seconds=monotonic() - stable,
                    elapsed=monotonic() - started,
                )
            return binding
    raise HeadlessError("Did not get a stable paused player opening")
