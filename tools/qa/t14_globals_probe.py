#!/usr/bin/env python3
"""Task-14 read-only global-table probe (single instance).

Answers one question with engine evidence: where do the character-space
controller's entry points live? `mindplace.probe_globals` reads the real Luau
global table (pseudo-index -10002) of every live VM and reports candidate
names by type plus a pattern-filtered sweep -- no chunk is compiled or run,
so it is safe on every VM, menu and audio ones included.

Runs the probe twice: at the main menu (VMs up, no world) and in Cauldron Lake
(scripts loaded), then writes JSON under
.omo/evidence/phase9/task-14-cpp-hook/globals/.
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

EVID = ROOT / ".omo" / "evidence" / "phase9" / "task-14-cpp-hook" / "globals"
EVID.mkdir(parents=True, exist_ok=True)


def probe(b, label: str) -> dict:
    ok, res = p3.exec_json(b, "mindplace.probe_globals")
    out = {"label": label, "ok": ok, "result": res}
    (EVID / f"probe_{label}.json").write_text(json.dumps(out, indent=2), encoding="utf-8")
    det = (res or {}).get("detail") or {}
    vms = det.get("vms") or []
    print(f"  [PROBE {label}] ok={ok} vms={len(vms)}", flush=True)
    for vm in vms:
        found = vm.get("found") or {}
        print(f"    {vm.get('lua_state')} top={vm.get('top')} seen={vm.get('globals_seen')} "
              f"matched={vm.get('matched')} found={list(found)}", flush=True)
    return out


def main() -> int:
    host_dir = ROOT / "test_game_host"
    host_inst = ROOT / "local" / "instances" / "t14_globals_host"
    p2.deploy_mod_to(host_dir)
    p2.verify_original_manifest("pre_t14_globals")
    owner = f"t14_globals_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=1, ttl=1200, wait=20)
    proc = None
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    try:
        proc = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                  username="T14Globals", account_id="164090", extra_args=extra)
        with ExitStack() as stack:
            b = stack.enter_context(p2.wait_bridge(host_inst / "bridge_endpoint.json", proc, timeout_s=120.0))
            time.sleep(4.0)
            probe(b, "menu")

            p3.exec_json(b, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
            deadline = time.monotonic() + 600.0
            last = None
            while time.monotonic() < deadline:
                try:
                    _, lh = p3.exec_json(b, "lua.status")
                    _, ph = p3.exec_json(b, "puppet.status")
                except Exception as exc:
                    last = str(exc)
                    time.sleep(1.5)
                    continue
                last = {"ep": ph.get("episode"), "in_w": ph.get("in_world"),
                        "ld": ph.get("loading"), "lvl": lh.get("is_loading_level")}
                print(f"  sync: {last}", flush=True)
                if (ph.get("in_world") is True and ph.get("loading") is False
                        and lh.get("is_loading_level") is False):
                    break
                time.sleep(1.5)
            else:
                raise AssertionError(f"never in world: {last}")
            time.sleep(2.0)
            probe(b, "cauldronlake")
            print("T14-GLOBALS DONE", flush=True)
            return 0
    finally:
        if proc is not None:
            try:
                proc.terminate(); proc.wait(timeout=8)
            except Exception:
                try: proc.kill()
                except Exception: pass
        try:
            p2.verify_original_manifest("post_t14_globals")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        gameslot.release(owner=owner)


if __name__ == "__main__":
    raise SystemExit(main())
