#!/usr/bin/env python3
"""Why does the host stay on the main menu after `game.start_world`?

Runs 1-2 of the continuous run left the host on NEW GAME while the client sat
in Cauldron Lake. This prints the command reply and both peers' state before
and after, every 10 s, so the difference from the runs where it worked is
visible instead of guessed.
Evidence: .omo/evidence/phase9/continuous-run/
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

EVID = ROOT / ".omo" / "evidence" / "phase9" / "continuous-run"
EVID.mkdir(parents=True, exist_ok=True)


def state(b) -> dict:
    try:
        _, lh = p3.exec_json(b, "lua.status")
        _, ph = p3.exec_json(b, "puppet.status")
        s: dict = {"lua": {k: lh.get(k) for k in ("is_loading_level", "has_vm", "in_game_controller")},
                   "puppet": {k: ph.get(k) for k in ("episode", "in_world", "loading", "local_ecs_ready")}}
        try:
            ok_e, ev, _ = p3.try_eval_luau(b, "return tostring(nl_game_loading()) .. '|' .. tostring(nl_player() ~= nil)")
            s["game"] = ev
        except Exception:
            s["game"] = None
        return s
    except Exception as exc:
        return {"err": str(exc)}


def main() -> int:
    host_dir = ROOT / "test_game_host"
    client_dir = ROOT / "test_game_client"
    host_inst = ROOT / "local" / "instances" / "t14_hb_host"
    client_inst = ROOT / "local" / "instances" / "t14_hb_client"
    p2.deploy_mod_to(host_dir)
    p2.deploy_mod_to(client_dir)
    p2.verify_original_manifest("pre_t14_hb")
    launcher.write_coop_ini(host_dir, transport="udp", role="host", port=27095, target="",
                            session_password="", partner_model="match", saga_outfit=0,
                            alan_outfit=0, auto_reconnect=True, debug_menu=False)
    launcher.write_coop_ini(client_dir, transport="udp", role="client", port=27095,
                            target="127.0.0.1:27095", session_password="", partner_model="match",
                            saga_outfit=0, alan_outfit=0, auto_reconnect=True, debug_menu=False)
    owner = f"t14_hb_{int(time.time())}"
    try:
        slots = p2.acquire_slots(owner=owner, slots=2, ttl=1800, wait=10)
    except Exception as exc:
        print(f"  [slot] {exc}; using 0,1", flush=True)
        slots = [0, 1]
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    proc_h = proc_c = None
    result: dict = {"samples": []}
    try:
        proc_h = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                    username="T14HbH", account_id="164090", extra_args=extra)
        with ExitStack() as stack:
            bh = stack.enter_context(p2.wait_bridge(host_inst / "bridge_endpoint.json", proc_h, timeout_s=120.0))
            proc_c = p2.launch_instance(client_dir, client_inst, slot=slots[1], owner=owner,
                                        username="T14HbC", account_id="164091", extra_args=extra)
            bc = stack.enter_context(p2.wait_bridge(client_inst / "bridge_endpoint.json", proc_c, timeout_s=120.0))
            print(f"  [net] host={p3.exec_json(bh, 'net.host udp 27095')[0]} "
                  f"join={p3.exec_json(bc, 'net.join udp 127.0.0.1:27095')[0]}", flush=True)
            time.sleep(3.0)
            result["before"] = {"host": state(bh), "client": state(bc)}
            print(f"  [before] host={json.dumps(result['before']['host'])[:260]}", flush=True)
            print(f"  [before] client={json.dumps(result['before']['client'])[:260]}", flush=True)

            ok, reply = p3.exec_json(bh, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
            result["reply"] = {"ok": ok, "reply": reply}
            print(f"  [cmd] ok={ok} {json.dumps(reply)[:300]}", flush=True)

            t0 = time.monotonic()
            while time.monotonic() - t0 < 240:
                h = state(bh)
                c = state(bc)
                row = {"t": round(time.monotonic() - t0, 1), "host": h, "client": c}
                result["samples"].append(row)
                print(f"   t={row['t']:.0f} host={json.dumps(h)[:190]}", flush=True)
                print(f"   t={row['t']:.0f} client={json.dumps(c)[:190]}", flush=True)
                if h.get("puppet", {}).get("in_world") and c.get("puppet", {}).get("in_world"):
                    break
                time.sleep(10.0)

            (EVID / "hostboot_probe.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
            print("T14-HB DONE", flush=True)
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
            p2.verify_original_manifest("post_t14_hb")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        try:
            gameslot.release(owner=owner)
        except Exception:
            pass


if __name__ == "__main__":
    raise SystemExit(main())
