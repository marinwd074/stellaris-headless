"""Offline unit tests for stellaris-headless."""

import json
import struct
from contextlib import ExitStack
from pathlib import Path

import pytest

from stellaris_headless import backend, deferred_audio, launcher, shader_seed
from stellaris_headless.config import BASE, stamp
from stellaris_headless.state import HeadlessError


def test_stamp_calendar():
    assert stamp(0) == "2200.01.01"
    assert stamp(360) == "2201.01.01"
    assert stamp(359) == "2200.12.30"


def test_counters_decodes_backend_fields():
    buf = bytearray(2 << 10)
    struct.pack_into(
        "<27i", buf, 0, 1, 1, 1, 1, 1, 0, 10, 2, 3, 64, 0, 1, 5, 1, *([0] * 13)
    )
    struct.pack_into("<9i", buf, 128, 12, 34, 56, 78, 0, 1, 0, 0, 0)
    struct.pack_into("<i", buf, 43 * 4, 2)
    struct.pack_into("<9i", buf, 51 * 4, 7, 2, 0, 0, 0, 0, 0, 2, 0)
    data = backend.counters(buf)
    assert data["enabled"] == 1
    assert data["dummy"] == 1
    assert data["quit"] == 1
    assert data["trim_active"] == 1
    assert data["catalog_passes"] == 2
    assert data["reload_stage"] == 7
    assert data["rebound"] == 2


def test_attach_requires_dx11():
    class _FakeProc:
        args = ("-windowed",)
        pid = 1234

    class _FakeChild:
        run = BASE / "runs" / "0123456789abcdef"
        process = _FakeProc()

        def check(self, full=False):
            pass

    with ExitStack() as stack, pytest.raises(HeadlessError, match="-dx11"):
        backend.attach(stack, _FakeChild(), dll=Path("bridge.dll"))


def test_stage_verified_cache_and_preloaded_dict(tmp_path):
    runs = tmp_path / "runs"
    stem = "dx11_win32/vs_5_0/0123456789ABCDEF01234567"
    for sid in ("0000000000000001", "0000000000000002"):
        r = runs / sid
        (r / "profile/shadercache/dx11_win32/vs_5_0").mkdir(parents=True)
        (r / "shutdown.json").write_text(
            json.dumps({"reason": "window", "exit": 0}), encoding="utf-8"
        )
        (r / "profile/shadercache" / (stem + ".bin")).write_bytes(b"DXBCtestbin")
        (r / "profile/shadercache" / (stem + ".scache")).write_bytes(b"scachedata")
    p1 = tmp_path / "p1"
    p1.mkdir()
    assert shader_seed.stage_verified_cache(p1, runs_dir=runs) == 2
    assert (p1 / "shadercache" / (stem + ".bin")).read_bytes() == b"DXBCtestbin"

    preloaded = shader_seed.load_verified_cache(runs_dir=runs)
    p2 = tmp_path / "p2"
    p2.mkdir()
    assert shader_seed.stage_verified_cache(p2, preloaded=preloaded) == 2
    assert (p2 / "shadercache" / (stem + ".scache")).read_bytes() == b"scachedata"


def test_lazy_sounds_defers_file_backed_entries():
    raw = b'sound = {\n\tname = "s1"\n\tfile = "a.wav"\n\talways_load = yes\n}\n'
    out, changed = deferred_audio.lazy_sounds(raw)
    assert changed == 1
    assert b"always_load = no" in out


def test_pool_rejects_invalid_worker_count():
    with pytest.raises(HeadlessError, match=r"1\.\.4"):
        launcher.HeadlessPool(workers=5)
    with pytest.raises(HeadlessError, match=r"1\.\.4"):
        launcher.HeadlessPool(workers=0)
