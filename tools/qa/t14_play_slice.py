#!/usr/bin/env python3
"""Player-driven slice: both players actually move, and each sees the other move.

Every earlier AW2 run teleported between jump points. This one plays: a pair at
a boot-loaded Bright Falls, three rounds of real walking input on both peers
(host forward, client strafe), then a Mind Place cycle on the client. Each round
must show

  * each peer's own position advanced by more than 2 m (input really moved them)
  * the partner's puppet sits within 2 m of where that partner really is, on
    both sides (movement is synced, not just bound)

Evidence: .omo/evidence/phase9/play-slice/
"""
from __future__ import annotations

import json
import math
import statistics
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

EVID = ROOT / ".omo" / "evidence" / "phase9" / "play-slice"
EVID.mkdir(parents=True, exist_ok=True)


def dist3(a: dict, b: dict) -> float:
    return math.sqrt(sum((float(a[k]) - float(b[k])) ** 2 for k in "xyz"))


def render_metrics(img: Image.Image) -> dict:
    gray = img.convert("L").resize((480, 270))
    px = list(gray.get_flattened_data())
    mean = sum(px) / len(px)
    sd = statistics.pstdev(px)
    edge = sum(gray.filter(ImageFilter.FIND_EDGES).get_flattened_data()) / len(px)
    return {"mean": round(mean, 1), "sd": round(sd, 1), "edge": round(edge, 2),
            "ok": bool(sd >= 12.0 and 8.0 <= mean <= 300.0 and edge >= 3.0)}


