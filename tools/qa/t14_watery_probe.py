#!/usr/bin/env python3
"""Watery stalled once in the chapter sweep -- reproduce or clear it.

Sweep 3 (host-driven) passed Cauldron Lake, Bright Falls and the Dark Place,
but on Watery the client reported in-world for a moment and then fell back to
a loading screen with its puppet unbound. This drives the same transition
twice in one session and records a 10 s timeline with frames, so a transient
is told apart from a repeatable failure.
Evidence: .omo/evidence/phase9/chapter-sweep/
"""
from __future__ import annotations

import json
import sys
import time
from contextlib import ExitStack
from pathlib import Path

from PIL import Image

ROOT = Path(r".")
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "refs" / "coop-anything" / "tools" / "bridge"))
sys.path.insert(0, str(ROOT / "refs" / "coop-anything" / "tools" / "gameslot"))

import run_phase2_tests as p2
import run_phase3_tests as p3
import run_coop_playtest_screenshots as pt
import aw2_coop_launcher as launcher
import gameslot

EVID = ROOT / ".omo" / "evidence" / "phase9" / "chapter-sweep"
EVID.mkdir(parents=True, exist_ok=True)


def peek(b) -> dict:
    try:
        _, lh = p3.exec_json(b, "lua.status")
        _, ph = p3.exec_json(b, "puppet.status")
    except Exception as exc:
        return {"err": str(exc)}
    return {"episode": ph.get("episode"), "in_world": ph.get("in_world"),
            "is_loading_level": lh.get("is_loading_level"),
            "puppet_bound": ph.get("puppet_bound"), "puppet_hidden": ph.get("puppet_hidden"),
            "pos": ph.get("local_pos")}


def main() -> int:
    host_dir = ROOT / "test_game_host"
    client_dir = ROOT / "test_game_client"
    host_inst = ROOT / "local" / "instances" / "t14_wat_host"
    client_inst = ROOT / "local" / "instances" / "t14_wat_client"
    p2.deploy_mod_to(host_dir)
    p2.deploy_mod_to(client_dir)
    p2.verify_original_manifest("pre_t14_wat")
    launcher.write_coop_ini(host_dir, transport="udp", role="host", port=27095, target="",
                            session_password="", partner_model="match", saga_outfit=0,
                            alan_outfit=0, auto_reconnect=True, debug_menu=False)
    launcher.write_coop_ini(client_dir, transport="udp", role="client", port=27095,
                            target="127.0.0.1:27095", session_password="", partner_model="match",
                            saga_outfit=0, alan_outfit=0, auto_reconnect=True, debug_menu=False)
    owner = f"t14_wat_{int(time.time())}"
    try:
        slots = p2.acquire_slots(owner=owner, slots=2, ttl=2400, wait=10)
    except Exception as exc:
        print(f"  [slot] {exc}; using 0,1", flush=True)
        slots = [0, 1]
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    proc_h = proc_c = None
    result: dict = {"runs": []}
    try:
        proc_h = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                    username="T14WatH", account_id="164090", extra_args=extra)
        with ExitStack() as stack:
            bh = stack.enter_context(p2.wait_bridge(host_inst / "bridge_endpoint.json", proc_h, timeout_s=120.0))
            proc_c = p2.launch_instance(client_dir, client_inst, slot=slots[1], owner=owner,
                                        username="T14WatC", account_id="164091", extra_args=extra)
            bc = stack.enter_context(p2.wait_bridge(client_inst / "bridge_endpoint.json", proc_c, timeout_s=120.0))
            print(f"  [net] host={p3.exec_json(bh, 'net.host udp 27095')[0]} "
                  f"join={p3.exec_json(bc, 'net.join udp 127.0.0.1:27095')[0]}", flush=True)
            time.sleep(3.0)
            hwnd_c = pt.find_aw2_hwnd(proc_c.pid)

            # boot to Cauldron Lake (host-driven)
            p3.exec_json(bh, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
            t0 = time.monotonic()
            while time.monotonic() - t0 < 420:
                c = peek(bc)
                if c.get("in_world") and c.get("episode") == "cauldronlake":
                    break
                time.sleep(5.0)
            print(f"  [boot] client={json.dumps(peek(bc))[:200]}", flush=True)

            for run in (1, 2):
                step = {"run": run, "samples": []}
                p3.try_eval_luau(
                    bh,
                    "nl_global_fact('missions/active_thread', 'return', 'persistent'); "
                    "nl_global_fact('missions/return', 12, 'persistent'); "
                    "nl_game_start_episode('watery', 'jp_010_watery_exploration'); return true",
                )
                t0 = time.monotonic()
                peak_in_world = False
                while time.monotonic() - t0 < 240:
                    c = peek(bc)
                    h = peek(bh)
                    row = {"t": round(time.monotonic() - t0, 1),
                           "client": {k: c.get(k) for k in ("episode", "in_world", "is_loading_level", "puppet_bound")},
                           "host": {k: h.get(k) for k in ("episode", "in_world")}}
                    step["samples"].append(row)
                    if c.get("in_world") and c.get("episode") == "watery":
                        peak_in_world = True
                    if peak_in_world and c.get("in_world") and not c.get("is_loading_level"):
                        # stay 30 s to see whether it holds
                        time.sleep(30.0)
                        c2 = peek(bc)
                        step["held"] = bool(c2.get("in_world"))
                        step["final"] = c2
                        break
                    if hwnd_c and abs(time.monotonic() - t0) % 60 < 6:
                        pt.capture_window_img(hwnd_c).resize((960, 540), Image.Resampling.LANCZOS).save(
                            EVID / f"watery_run{run}_t{int(time.monotonic()-t0)}.png")
                    time.sleep(10.0)
                step["completed"] = bool(step.get("held"))
                step["client_peak_in_world"] = peak_in_world
                result["runs"].append(step)
                print(f"  [watery run {run}] completed={step['completed']} held={step.get('held')} "
                      f"peak={peak_in_world} final={json.dumps(step.get('final'))[:200]}", flush=True)
                if not peak_in_world:
                    break

            (EVID / "watery_probe.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
            print("T14-WAT DONE", flush=True)
            return 0
    finally:
        for proc in (proc_h, proc_c):
            if proc is not None:
                try:
                    proc.terminate(); proc.wait(timeout=8)
                except Exception:
                    try: proc.kill()
                    except Exception: pass
        try:
            p2.verify_original_manifest("post_t14_wat")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        try:
            gameslot.release(owner=owner)
        except Exception:
            pass


if __name__ == "__main__":
    raise SystemExit(main())
