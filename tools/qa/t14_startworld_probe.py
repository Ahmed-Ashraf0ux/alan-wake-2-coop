#!/usr/bin/env python3
"""Why did `game.start_world` leave the client on the main menu?

Sweep 2's client stayed on NEW GAME for 420 s while reporting the requested
episode, so the command either failed or was ignored. This prints the command's
own JSON reply on both peers, then tries the other order (host first, client
follows) with a screenshot at each stage.
Evidence: .omo/evidence/phase9/transition-probe/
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
    host_dir = ROOT / "test_game_host"
    client_dir = ROOT / "test_game_client"
    host_inst = ROOT / "local" / "instances" / "t14_swp_host"
    client_inst = ROOT / "local" / "instances" / "t14_swp_client"
    p2.deploy_mod_to(host_dir)
    p2.deploy_mod_to(client_dir)
    p2.verify_original_manifest("pre_t14_swp")
    launcher.write_coop_ini(host_dir, transport="udp", role="host", port=27095, target="",
                            session_password="", partner_model="match", saga_outfit=0,
                            alan_outfit=0, auto_reconnect=True, debug_menu=False)
    launcher.write_coop_ini(client_dir, transport="udp", role="client", port=27095,
                            target="127.0.0.1:27095", session_password="", partner_model="match",
                            saga_outfit=0, alan_outfit=0, auto_reconnect=True, debug_menu=False)
    owner = f"t14_swp_{int(time.time())}"
    try:
        slots = p2.acquire_slots(owner=owner, slots=2, ttl=1800, wait=10)
    except Exception as exc:
        print(f"  [slot] {exc}; using 0,1", flush=True)
        slots = [0, 1]
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    proc_h = proc_c = None
    result: dict = {"steps": []}
    try:
        proc_h = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                    username="T14SwpH", account_id="164090", extra_args=extra)
        with ExitStack() as stack:
            bh = stack.enter_context(p2.wait_bridge(host_inst / "bridge_endpoint.json", proc_h, timeout_s=120.0))
            proc_c = p2.launch_instance(client_dir, client_inst, slot=slots[1], owner=owner,
                                        username="T14SwpC", account_id="164091", extra_args=extra)
            bc = stack.enter_context(p2.wait_bridge(client_inst / "bridge_endpoint.json", proc_c, timeout_s=120.0))
            print(f"  [net] host={p3.exec_json(bh, 'net.host udp 27095')[0]} "
                  f"join={p3.exec_json(bc, 'net.join udp 127.0.0.1:27095')[0]}", flush=True)
            time.sleep(3.0)
            hwnd_c = pt.find_aw2_hwnd(proc_c.pid)
            hwnd_h = pt.find_aw2_hwnd(proc_h.pid)

            # A. host starts the world first
            okh, rh = p3.exec_json(bh, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
            print(f"  [A host cmd] ok={okh} {json.dumps(rh)[:300]}", flush=True)
            result["steps"].append({"step": "host start_world", "ok": okh, "reply": rh})
            t0 = time.monotonic()
            while time.monotonic() - t0 < 240:
                h = peek(bh)
                c = peek(bc)
                if h.get("in_world") is True:
                    break
                time.sleep(6.0)
            print(f"  [A after] host={json.dumps(peek(bh))[:200]} client={json.dumps(peek(bc))[:200]}", flush=True)
            result["steps"].append({"step": "after host start", "host": peek(bh), "client": peek(bc)})
            if hwnd_h:
                pt.capture_window_img(hwnd_h).resize((960, 540), Image.Resampling.LANCZOS).save(
                    EVID / "swp_host_after_start.png")

            # B. client starts the same world
            if not peek(bc).get("in_world"):
                okc, rc = p3.exec_json(bc, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
                print(f"  [B client cmd] ok={okc} {json.dumps(rc)[:300]}", flush=True)
                result["steps"].append({"step": "client start_world", "ok": okc, "reply": rc})
                t0 = time.monotonic()
                while time.monotonic() - t0 < 240:
                    c = peek(bc)
                    if c.get("in_world") is True:
                        break
                    time.sleep(6.0)
                print(f"  [B after] client={json.dumps(peek(bc))[:200]}", flush=True)
                result["steps"].append({"step": "after client start", "client": peek(bc)})
                if hwnd_c:
                    pt.capture_window_img(hwnd_c).resize((960, 540), Image.Resampling.LANCZOS).save(
                        EVID / "swp_client_after_start.png")

            (EVID / "startworld_probe.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
            print("T14-SWP DONE", flush=True)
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
            p2.verify_original_manifest("post_t14_swp")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        try:
            gameslot.release(owner=owner)
        except Exception:
            pass


if __name__ == "__main__":
    raise SystemExit(main())
