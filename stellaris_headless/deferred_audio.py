"""Derive narrowly scoped sound load hints (always_load = no) from installed assets."""

import re

from .config import GAME
from .state import require

_SOUND = re.compile(rb"(?im)^([ \t]*sound\s*=\s*\{)([^{}]*)(\})")
_FILE = re.compile(rb"(?im)^[ \t]*file[ \t]*=")
_FLAG = re.compile(rb"(?im)^([ \t]*always_load[ \t]*=[ \t]*)(yes|no)\b")


def lazy_sounds(source: bytes):
    """Leave every sound reference, group and nested effect untouched."""
    changed = 0

    def defer(m):
        nonlocal changed
        body = m[2]
        if not _FILE.search(body):
            return m[0]
        if _FLAG.search(body):
            replacement = _FLAG.sub(rb"\g<1>no", body)
        elif b"always_load" in body.lower():
            return m[0]
        else:
            replacement = b"\n\talways_load = no" + body
        changed += body != replacement
        return m[1] + replacement + m[3]

    output = _SOUND.sub(defer, source)
    return output, changed


def definitions(mode: str):
    if mode not in {"lazy", "lean"}:
        return
    folder = GAME / "sound"
    for file in sorted(folder.rglob("*.asset")):
        require(file.resolve() == file and file.is_file(), "Redirected asset")
        data = file.read_bytes()
        output, count = lazy_sounds(data)
        if output != data:
            yield file.relative_to(GAME).as_posix(), output, count
