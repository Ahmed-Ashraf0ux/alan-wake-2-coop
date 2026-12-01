#!/usr/bin/env python3
"""Task-14: is the Mind Place entry/exit stable across cycles, for both peers?

The first co-op run proved one client entry and one clean exit back to the
street with the host's puppet 1.01 m away. This repeats it: three client
cycles and one host cycle in the same session, each verified on facts/state
and on pixels with a flatness-independent render check (stddev + edge energy,
calibrated on the captured frames: real frames 43-49 sd / 9.9-15.1 edge;
a void frame is <5 sd / <1 edge).

Evidence: .omo/evidence/phase9/task-14-cpp-hook/cycles/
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

EVID = ROOT / ".omo" / "evidence" / "phase9" / "task-14-cpp-hook" / "cycles"
EVID.mkdir(parents=True, exist_ok=True)


def render_metrics(img: Image.Image) -> dict:
    gray = img.convert("L").resize((480, 270))
    px = list(gray.get_flattened_data())
    mean = sum(px) / len(px)
    sd = statistics.pstdev(px)
    edges = gray.filter(ImageFilter.FIND_EDGES)
    ep = list(edges.get_flattened_data())
    edge = sum(ep) / len(ep)
    return {"mean": round(mean, 1), "sd": round(sd, 1), "edge": round(edge, 2),
            "ok": bool(sd >= 12.0 and 8.0 <= mean <= 200.0 and edge >= 3.0)}


def dist3(a: dict, b: dict) -> float:
    return math.sqrt(sum((float(a[k]) - float(b[k])) ** 2 for k in "xyz"))


def press_tab(b) -> None:
    p3.try_eval_luau(b, "nl_input_simulate_focus(true); nl_input_pc_mode(true); "
                        "nl_input_simulate_press('KEY_TAB'); return true")
    time.sleep(0.25)
    p3.try_eval_luau(b, "nl_input_simulate_release('KEY_TAB'); return true")


def wait_world(b, ep: str, timeout_s: float) -> None:
    deadline = time.monotonic() + timeout_s
    last = None
    while time.monotonic() < deadline:
        try:
            _, lh = p3.exec_json(b, "lua.status")
            _, ph = p3.exec_json(b, "puppet.status")
        except Exception as exc:
            last = str(exc); time.sleep(1.5); continue
        last = {"ep": ph.get("episode"), "in_w": ph.get("in_world"),
                "ld": ph.get("loading"), "lvl": lh.get("is_loading_level")}
        if (ph.get("in_world") is True and ph.get("loading") is False
                and lh.get("is_loading_level") is False and ph.get("episode") == ep):
            return
        time.sleep(1.5)
    raise AssertionError(f"never in world {ep}: {last}")


def main() -> int:
    result: dict = {"probe": "coop_mindplace_cycles", "cycles": []}
    host_dir = ROOT / "test_game_host"
    client_dir = ROOT / "test_game_client"
    host_inst = ROOT / "local" / "instances" / "t14_cyc_host"
    client_inst = ROOT / "local" / "instances" / "t14_cyc_client"

    p2.deploy_mod_to(host_dir)
    p2.deploy_mod_to(client_dir)
    p2.verify_original_manifest("pre_t14_cyc")
    launcher.write_coop_ini(host_dir, transport="udp", role="host", port=27095, target="",
                            session_password="", partner_model="match", saga_outfit=0,
                            alan_outfit=0, auto_reconnect=True, debug_menu=False)
    launcher.write_coop_ini(client_dir, transport="udp", role="client", port=27095,
                            target="127.0.0.1:27095", session_password="", partner_model="match",
                            saga_outfit=0, alan_outfit=0, auto_reconnect=True, debug_menu=False)

    owner = f"t14_cyc_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=2, ttl=3000, wait=20)
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    proc_h = proc_c = None

    try:
        proc_h = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                    username="T14CyH", account_id="164090", extra_args=extra)
        with ExitStack() as stack:
            bh = stack.enter_context(p2.wait_bridge(host_inst / "bridge_endpoint.json", proc_h, timeout_s=120.0))
            proc_c = p2.launch_instance(client_dir, client_inst, slot=slots[1], owner=owner,
                                        username="T14CyC", account_id="164091", extra_args=extra)
            bc = stack.enter_context(p2.wait_bridge(client_inst / "bridge_endpoint.json", proc_c, timeout_s=120.0))
            ok_h, _ = p3.exec_json(bh, "net.host udp 27095")
            ok_c, _ = p3.exec_json(bc, "net.join udp 127.0.0.1:27095")
            print(f"  [net] host={ok_h} join={ok_c}", flush=True)
            time.sleep(3.0)
            p3.exec_json(bc, "game.start_world gameworld brightfalls jp_010_front_of_diner 1")
            wait_world(bc, "brightfalls", 600.0)
            p3.exec_json(bh, "game.start_world gameworld brightfalls jp_010_front_of_diner 1")
            wait_world(bh, "brightfalls", 600.0)
            time.sleep(4.0)
            print("[OK] both in Bright Falls", flush=True)

            hwnd_c = pt.find_aw2_hwnd(proc_c.pid)
            hwnd_h = pt.find_aw2_hwnd(proc_h.pid)
            assert hwnd_c and hwnd_h, "windows not found"

            def frame(hwnd) -> Image.Image:
                return pt.capture_window_img(hwnd).resize((960, 540), Image.Resampling.LANCZOS)

            def state(b) -> dict:
                _, pc = p3.exec_json(b, "puppet.status")
                ok_i, iv, _ = p3.try_eval_luau(b, "return nl_global_fact('character_space/in_character_space')")
                ok_t, tv, _ = p3.try_eval_luau(b, "return nl_global_fact('character_space/transition_status')")
                return {"in_cs": bool(pc.get("local_in_character_space")),
                        "ecs": bool(pc.get("local_ecs_ready")),
                        "pos": dict(pc.get("local_pos") or {}),
                        "fact_in_cs": iv if ok_i else None,
                        "transition_status": tv if ok_t else None}

            def other_peer(b_other) -> dict:
                _, ph = p3.exec_json(b_other, "puppet.status")
                return {"puppet_bound": bool(ph.get("puppet_bound")),
                        "puppet_hidden": bool(ph.get("puppet_hidden")),
                        "puppet_pos": ph.get("puppet_pos")}

            def do_cycle(peer: str, b, b_other, hwnd, n: int) -> dict:
                pre = state(b)
                press_tab(b)
                entered = False
                for _ in range(10):
                    time.sleep(1.5)
                    st = state(b)
                    if st["in_cs"]:
                        entered = True
                        break
                in_cs_shot = EVID / f"{peer}_cycle{n}_in_cs.png"
                frame(hwnd).save(in_cs_shot)
                time.sleep(2.5)
                press_tab(b)
                exited = False
                for _ in range(10):
                    time.sleep(1.5)
                    st = state(b)
                    if not st["in_cs"]:
                        exited = True
                        break
                time.sleep(2.0)
                post = state(b)
                shot = EVID / f"{peer}_cycle{n}_post_exit.png"
                img = frame(hwnd)
                img.save(shot)
                other = other_peer(b_other)
                row = {"peer": peer, "cycle": n, "entered": entered, "exited": exited,
                       "pre": pre, "post": post, "render": render_metrics(img),
                       "in_cs_render": render_metrics(Image.open(in_cs_shot)),
                       "other_peer": other,
                       "files": [in_cs_shot.name, shot.name]}
                if pre["pos"] and post["pos"]:
                    row["return_dist_m"] = round(dist3(pre["pos"], post["pos"]), 2)
                if post["pos"] and other.get("puppet_pos"):
                    row["other_dist_m"] = round(dist3(post["pos"], other["puppet_pos"]), 2)
                result["cycles"].append(row)
                print(f"  [{peer} cycle {n}] entered={entered} exited={exited} "
                      f"render={row['render']} other={json.dumps(other)[:160]} "
                      f"return_dist={row.get('return_dist_m')}", flush=True)
                return row

            for n in range(1, 4):
                do_cycle("client", bc, bh, hwnd_c, n)
                time.sleep(2.0)
            do_cycle("host", bh, bc, hwnd_h, 1)

            ok_rows = [c for c in result["cycles"]
                       if c["entered"] and c["exited"] and c["render"]["ok"]
                       and c["other_peer"]["puppet_bound"] and not c["other_peer"]["puppet_hidden"]]
            result["pass_count"] = len(ok_rows)
            result["all_pass"] = len(ok_rows) == len(result["cycles"])
            (EVID / "cycles.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
            print(f"[RESULT] {len(ok_rows)}/{len(result['cycles'])} cycles pass", flush=True)
            print("T14-CYC DONE", flush=True)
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
            p2.verify_original_manifest("post_t14_cyc")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        gameslot.release(owner=owner)


if __name__ == "__main__":
    raise SystemExit(main())
