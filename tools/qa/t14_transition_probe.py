#!/usr/bin/env python3
"""Where does a live co-op level transition stall?

The chapter sweep loaded Cauldron Lake fine and then hung on the move to
Bright Falls: both peers reported `episode=brightfalls` with `in_world=false`
and positions frozen at Cauldron Lake. This isolates the transition:

  A. both peers start in Bright Falls (known good)
  B. the client alone requests Cauldron Lake   -> does either peer complete?
  C. the host requests it too                  -> does a mutual request complete?
  D. if still stalled, `coop.set_mutation 1` on both (skip auto barrier ready)

Each step records episode / in_world / loading / is_loading_level for both
peers, so the failing side and the barrier's role are visible.
Evidence: .omo/evidence/phase9/transition-probe/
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
import aw2_coop_launcher as launcher
import gameslot

EVID = ROOT / ".omo" / "evidence" / "phase9" / "transition-probe"
EVID.mkdir(parents=True, exist_ok=True)


def main() -> int:
    result: dict = {"steps": []}
    host_dir = ROOT / "test_game_host"
    client_dir = ROOT / "test_game_client"
    host_inst = ROOT / "local" / "instances" / "t14_tr_host"
    client_inst = ROOT / "local" / "instances" / "t14_tr_client"

    p2.deploy_mod_to(host_dir)
    p2.deploy_mod_to(client_dir)
    p2.verify_original_manifest("pre_t14_tr")
    launcher.write_coop_ini(host_dir, transport="udp", role="host", port=27095, target="",
                            session_password="", partner_model="match", saga_outfit=0,
                            alan_outfit=0, auto_reconnect=True, debug_menu=False)
    launcher.write_coop_ini(client_dir, transport="udp", role="client", port=27095,
                            target="127.0.0.1:27095", session_password="", partner_model="match",
                            saga_outfit=0, alan_outfit=0, auto_reconnect=True, debug_menu=False)

    owner = f"t14_tr_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=2, ttl=3600, wait=300)
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    proc_h = proc_c = None

    def peek(b) -> dict:
        try:
            _, lh = p3.exec_json(b, "lua.status")
            _, ph = p3.exec_json(b, "puppet.status")
        except Exception as exc:
            return {"err": str(exc)}
        return {"episode": ph.get("episode"), "in_world": ph.get("in_world"),
                "loading": ph.get("loading"), "is_loading_level": lh.get("is_loading_level"),
                "ecs": ph.get("local_ecs_ready"), "pos": ph.get("local_pos"),
                "barrier": (lh.get("barrier_active") if isinstance(lh, dict) else None)}

    def watch(label: str, seconds: float, step: dict) -> dict:
        t0 = time.monotonic()
        rows = []
        done = False
        while time.monotonic() - t0 < seconds:
            c = peek(bc)
            h = peek(bh)
            rows.append({"t": round(time.monotonic() - t0, 1), "client": c, "host": h})
            print(f"    {label} t={rows[-1]['t']:.0f} client={json.dumps(c)[:170]} "
                  f"host={json.dumps(h)[:170]}", flush=True)
            if (c.get("in_world") is True and h.get("in_world") is True
                    and not c.get("is_loading_level") and not h.get("is_loading_level")):
                done = True
                break
            time.sleep(6.0)
        step["completed"] = done
        step["samples"] = rows[-1] if rows else {}
        step["duration_s"] = round(time.monotonic() - t0, 1)
        result["steps"].append(step)
        return step

    try:
        proc_h = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                    username="T14TrH", account_id="164090", extra_args=extra)
        with ExitStack() as stack:
            bh = stack.enter_context(p2.wait_bridge(host_inst / "bridge_endpoint.json", proc_h, timeout_s=120.0))
            proc_c = p2.launch_instance(client_dir, client_inst, slot=slots[1], owner=owner,
                                        username="T14TrC", account_id="164091", extra_args=extra)
            bc = stack.enter_context(p2.wait_bridge(client_inst / "bridge_endpoint.json", proc_c, timeout_s=120.0))
            print(f"  [net] host={p3.exec_json(bh, 'net.host udp 27095')[0]} "
                  f"join={p3.exec_json(bc, 'net.join udp 127.0.0.1:27095')[0]}", flush=True)
            time.sleep(3.0)

            # A. both directly to Bright Falls
            p3.exec_json(bc, "game.start_world gameworld brightfalls jp_010_front_of_diner 1")
            watch("A-client-BF", 420.0, {"step": "A client to Bright Falls"})
            p3.exec_json(bh, "game.start_world gameworld brightfalls jp_010_front_of_diner 1")
            watch("A-host-BF", 420.0, {"step": "A host to Bright Falls"})

            # B. client alone asks for Cauldron Lake
            p3.exec_json(bc, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
            watch("B-client-CL", 150.0, {"step": "B client alone to Cauldron Lake"})

            # C. host asks too
            p3.exec_json(bh, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
            watch("C-both-CL", 180.0, {"step": "C host also to Cauldron Lake"})

            # D. mutation twin: skip the auto barrier ready
            okc, rc = p3.exec_json(bc, "coop.set_mutation 1")
            okh, rh = p3.exec_json(bh, "coop.set_mutation 1")
            print(f"  [mut] client={okc} host={okh}", flush=True)
            watch("D-mut-CL", 150.0, {"step": "D barrier mutation on, both to Cauldron Lake",
                                      "mut": {"client": rc, "host": rh}})

            (EVID / "transition_probe.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
            print("T14-TR DONE", flush=True)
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
            p2.verify_original_manifest("post_t14_tr")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        gameslot.release(owner=owner)


if __name__ == "__main__":
    raise SystemExit(main())
