#!/usr/bin/env python3
"""Does the guest keep its Mind Place after following the host into a new chapter?

Measured so far:
  * client boots a world from the MAIN MENU -> TAB opens/closes the Mind Place
    (4/4 in the cycles run, 2/2 in the gate run)
  * client follows the host in-game, or starts a world in-game -> TAB does
    nothing (3 sessions, including one where the client re-issued its own
    start as an in-game call, method `nl_game_start_world`)

The product question: a guest joins at a menu-booted level (Mind Place works),
then the host advances a chapter and the guest follows in-game. Does the guest
still have a Mind Place?

Steps: client boots Bright Falls from the menu -> TAB (expect works) -> host
moves to Watery with `nl_game_start_episode` and the client follows -> TAB on
the client. Evidence: .omo/evidence/phase9/play-slice/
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
    host_inst = ROOT / "local" / "instances" / "t14_af_host"
    client_inst = ROOT / "local" / "instances" / "t14_af_client"
    p2.deploy_mod_to(host_dir)
    p2.deploy_mod_to(client_dir)
    p2.verify_original_manifest("pre_t14_af")
    launcher.write_coop_ini(host_dir, transport="udp", role="host", port=27095, target="",
                            session_password="", partner_model="match", saga_outfit=0,
                            alan_outfit=0, auto_reconnect=True, debug_menu=False)
    launcher.write_coop_ini(client_dir, transport="udp", role="client", port=27095,
                            target="127.0.0.1:27095", session_password="", partner_model="match",
                            saga_outfit=0, alan_outfit=0, auto_reconnect=True, debug_menu=False)
    owner = f"t14_af_{int(time.time())}"
    try:
        slots = p2.acquire_slots(owner=owner, slots=2, ttl=3000, wait=10)
    except Exception as exc:
        print(f"  [slot] {exc}; using 0,1", flush=True)
        slots = [0, 1]
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    proc_h = proc_c = None
    result: dict = {}

    def peek(b) -> dict:
        try:
            _, ph = p3.exec_json(b, "puppet.status")
        except Exception as exc:
            return {"in_world": False, "episode": None, "in_cs": False, "err": str(exc)[:120]}
        return {"in_world": bool(ph.get("in_world")), "episode": ph.get("episode"),
                "in_cs": bool(ph.get("local_in_character_space"))}

    def wait_ep(b, ep: str, budget: float) -> bool:
        t0 = time.monotonic()
        while time.monotonic() - t0 < budget:
            s = peek(b)
            if s["in_world"] and s["episode"] == ep:
                return True
            time.sleep(4.0)
        return False

    def tab_roundtrip(b, label: str) -> dict:
        try:
            press_tab(b)
        except Exception as exc:
            print(f"  [{label}] press failed: {str(exc)[:120]}", flush=True)
            return {"entered": False, "exited": None, "press_error": str(exc)[:200]}
        entered = False
        for _ in range(12):
            time.sleep(1.5)
            if peek(b)["in_cs"]:
                entered = True
                break
        exited = None
        if entered:
            time.sleep(2.0)
            press_tab(b)
            exited = False
            for _ in range(12):
                time.sleep(1.5)
                if not peek(b)["in_cs"]:
                    exited = True
                    break
        print(f"  [{label}] entered={entered} exited={exited}", flush=True)
        return {"entered": entered, "exited": exited}

    try:
        proc_h = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                    username="T14AfH", account_id="164090", extra_args=extra)
        with ExitStack() as stack:
            bh = stack.enter_context(p2.wait_bridge(host_inst / "bridge_endpoint.json", proc_h, timeout_s=120.0))
            proc_c = p2.launch_instance(client_dir, client_inst, slot=slots[1], owner=owner,
                                        username="T14AfC", account_id="164091", extra_args=extra)
            bc = stack.enter_context(p2.wait_bridge(client_inst / "bridge_endpoint.json", proc_c, timeout_s=120.0))
            print(f"  [net] host={p3.exec_json(bh, 'net.host udp 27095')[0]} "
                  f"join={p3.exec_json(bc, 'net.join udp 127.0.0.1:27095')[0]}", flush=True)
            time.sleep(3.0)

            # 1. client boots Bright Falls from the menu, host joins it
            p3.exec_json(bc, "game.start_world gameworld brightfalls jp_010_front_of_diner 1")
            okc = wait_ep(bc, "brightfalls", 480)
            p3.exec_json(bh, "game.start_world gameworld brightfalls jp_010_front_of_diner 1")
            okh = wait_ep(bh, "brightfalls", 480)
            print(f"  [boot] client={okc} host={okh}", flush=True)
            time.sleep(4.0)
            result["brightfalls"] = tab_roundtrip(bc, "mind place at booted Bright Falls")

            # 2. host advances to Watery; the client follows in-game
            p3.try_eval_luau(
                bh,
                "nl_global_fact('missions/active_thread', 'return', 'persistent'); "
                "nl_global_fact('missions/return', 12, 'persistent'); "
                "nl_game_start_episode('watery', 'jp_010_watery_exploration'); return true",
            )
            okh2 = wait_ep(bh, "watery", 600)
            okc2 = wait_ep(bc, "watery", 600)
            if not okc2:
                # retry the host's start once, as the chapter sweep does
                p3.try_eval_luau(bh, "nl_game_start_episode('watery', 'jp_010_watery_exploration'); return true")
                okc2 = wait_ep(bc, "watery", 420)
            print(f"  [follow] host={okh2} client={okc2}", flush=True)
            time.sleep(6.0)
            result["client_reached_watery"] = okc2
            if okc2:
                time.sleep(6.0)
                result["watery"] = tab_roundtrip(bc, "mind place after following to Watery")
            else:
                result["watery"] = {"skipped": "the client never reached Watery; follow stall is the finding"}

            (EVID / "mindplace_after_follow.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
            print(f"[RESULT] at Bright Falls {result['brightfalls']}; client reached Watery={okc2}; after follow {result['watery']}", flush=True)
            print("T14-AF DONE", flush=True)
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
            p2.verify_original_manifest("post_t14_af")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        try:
            gameslot.release(owner=owner)
        except Exception:
            pass


if __name__ == "__main__":
    raise SystemExit(main())
