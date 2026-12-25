"""Command-line entry point: python -m stellaris_headless {build|prepare-cache|smoke}."""

import argparse
import json
from concurrent.futures import ThreadPoolExecutor
from time import perf_counter

from .bridge import ensure_bridge_dll
from .graphics import cached_template
from .launcher import DESIGNS, HeadlessPool, SaveOrigin


def _cmd_build(_args):
    dll = ensure_bridge_dll()
    print(json.dumps({"dll": str(dll), "bytes": dll.stat().st_size}, indent=2))


def _cmd_prepare_cache(args):
    t0 = perf_counter()
    path, sha = cached_template(deferred_audio=not args.keep_audio)
    print(
        json.dumps(
            {
                "archive": str(path),
                "sha256": sha,
                "bytes": path.stat().st_size,
                "seconds": round(perf_counter() - t0, 3),
            },
            indent=2,
        )
    )


def _cmd_smoke(args):
    origin = (
        SaveOrigin.from_file(args.save, design=args.empire)
        if args.save is not None
        else None
    )
    pool = HeadlessPool(
        workers=args.workers,
        empire=args.empire,
        origin=origin,
        light_assets=not args.full_assets,
        game_threads=args.game_threads,
        restore_random=args.restore_random,
    )
    with pool as sessions:
        t_sim = perf_counter()

        def step(idx: int):
            s = sessions[idx]
            t0 = perf_counter()
            before = s.read_state()["date"]
            adv = s.advance(
                args.days,
                ticks_per_turn=args.ticks_per_turn,
                simulation_loop=True,
            )
            after = s.read_state()["date"]
            be = s.counters()
            return {
                "worker": idx,
                "pid": s.child.process.pid,
                "before": before,
                "after": after,
                "days_advanced": adv.get("days_advanced"),
                "seconds": round(perf_counter() - t0, 2),
                "private_mib": round(s.child.private_bytes() / 2**20, 1),
                "backend_ok": be["enabled"] == 1
                and be["dummy"] == 1
                and be["unsupported"] == 0,
            }

        with ThreadPoolExecutor(max_workers=len(sessions)) as ex:
            rows = list(ex.map(step, range(len(sessions))))
        sim_s = round(perf_counter() - t_sim, 2)
    print(
        json.dumps(
            {
                "workers": args.workers,
                "cold_start_s": round(pool.cold_start_s, 2),
                "sim_wall_s": sim_s,
                "runs": rows,
            },
            indent=2,
        )
    )


def main(argv=None):
    parser = argparse.ArgumentParser(prog="python -m stellaris_headless")
    sub = parser.add_subparsers(dest="command", required=True)

    p_build = sub.add_parser("build", help="Compile static work/native/bridge.dll")
    p_build.set_defaults(func=_cmd_build)

    p_cache = sub.add_parser(
        "prepare-cache",
        help="Build and cache the light graphics + deferred audio overlay",
    )
    p_cache.add_argument("--keep-audio", action="store_true")
    p_cache.set_defaults(func=_cmd_prepare_cache)

    p_smoke = sub.add_parser(
        "smoke", help="Launch 1..4 headless instances and advance N in-game days"
    )
    p_smoke.add_argument("--workers", type=int, choices=range(1, 5), default=1)
    p_smoke.add_argument("--empire", choices=["random", *DESIGNS], default="humans1_1")
    p_smoke.add_argument("--save", help="Optional .sav file to boot into")
    p_smoke.add_argument("--days", type=int, default=360)
    p_smoke.add_argument("--ticks-per-turn", type=int, choices=range(1, 9), default=4)
    p_smoke.add_argument("--game-threads", type=int, default=4)
    p_smoke.add_argument("--restore-random", action="store_true")
    p_smoke.add_argument("--full-assets", action="store_true")
    p_smoke.set_defaults(func=_cmd_smoke)

    args = parser.parse_args(argv)
    args.func(args)


if __name__ == "__main__":
    main()
