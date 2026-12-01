#!/usr/bin/env python3
"""Why does TAB open the Mind Place in some sessions and not others?

Yesterday's cycles run opened it 4/4 on the client; every later session
(host-driven boot) answered no to three TAB presses. The one structural
difference is how the client's world began: the cycles run booted the client
with its OWN `game.start_world` (client-first), the later runs had the client
follow the host's world change.

This boots the pair client-first exactly as the cycles run did, then presses
TAB on the client, then (if it opened) closes it and repeats once. Read only
apart from input.
Evidence: .omo/evidence/phase9/play-slice/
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

EVID = ROOT / ".omo" / "evidence" / "phase9" / "play-slice"
EVID.mkdir(parents=True, exist_ok=True)


def press_tab(b) -> None:
    p3.try_eval_luau(b, "nl_input_simulate_focus(true); nl_input_pc_mode(true); "
                        "nl_input_simulate_press('KEY_TAB'); return true")
    time.sleep(0.25)
    p3.try_eval_luau(b, "nl_input_simulate_release('KEY_TAB'); return true")


def main() -> int:
    host_dir = ROOT / "test_game_host"
    client_dir = ROOT / "test_game_client"
    host_inst = ROOT / "local" / "instances" / "t14_gate_host"
    client_inst = ROOT / "local" / "instances" / "t14_gate_client"
    p2.deploy_mod_to(host_dir)
    p2.deploy_mod_to(client_dir)
    p2.verify_original_manifest("pre_t14_gate")
    launcher.write_coop_ini(host_dir, transport="udp", role="host", port=27095, target="",
                            session_password="", partner_model="match", saga_outfit=0,
                            alan_outfit=0, auto_reconnect=True, debug_menu=False)
    launcher.write_coop_ini(client_dir, transport="udp", role="client", port=27095,
                            target="127.0.0.1:27095", session_password="", partner_model="match",
                            saga_outfit=0, alan_outfit=0, auto_reconnect=True, debug_menu=False)
    owner = f"t14_gate_{int(time.time())}"
    try:
        slots = p2.acquire_slots(owner=owner, slots=2, ttl=2400, wait=10)
    except Exception as exc:
        print(f"  [slot] {exc}; using 0,1", flush=True)
        slots = [0, 1]
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    proc_h = proc_c = None
    result: dict = {"rounds": []}

    def peek(b) -> dict:
        _, ph = p3.exec_json(b, "puppet.status")
        return {"in_world": bool(ph.get("in_world")), "episode": ph.get("episode"),
                "in_cs": bool(ph.get("local_in_character_space"))}

    def wait_in_world(b, ep: str, budget: float) -> bool:
        t0 = time.monotonic()
        while time.monotonic() - t0 < budget:
            s = peek(b)
            if s["in_world"] and s["episode"] == ep:
                return True
            time.sleep(4.0)
        return False

    try:
        proc_h = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                    username="T14GateH", account_id="164090", extra_args=extra)
        with ExitStack() as stack:
            bh = stack.enter_context(p2.wait_bridge(host_inst / "bridge_endpoint.json", proc_h, timeout_s=120.0))
            proc_c = p2.launch_instance(client_dir, client_inst, slot=slots[1], owner=owner,
                                        username="T14GateC", account_id="164091", extra_args=extra)
            bc = stack.enter_context(p2.wait_bridge(client_inst / "bridge_endpoint.json", proc_c, timeout_s=120.0))
            print(f"  [net] host={p3.exec_json(bh, 'net.host udp 27095')[0]} "
                  f"join={p3.exec_json(bc, 'net.join udp 127.0.0.1:27095')[0]}", flush=True)
            time.sleep(3.0)
            # client first, exactly like the cycles run
            p3.exec_json(bc, "game.start_world gameworld brightfalls jp_010_front_of_diner 1")
            okc = wait_in_world(bc, "brightfalls", 480)
            p3.exec_json(bh, "game.start_world gameworld brightfalls jp_010_front_of_diner 1")
            okh = wait_in_world(bh, "brightfalls", 480)
            print(f"  [boot client-first] client={okc} host={okh}", flush=True)
            time.sleep(4.0)

            for attempt in range(1, 3):
                press_tab(bc)
                entered = False
                for _ in range(12):
                    time.sleep(1.5)
                    if peek(bc)["in_cs"]:
                        entered = True
                        break
                row = {"attempt": attempt, "entered": entered}
                if entered:
                    time.sleep(2.0)
                    press_tab(bc)
                    for _ in range(12):
                        time.sleep(1.5)
                        if not peek(bc)["in_cs"]:
                            row["exited"] = True
                            break
                    else:
                        row["exited"] = False
                result["rounds"].append(row)
                print(f"  [tab {attempt}] {json.dumps(row)}", flush=True)
                if not entered:
                    break
                time.sleep(3.0)

            (EVID / "mindplace_gate.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
            print("T14-GATE DONE", flush=True)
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
            p2.verify_original_manifest("post_t14_gate")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        try:
            gameslot.release(owner=owner)
        except Exception:
            pass


if __name__ == "__main__":
    raise SystemExit(main())