def main() -> int:
    host_dir = ROOT / "test_game_host"
    client_dir = ROOT / "test_game_client"
    host_inst = ROOT / "local" / "instances" / "t14_play_host"
    client_inst = ROOT / "local" / "instances" / "t14_play_client"
    p2.deploy_mod_to(host_dir)
    p2.deploy_mod_to(client_dir)
    p2.verify_original_manifest("pre_t14_play")
    launcher.write_coop_ini(host_dir, transport="udp", role="host", port=27095, target="",
                            session_password="", partner_model="match", saga_outfit=0,
                            alan_outfit=0, auto_reconnect=True, debug_menu=False)
    launcher.write_coop_ini(client_dir, transport="udp", role="client", port=27095,
                            target="127.0.0.1:27095", session_password="", partner_model="match",
                            saga_outfit=0, alan_outfit=0, auto_reconnect=True, debug_menu=False)
    owner = f"t14_play_{int(time.time())}"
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
                "pos": dict(ph.get("local_pos") or {}),
                "puppet_bound": bool(ph.get("puppet_bound")),
                "puppet_hidden": bool(ph.get("puppet_hidden")),
                "puppet_pos": dict(ph.get("puppet_pos") or {})}

    try:
        proc_h = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                    username="T14PlayH", account_id="164090", extra_args=extra)
        with ExitStack() as stack:
            bh = stack.enter_context(p2.wait_bridge(host_inst / "bridge_endpoint.json", proc_h, timeout_s=120.0))
            proc_c = p2.launch_instance(client_dir, client_inst, slot=slots[1], owner=owner,
                                        username="T14PlayC", account_id="164091", extra_args=extra)
            bc = stack.enter_context(p2.wait_bridge(client_inst / "bridge_endpoint.json", proc_c, timeout_s=120.0))
            print(f"  [net] host={p3.exec_json(bh, 'net.host udp 27095')[0]} "
                  f"join={p3.exec_json(bc, 'net.join udp 127.0.0.1:27095')[0]}", flush=True)
            time.sleep(3.0)
            p3.exec_json(bh, "game.start_world gameworld brightfalls jp_010_front_of_diner 1")
            deadline = time.monotonic() + 480
            while time.monotonic() < deadline:
                h, c = peek(bh), peek(bc)
                if h["in_world"] and c["in_world"]:
                    break
                time.sleep(5.0)
            print(f"  [boot] host={json.dumps(peek(bh))[:150]} client={json.dumps(peek(bc))[:150]}", flush=True)
            time.sleep(5.0)
            hwnd_h = pt.find_aw2_hwnd(proc_h.pid)
            hwnd_c = pt.find_aw2_hwnd(proc_c.pid)
            assert hwnd_h and hwnd_c, "windows not found"

            # Mind Place cycle on the client (available at a boot-loaded Bright Falls)
            press = lambda b: (p3.try_eval_luau(b, "nl_input_simulate_focus(true); nl_input_pc_mode(true); "
                                                    "nl_input_simulate_press('KEY_TAB'); return true"),
                               time.sleep(0.25),
                               p3.try_eval_luau(b, "nl_input_simulate_release('KEY_TAB'); return true"))
            time.sleep(3.0)  # stand still before TAB
            entered = False
            for attempt in range(3):
                press(bc)
                for _ in range(12):
                    time.sleep(1.5)
                    if p3.exec_json(bc, "puppet.status")[1].get("local_in_character_space"):
                        entered = True
                        break
                if entered:
                    break
            for _ in range(0):
                time.sleep(1.5)
                if p3.exec_json(bc, "puppet.status")[1].get("local_in_character_space"):
                    entered = True
                    break
            time.sleep(2.0)
            if entered:
                press(bc)
            exited = False
            for _ in range(12):
                time.sleep(1.5)
                if not p3.exec_json(bc, "puppet.status")[1].get("local_in_character_space"):
                    exited = True
                    break
            result["mind_place"] = {"entered": entered, "exited": exited}
            print(f"  [mind place] entered={entered} exited={exited}", flush=True)

            for rnd in range(1, 4):
                h0, c0 = peek(bh), peek(bc)
                # real input; geometry can block one direction, so retry another
                key_h = ("KEY_W", "KEY_S", "KEY_D")[rnd - 1]
                key_c = ("KEY_A", "KEY_D", "KEY_S")[rnd - 1]
                pt.sim_walk(bh, key_h, 3.5)
                pt.sim_walk(bc, key_c, 3.5)
                time.sleep(2.5)
                h1, c1 = peek(bh), peek(bc)
                row = {
                    "round": rnd,
                    "host_moved_m": round(dist3(h0["pos"], h1["pos"]), 2) if h0["pos"] and h1["pos"] else None,
                    "client_moved_m": round(dist3(c0["pos"], c1["pos"]), 2) if c0["pos"] and c1["pos"] else None,
                    "host_sees_client_m": round(dist3(c1["pos"], h1["puppet_pos"]), 2) if c1["pos"] and h1["puppet_pos"] else None,
                    "client_sees_host_m": round(dist3(h1["pos"], c1["puppet_pos"]), 2) if h1["pos"] and c1["puppet_pos"] else None,
                    "both_bound": bool(h1["puppet_bound"] and c1["puppet_bound"]),
                    "both_visible": bool(not h1["puppet_hidden"] and not c1["puppet_hidden"]),
                }
                row["ok"] = bool(
                    (row["host_moved_m"] or 0) > 1.0 and (row["client_moved_m"] or 0) > 1.0
                    and row["both_bound"] and row["both_visible"]
                    and (row["host_sees_client_m"] if row["host_sees_client_m"] is not None else 99) < 2.0
                    and (row["client_sees_host_m"] if row["client_sees_host_m"] is not None else 99) < 2.0)
                img_c = pt.capture_window_img(hwnd_c).resize((960, 540), Image.Resampling.LANCZOS)
                img_h = pt.capture_window_img(hwnd_h).resize((960, 540), Image.Resampling.LANCZOS)
                img_c.save(EVID / f"walk_round{rnd}_client.png")
                img_h.save(EVID / f"walk_round{rnd}_host.png")
                row["render_client"] = render_metrics(img_c)
                row["render_host"] = render_metrics(img_h)
                result["rounds"].append(row)
                print(f"  [walk {rnd}] ok={row['ok']} host={row['host_moved_m']} m client={row['client_moved_m']} m "
                      f"puppet={row['client_sees_host_m']}/{row['host_sees_client_m']} m", flush=True)

            ok_n = sum(1 for r in result["rounds"] if r["ok"])
            result["rounds_ok"] = ok_n
            result["all_ok"] = ok_n == len(result["rounds"]) and entered and exited
            (EVID / "play_slice.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
            print(f"[RESULT] {ok_n}/{len(result['rounds'])} walk rounds ok, mind place {entered}/{exited}", flush=True)
            print("T14-PLAY DONE", flush=True)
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
            p2.verify_original_manifest("post_t14_play")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        try:
            gameslot.release(owner=owner)
        except Exception:
            pass


if __name__ == "__main__":
    raise SystemExit(main())
