"""4.6.2 lightweight graphics overlay with SHA-verified local caching."""

import re
import shutil
import struct
from collections import Counter
from pathlib import Path
from zipfile import ZipFile

from .config import GAME, GAME_SHA, ROOT, digest, write_json
from .state import require

_SHAPES = re.compile(rb"\[\[\[mesh\0|\[\[\[\[skin\0")
_TRACK = b"!\x02sas\x01\0\0\0"
_MASK = re.compile(re.escape(_TRACK) + rb"([\x01-\x04])\0\0\0([tqs]{0,3})\0")
_STRIDE = {b"pf": 3, b"nf": 3, b"taf": 4, b"u0f": 2, b"u1f": 2, b"u2f": 2, b"u3f": 2}
_SKIN = {b"ixi": 4, b"wf": 4}
_SCENE = (
    "gfx/models/",
    "gfx/portraits/",
    "gfx/particles/",
    "gfx/event_pictures/",
    "gfx/worldgfx/",
)
_UI = ("gfx/interface/", "gfx/map/storms/", "gfx/loadingscreens/")


def _map_texture(header, size, fallback):
    if len(header) != 128 or not header.startswith(b"DDS "):
        return None
    length, flags, height, width, pitch, depth, levels = struct.unpack_from(
        "<7I", header, 4
    )
    caps = struct.unpack_from("<I", header, 112)[0]
    if length != 124 or depth or header[84:88] != b"DXT5":
        return None
    if not caps:
        return fallback
    if (
        caps != 0xFE00
        or levels
        or width != height
        or width % 4
        or flags != 0x81007
        or pitch != width * height
        or size != 128 + 6 * pitch
    ):
        return None
    return header[:12] + struct.pack("<3I", 4, 4, 16) + header[24:] + bytes(6 * 16)


def _mesh(data):
    if not data.startswith(b"@@b@!\x08pdxasset"):
        return None
    out = bytearray()
    last = 0
    for match in _SHAPES.finditer(data):
        i = match.end()
        skin = match[0].endswith(b"skin\0")
        strides = _SKIN if skin else _STRIDE
        fields = set()
        vertices = None
        while data[i : i + 1] == b"!":
            if i + 2 > len(data):
                return None
            x = i + 2 + data[i + 1]
            start = x + 5
            if start > len(data):
                return None
            name = data[i + 2 : x + 1]
            count = struct.unpack_from("<I", data, x + 1)[0]
            end = start + 4 * count
            if end > len(data) or name in fields:
                return None
            fields.add(name)
            if (skin and name == b"bonesi" and count == 1) or (
                not skin and name in (b"sfsf", b"boundingspheref")
            ):
                i = end
                continue
            if name == b"trii" and not skin and count >= 3 and count % 3 == 0:
                values = struct.pack("<3I", 0, 1, 2)
            elif name in strides:
                n, extra = divmod(count, strides[name])
                if extra or n < 3 or vertices not in (None, n):
                    return None
                vertices = n
                values = data[start : start + 12 * strides[name]]
            else:
                return None
            out.extend(data[last : x + 1])
            out.extend(struct.pack("<I", len(values) // 4))
            out.extend(values)
            i = last = end
        if not ({b"ixi", b"wf"} if skin else {b"pf", b"trii"}) <= fields:
            return None
    if not last:
        return None
    out.extend(data[last:])
    return bytes(out) if len(out) < len(data) else None


def _animation(data):
    meta, mark, samples = data.partition(b"[samples\0")
    if not samples or not meta.startswith(b"@@b@!\x08pdxasset"):
        return None
    for match in _MASK.finditer(meta):
        if match[1][0] != len(match[2]) + 1:
            return None
    clean, n = _MASK.subn(lambda _: _TRACK + b"\x01\0\0\0\0", meta)
    return clean + mark if n and n == meta.count(_TRACK) else None


def _sources(root, omit):
    if not omit:
        yield from root.rglob("*")
        return
    for directory, folders, files in root.walk():
        folders[:] = [
            name
            for name in folders
            if (directory / name).relative_to(GAME).as_posix().lower() + "/" not in omit
        ]
        for name in files:
            yield directory / name


def _build(out: Path, *, omit=()):
    root = GAME / "gfx"
    fallback = (root / "models/nodiffuse.dds").read_bytes()
    require(fallback.startswith(b"DDS "), "Invalid local placeholder texture")
    count = Counter()
    with ZipFile(out, "x") as archive:
        for f in _sources(root, omit):
            ext = f.suffix.lower()
            if ext not in {".dds", ".mesh", ".anim"}:
                continue
            path = f.relative_to(GAME).as_posix()
            if ext == ".dds":
                key = path.lower()
                if key.startswith(_UI):
                    minimum = 4096
                elif key.startswith(_SCENE) or key.startswith("gfx/map/"):
                    minimum = 32768
                else:
                    continue
                size = f.stat().st_size
                if size < minimum:
                    continue
                payload = fallback
                if key.startswith("gfx/map/") and not key.startswith(_UI):
                    with f.open("rb") as stream:
                        payload = _map_texture(stream.read(128), size, fallback)
            elif ext == ".mesh":
                payload = _mesh(f.read_bytes())
            else:
                payload = _animation(f.read_bytes())
            if payload:
                count[ext] += 1
                archive.writestr(path, payload)
    return count


def cached_template(*, cache_dir: Path | None = None, deferred_audio: bool = False):
    """Build once per verified GAME_SHA and reuse across launches."""
    base = ROOT / "work/native/cache" if cache_dir is None else cache_dir
    base.mkdir(parents=True, exist_ok=True)
    tag = "headless" if deferred_audio else "light"
    archive = base / f"headless_{tag}_{GAME_SHA[:16]}.zip"
    stamp = archive.with_suffix(".sha256")
    if archive.is_file() and stamp.is_file():
        expected = stamp.read_text("ascii").strip()
        if expected and digest(archive) == expected:
            return archive, expected
    tmp = archive.with_suffix(".tmp")
    if tmp.exists():
        tmp.unlink()
    _build(tmp)
    if deferred_audio:
        from . import deferred_audio as da

        with ZipFile(tmp, "a") as z:
            for name, payload, _ in da.definitions("lean"):
                z.writestr(name, payload)
    expected = digest(tmp)
    tmp.replace(archive)
    stamp.write_text(expected, encoding="ascii")
    return archive, expected


def install(profile: Path, *, template=None):
    """Install a verified private graphics overlay copy into an isolated profile."""
    out = profile / "mod/headless_assets.zip"
    if template is None:
        count = _build(out)
    else:
        source, expected = template
        with source.open("rb") as reader, out.open("xb") as writer:
            shutil.copyfileobj(reader, writer)
        require(digest(out) == expected, "Changed graphics template")
        with ZipFile(out) as archive:
            count = Counter(
                "." + name.rsplit(".", 1)[-1].lower() for name in archive.namelist()
            )
    require(
        all(count[k] for k in (".mesh", ".anim", ".dds")), "Incomplete graphics overlay"
    )
    (profile / "mod/headless_assets.mod").write_text(
        f'name="Headless Lightweight Assets"\narchive="{out.as_posix()}"\nsupported_version="4.6.*"\n',
        encoding="utf-8",
    )
    write_json(profile.parent / "light-assets.json", dict(count))
    return "mod/headless_assets.mod"
