#!/usr/bin/env python3
"""Task-14 local proof: forced Mind Place entry + the C++ exit hook, two local
instances over the UDP transport (no Steam, no VM).

Flow:
  1. Deploy the mod to test_game_host / test_game_client, write UDP COOP ini.
  2. Launch both cloaked, bridge them, host + join over 127.0.0.1:27095.
  3. Client-first route to Cauldron Lake then Bright Falls (no cross-gating).
  4. Forced entry on the Client (T2 facts + avatar + TAB).
  5. mindplace.scan_controllers (read-only), then mindplace.clean_exit (the hook).
  6. Poll 60 s for in_cs=false + render_ok from the Client's own window; Host puppet check.
  7. JSON + PNG under .omo/evidence/phase9/task-14-cpp-hook/local/.

No vmconnect, no Steam start, no commit. Cleans up processes and slots.
"""
from __future__ import annotations

import json
import math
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

EVID = ROOT / ".omo" / "evidence" / "phase9" / "task-14-cpp-hook" / "local"
EVID.mkdir(parents=True, exist_ok=True)


def render_ok(img: Image.Image) -> tuple[bool, float, float]:
    gray = img.convert("L")
    gw, gh = gray.size
    flat = list(gray.get_flattened_data())
    n = gw * gh
    top_n = max(1, gw * (gh // 3))
    bot_n = max(1, n - gw * (2 * gh // 3))
    top = sum(flat[0:top_n]) / top_n
    bot = sum(flat[(n - bot_n):]) / bot_n
    luma = sum(flat) / n
    return ((top - bot) > 20.0 and luma < 170.0), luma, top - bot


def dist3(a: dict, b: dict) -> float:
    return math.sqrt(
        (float(a["x"]) - float(b["x"])) ** 2
        + (float(a["y"]) - float(b["y"])) ** 2
        + (float(a["z"]) - float(b["z"])) ** 2
    )


def wait_in_world(b, label: str, ep: str, timeout_s: float) -> dict:
    deadline = time.monotonic() + timeout_s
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
        print(f"  sync_{label}({ep}): {last}", flush=True)
        if (ph.get("in_world") is True and ph.get("loading") is False
                and lh.get("is_loading_level") is False and ph.get("episode") == ep):
            return ph
        time.sleep(1.5)
    raise AssertionError(f"{label} not in-world in {ep} after {timeout_s:.0f}s; last={last}")


def start_episode(b, label: str) -> None:
    for _ in range(4):
        p3.try_eval_luau(
            b,
            "nl_global_fact('missions/active_thread', 'return', 'persistent'); "
            "nl_global_fact('missions/return', 12, 'persistent'); "
            "nl_game_start_episode('brightfalls', 'jp_010_front_of_diner'); return true",
        )
        time.sleep(4.0)
        try:
            _, ph = p3.exec_json(b, "puppet.status")
            _, lh = p3.exec_json(b, "lua.status")
            hx = float(ph.get("local_pos", {}).get("x", 999.0))
            if lh.get("is_loading_level") or ph.get("loading") or (
                    ph.get("episode") == "brightfalls" and hx < 180.0):
                break
        except Exception:
            break
    print(f"  [BRIGHTFALLS {label}] episode call issued", flush=True)


def main() -> int:
    json_path = EVID / "task14_local_proof.json"
    result: dict = {"probe": "mindplace_cpp_hook_local", "attempts": [], "result": "no_path"}
    host_dir = ROOT / "test_game_host"
    client_dir = ROOT / "test_game_client"
    host_inst = ROOT / "local" / "instances" / "t14_local_host"
    client_inst = ROOT / "local" / "instances" / "t14_local_client"

    p2.deploy_mod_to(host_dir)
    p2.deploy_mod_to(client_dir)
    p2.verify_original_manifest("pre_t14_local")

    launcher.write_coop_ini(host_dir, transport="udp", role="host", port=27095,
                            target="", session_password="", partner_model="match",
                            saga_outfit=0, alan_outfit=0, auto_reconnect=True,
                            debug_menu=False)
    launcher.write_coop_ini(client_dir, transport="udp", role="client", port=27095,
                            target="127.0.0.1:27095", session_password="",
                            partner_model="match", saga_outfit=0, alan_outfit=0,
                            auto_reconnect=True, debug_menu=False)

    owner = f"t14_local_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=2, ttl=2400, wait=20)
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    proc_h = proc_c = None
    try:
        proc_h = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                    username="T14Host", account_id="164090", extra_args=extra)
        with ExitStack() as stack:
            bh = stack.enter_context(p2.wait_bridge(host_inst / "bridge_endpoint.json", proc_h, timeout_s=120.0))
            rvt_menu = p3.exec_json(bh, "puppet.status")
            print(f"  [host] up {rvt_menu[1].get('episode')}", flush=True)
            proc_c = p2.launch_instance(client_dir, client_inst, slot=slots[1], owner=owner,
                                        username="T14Client", account_id="164091", extra_args=extra)
            bc = stack.enter_context(p2.wait_bridge(client_inst / "bridge_endpoint.json", proc_c, timeout_s=120.0))

            ok_h, res_h = p3.exec_json(bh, "net.host udp 27095")
            ok_c, res_c = p3.exec_json(bc, "net.join udp 127.0.0.1:27095")
            print(f"  [net] host={ok_h} join={ok_c}", flush=True)
            assert ok_h and ok_c, f"net setup failed host={res_h} client={res_c}"
            time.sleep(3.0)

            # Both to Cauldron Lake: Client first, then Host (no cross-gating).
            p3.exec_json(bc, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
            wait_in_world(bc, "client", "cauldronlake", 600.0)
            p3.exec_json(bh, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
            wait_in_world(bh, "host", "cauldronlake", 600.0)

            start_episode(bc, "client")
            wait_in_world(bc, "client", "brightfalls", 600.0)
            start_episode(bh, "host")
            wait_in_world(bh, "host", "brightfalls", 600.0)
            time.sleep(4.0)
            print("[OK] both in Bright Falls", flush=True)

            hwnd_h = pt.find_aw2_hwnd(proc_h.pid)
            hwnd_c = pt.find_aw2_hwnd(proc_c.pid)
            assert hwnd_h and hwnd_c, "game windows not found"

            def frame(hwnd) -> Image.Image:
                return pt.capture_window_img(hwnd).resize((960, 540), Image.Resampling.LANCZOS)

            _, pc_pre = p3.exec_json(bc, "puppet.status")
            pos_pre = dict(pc_pre["local_pos"])
            result["pre_mp_pos"] = pos_pre

            # Forced entry (T2 sequence).
            p3.try_eval_luau(
                bc,
                "pcall(nl_global_fact, 'character_space/locked_outside', false); "
                "pcall(nl_global_fact, 'character_space/lock_in_current_space', false); "
                "pcall(nl_global_fact, 'character_space/critical_dialogue_in_progress', false); "
                "pcall(nl_global_fact, 'character_space/timeline_in_progress', false); "
                "pcall(nl_global_fact, 'tutorials/completed/MIND_PLACE_PAUSING', true); "
                "pcall(nl_global_fact, 'character_space/modules/module_evidence_board/active', true); return true",
            )
            time.sleep(0.5)
            p3.try_eval_luau(bc, "local bf=require('bigfish'); "
                                 "pcall(nl_global_fact, 'character_space/player_position', 'inside'); "
                                 "pcall(nl_global_fact, 'character_space/in_character_space', true); "
                                 "pcall(bf.avatar_id, 'saga_character_space', false, false); return true")
            p3.try_eval_luau(bc, "nl_input_simulate_focus(true); nl_input_pc_mode(true); "
                                 "nl_input_simulate_press('KEY_TAB'); return true")
            time.sleep(0.25)
            p3.try_eval_luau(bc, "nl_input_simulate_release('KEY_TAB'); return true")

            entered = False
            deadline = time.monotonic() + 30.0
            pc_mp: dict = {}
            while time.monotonic() < deadline:
                time.sleep(1.0)
                _, pc_mp = p3.exec_json(bc, "puppet.status")
                if pc_mp.get("local_in_character_space") and dist3(pc_mp["local_pos"], pos_pre) > 50.0:
                    entered = True
                    break
            result["entry"] = {"ok": entered,
                               "jump_m": round(dist3(pc_mp.get("local_pos", pos_pre), pos_pre), 1) if pc_mp else 0}
            print(f"  [ENTERED] ok={entered} jump={result['entry']['jump_m']}", flush=True)
            if not entered:
                json_path.write_text(json.dumps(result, indent=2), encoding="utf-8")
                return 2

            frame(hwnd_c).save(EVID / "local_entry.png")

            scan_ok, scan_val = p3.exec_json(bc, "mindplace.scan_controllers")
            result["controller_scan"] = {"ok": scan_ok, "value": scan_val}
            print(f"  [SCAN] ok={scan_ok}", flush=True)

            t0 = time.monotonic()
            hook_ok, hook_val = p3.exec_json(bc, "mindplace.clean_exit")
            hook_ms = int((time.monotonic() - t0) * 1000)
            result["hook"] = {"ok": hook_ok, "value": hook_val, "elapsed_ms": hook_ms}
            print(f"  [HOOK] ok={hook_ok} value={json.dumps(hook_val)[:400]}", flush=True)

            def state() -> dict:
                _, pc = p3.exec_json(bc, "puppet.status")
                _, lh = p3.exec_json(bc, "lua.status")
                ok_t, tv, _ = p3.try_eval_luau(bc, "return nl_global_fact('character_space/transition_status')")
                ok_p, pv, _ = p3.try_eval_luau(bc, "return nl_global_fact('character_space/player_position')")
                return {"in_cs": bool(pc.get("local_in_character_space")),
                        "ecs": bool(pc.get("local_ecs_ready")),
                        "pos": dict(pc.get("local_pos", {})),
                        "trans": tv if ok_t else None,
                        "ppos": pv if ok_p else None,
                        "scene": lh.get("scene")}

            stt = state()
            img = frame(hwnd_c)
            ok_r, luma, grad = render_ok(img)
            end = time.monotonic() + 60.0
            while (stt["in_cs"] or not ok_r) and time.monotonic() < end:
                time.sleep(4.0)
                img = frame(hwnd_c)
                ok_r, luma, grad = render_ok(img)
                stt = state()
            img.save(EVID / "local_post_hook.png")
            row = {"ok": (not stt["in_cs"]) and ok_r, **stt,
                   "render_ok": ok_r, "luma": round(luma, 1), "grad": round(grad, 1),
                   "dist_from_pre_m": round(dist3(stt["pos"] or pos_pre, pos_pre), 2),
                   "screenshot": "local_post_hook.png", "elapsed_ms": hook_ms}
            result["attempts"].append(row)
            print(f"  [POST] ok={row['ok']} in_cs={stt['in_cs']} render={ok_r} luma={luma:.0f} grad={grad:.0f}", flush=True)

            if row["ok"]:
                _, ph = p3.exec_json(bh, "puppet.status")
                host_check = {"puppet_bound": bool(ph.get("puppet_bound")),
                              "puppet_hidden": bool(ph.get("puppet_hidden")),
                              "dist_m": round(dist3(ph.get("puppet_pos", pos_pre), stt["pos"]), 2)}
                frame(hwnd_h).save(EVID / "local_post_hook_host.png")
                host_check["screenshot"] = "local_post_hook_host.png"
                result["host_check"] = host_check
                print(f"  [HOST] {host_check}", flush=True)
                if host_check["puppet_bound"] and not host_check["puppet_hidden"] and host_check["dist_m"] < 4.0:
                    result["result"] = "win"
            json_path.write_text(json.dumps(result, indent=2), encoding="utf-8")
            print(f"T14-LOCAL {'WIN' if result['result']=='win' else 'NO_WIN'}", flush=True)
            return 0 if result["result"] == "win" else 2
    finally:
        for proc in (proc_h, proc_c):
            if proc is not None:
                try:
                    proc.terminate(); proc.wait(timeout=8)
                except Exception:
                    try: proc.kill()
                    except Exception: pass
        try:
            p2.verify_original_manifest("post_t14_local")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        gameslot.release(owner=owner)


if __name__ == "__main__":
    raise SystemExit(main())
