#!/usr/bin/env python3
"""Does the stalled episode transition complete once the loading prompt is dismissed?

The chapter sweep's Bright Falls frame is a *loading screen* held for 600 s
(spinner, "CYCLE TIPS"), so the load itself never finished. The mod ships
`game.dismiss_loading` (writes the LoadingLevel continue flag at
[singleton + 0x8F0]) for exactly that prompt.

Two instances, UDP. Both boot directly into Bright Falls (known good), then
the client requests Cauldron Lake and, if the loading screen is still up after
25 s, the client dismisses the prompt. Everything is recorded per second-run
so the stall, the dismissal and the outcome are all evidence.
Evidence: .omo/evidence/phase9/transition-probe/
"""
from __future__ import annotations

import json
import sys
import time
from contextlib import ExitStack
from pathlib import Path

from PIL import Image, ImageFilter

ROOT = Path(r".")
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "refs" / "coop-anything" / "tools" / "bridge"))
sys.path.insert(0, str(ROOT / "refs" / "coop-anything" / "tools" / "gameslot"))

import run_phase2_tests as p2
import run_phase3_tests as p3
import run_coop_playtest_screenshots as pt
import aw2_coop_launcher as launcher
import gameslot

EVID = ROOT / ".omo" / "evidence" / "phase9" / "transition-probe"
EVID.mkdir(parents=True, exist_ok=True)


def peek(b) -> dict:
    try:
        _, lh = p3.exec_json(b, "lua.status")
        _, ph = p3.exec_json(b, "puppet.status")
    except Exception as exc:
        return {"err": str(exc)}
    return {"episode": ph.get("episode"), "in_world": ph.get("in_world"),
            "loading": ph.get("loading"), "is_loading_level": lh.get("is_loading_level"),
            "pos": ph.get("local_pos")}


def main() -> int:
    result: dict = {"steps": []}
    host_dir = ROOT / "test_game_host"
    client_dir = ROOT / "test_game_client"
    host_inst = ROOT / "local" / "instances" / "t14_dis_host"
    client_inst = ROOT / "local" / "instances" / "t14_dis_client"

    p2.deploy_mod_to(host_dir)
    p2.deploy_mod_to(client_dir)
    p2.verify_original_manifest("pre_t14_dis")
    launcher.write_coop_ini(host_dir, transport="udp", role="host", port=27095, target="",
                            session_password="", partner_model="match", saga_outfit=0,
                            alan_outfit=0, auto_reconnect=True, debug_menu=False)
    launcher.write_coop_ini(client_dir, transport="udp", role="client", port=27095,
                            target="127.0.0.1:27095", session_password="", partner_model="match",
                            saga_outfit=0, alan_outfit=0, auto_reconnect=True, debug_menu=False)

    owner = f"t14_dis_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=2, ttl=3600, wait=300)
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    proc_h = proc_c = None

    def wait_world(b, ep: str, seconds: float) -> dict:
        t0 = time.monotonic()
        last = {}
        while time.monotonic() - t0 < seconds:
            last = peek(b)
            if last.get("episode") == ep and last.get("in_world") is True:
                last["completed"] = True
                return last
            time.sleep(4.0)
        last["completed"] = False
        return last

    try:
        proc_h = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                    username="T14DisH", account_id="164090", extra_args=extra)
        with ExitStack() as stack:
            bh = stack.enter_context(p2.wait_bridge(host_inst / "bridge_endpoint.json", proc_h, timeout_s=120.0))
            proc_c = p2.launch_instance(client_dir, client_inst, slot=slots[1], owner=owner,
                                        username="T14DisC", account_id="164091", extra_args=extra)
            bc = stack.enter_context(p2.wait_bridge(client_inst / "bridge_endpoint.json", proc_c, timeout_s=120.0))
            print(f"  [net] host={p3.exec_json(bh, 'net.host udp 27095')[0]} "
                  f"join={p3.exec_json(bc, 'net.join udp 127.0.0.1:27095')[0]}", flush=True)
            time.sleep(3.0)

            p3.exec_json(bc, "game.start_world gameworld brightfalls jp_010_front_of_diner 1")
            r = wait_world(bc, "brightfalls", 420.0)
            result["steps"].append({"step": "client boot brightfalls", **r})
            p3.exec_json(bh, "game.start_world gameworld brightfalls jp_010_front_of_diner 1")
            r = wait_world(bh, "brightfalls", 420.0)
            result["steps"].append({"step": "host boot brightfalls", **r})

            hwnd_c = pt.find_aw2_hwnd(proc_c.pid)
            p3.exec_json(bc, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
            t0 = time.monotonic()
            dismissed = 0
            last = {}
            while time.monotonic() - t0 < 180.0:
                last = peek(bc)
                dt = round(time.monotonic() - t0, 1)
                if dt % 20 < 4:
                    print(f"   [client CL] t={dt} {json.dumps(last)[:200]}", flush=True)
                if last.get("episode") == "cauldronlake" and last.get("in_world") is True:
                    result["steps"].append({"step": "client to cauldronlake", "completed": True,
                                            "taken_s": dt, **last})
                    break
                if last.get("is_loading_level") and dt > 25.0 and dismissed < 3:
                    okd, rd = p3.exec_json(bc, "game.dismiss_loading")
                    dismissed += 1
                    print(f"   [client CL] dismiss_loading #{dismissed} ok={okd} {json.dumps(rd)[:120]}", flush=True)
                    time.sleep(3.0)
                time.sleep(4.0)
            else:
                result["steps"].append({"step": "client to cauldronlake", "completed": False,
                                        "dismissed": dismissed, **last})
                if hwnd_c:
                    pt.capture_window_img(hwnd_c).resize((960, 540), Image.Resampling.LANCZOS).save(
                        EVID / "dismiss_stalled_client.png")

            (EVID / "transition_dismiss.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
            print("T14-DIS DONE", flush=True)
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
            p2.verify_original_manifest("post_t14_dis")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        gameslot.release(owner=owner)


if __name__ == "__main__":
    raise SystemExit(main())
