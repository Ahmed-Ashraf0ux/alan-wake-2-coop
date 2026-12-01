#!/usr/bin/env python3
"""Is an in-session episode change broken by the game or only in co-op?

Single instance, no session. Start in Cauldron Lake, then try each of the
game's own ways to move to Bright Falls and poll for completion:

  1. nl_game_start_episode('brightfalls', jp)   (mission start, the game's path)
  2. game.start_world gameworld brightfalls jp  (main-menu command)

If either completes solo but stalls with a peer connected, the stall is ours.
Evidence: .omo/evidence/phase9/episode-solo/
"""
from __future__ import annotations

import json
import sys
import time
from contextlib import ExitStack
from pathlib import Path

ROOT = Path(r".")
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "refs" / "coop-anything" / "tools" / "bridge"))
sys.path.insert(0, str(ROOT / "refs" / "coop-anything" / "tools" / "gameslot"))

import run_phase2_tests as p2
import run_phase3_tests as p3
import gameslot

EVID = ROOT / ".omo" / "evidence" / "phase9" / "episode-solo"
EVID.mkdir(parents=True, exist_ok=True)


def peek(b) -> dict:
    try:
        _, lh = p3.exec_json(b, "lua.status")
        _, ph = p3.exec_json(b, "puppet.status")
    except Exception as exc:
        return {"err": str(exc)}
    return {"episode": ph.get("episode"), "world": ph.get("world"),
            "in_world": ph.get("in_world"), "loading": ph.get("loading"),
            "is_loading_level": lh.get("is_loading_level"), "pos": ph.get("local_pos")}


def wait_for(b, ep: str, seconds: float, label: str) -> dict:
    t0 = time.monotonic()
    last = {}
    while time.monotonic() - t0 < seconds:
        last = peek(b)
        print(f"  {label} t={time.monotonic()-t0:.0f} {json.dumps(last)[:220]}", flush=True)
        if last.get("episode") == ep and last.get("in_world") is True and not last.get("is_loading_level"):
            last["completed"] = True
            return last
        time.sleep(6.0)
    last["completed"] = False
    return last


def main() -> int:
    host_dir = ROOT / "test_game_host"
    host_inst = ROOT / "local" / "instances" / "t14_solo_host"
    p2.deploy_mod_to(host_dir)
    p2.verify_original_manifest("pre_t14_solo")
    owner = f"t14_solo_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=1, ttl=2400, wait=300)
    proc = None
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    result: dict = {"steps": []}
    try:
        proc = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                  username="T14Solo", account_id="164090", extra_args=extra)
        with ExitStack() as stack:
            b = stack.enter_context(p2.wait_bridge(host_inst / "bridge_endpoint.json", proc, timeout_s=120.0))
            p3.exec_json(b, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
            first = wait_for(b, "cauldronlake", 600.0, "boot-CL")
            result["steps"].append({"step": "boot cauldronlake", **first})

            # 1. the game's own mission start
            p3.try_eval_luau(
                b,
                "nl_global_fact('missions/active_thread', 'return', 'persistent'); "
                "nl_global_fact('missions/return', 12, 'persistent'); "
                "nl_game_start_episode('brightfalls', 'jp_010_front_of_diner'); return true",
            )
            r1 = wait_for(b, "brightfalls", 300.0, "episode-BF")
            result["steps"].append({"step": "nl_game_start_episode brightfalls", **r1})

            if not r1.get("completed"):
                p3.exec_json(b, "game.start_world gameworld brightfalls jp_010_front_of_diner 1")
                r2 = wait_for(b, "brightfalls", 300.0, "world-BF")
                result["steps"].append({"step": "game.start_world brightfalls", **r2})

            (EVID / "episode_solo.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
            print("T14-SOLO DONE", flush=True)
            return 0
    finally:
        if proc is not None:
            try:
                proc.terminate(); proc.wait(timeout=8)
            except Exception:
                try: proc.kill()
                except Exception: pass
        try:
            p2.verify_original_manifest("post_t14_solo")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        gameslot.release(owner=owner)


if __name__ == "__main__":
    raise SystemExit(main())
