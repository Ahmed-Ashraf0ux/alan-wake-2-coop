#!/usr/bin/env python3
"""Task-14: Mind Place entry + exit in a real two-instance co-op session,
driven only by the engine's own TAB path (no forced facts, no avatar swap).

Single-instance proof first (natural_entry.json): a TAB opens the Mind Place
and a second TAB returns to the exact pre-entry street position with
ecs_ready=true. This run repeats that inside the co-op session that broke,
and records the plan's acceptance evidence:

  client in_cs=false, ecs_ready=true, render_ok=true after the exit
  host puppet bound, not hidden, dist < 4 m

Evidence: .omo/evidence/phase9/task-14-cpp-hook/coop_natural/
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

EVID = ROOT / ".omo" / "evidence" / "phase9" / "task-14-cpp-hook" / "coop_natural"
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


def start_episode(b) -> None:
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
                return
        except Exception:
            return


def main() -> int:
    result: dict = {"probe": "coop_natural_entry_exit", "steps": []}
    host_dir = ROOT / "test_game_host"
    client_dir = ROOT / "test_game_client"
    host_inst = ROOT / "local" / "instances" / "t14_cn_host"
    client_inst = ROOT / "local" / "instances" / "t14_cn_client"

    p2.deploy_mod_to(host_dir)
    p2.deploy_mod_to(client_dir)
    p2.verify_original_manifest("pre_t14_cn")
    launcher.write_coop_ini(host_dir, transport="udp", role="host", port=27095, target="",
                            session_password="", partner_model="match", saga_outfit=0,
                            alan_outfit=0, auto_reconnect=True, debug_menu=False)
    launcher.write_coop_ini(client_dir, transport="udp", role="client", port=27095,
                            target="127.0.0.1:27095", session_password="", partner_model="match",
                            saga_outfit=0, alan_outfit=0, auto_reconnect=True, debug_menu=False)

    owner = f"t14_cn_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=2, ttl=3000, wait=20)
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    proc_h = proc_c = None

    def snap(label: str) -> dict:
        _, pc = p3.exec_json(bc, "puppet.status")
        _, ph = p3.exec_json(bh, "puppet.status")
        row = {"label": label,
               "client": {"in_cs": bool(pc.get("local_in_character_space")),
                          "ecs": bool(pc.get("local_ecs_ready")),
                          "pos": pc.get("local_pos")},
               "host": {"puppet_bound": bool(ph.get("puppet_bound")),
                        "puppet_hidden": bool(ph.get("puppet_hidden")),
                        "puppet_pos": ph.get("puppet_pos")}}
        if row["client"]["pos"] and row["host"].get("puppet_pos"):
            row["host"]["dist_m"] = round(dist3(row["client"]["pos"], row["host"]["puppet_pos"]), 2)
        result["steps"].append(row)
        print(f"  [{label}] {json.dumps(row)[:420]}", flush=True)
        return row

    try:
        proc_h = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                    username="T14CNH", account_id="164090", extra_args=extra)
        with ExitStack() as stack:
            bh = stack.enter_context(p2.wait_bridge(host_inst / "bridge_endpoint.json", proc_h, timeout_s=120.0))
            proc_c = p2.launch_instance(client_dir, client_inst, slot=slots[1], owner=owner,
                                        username="T14CNC", account_id="164091", extra_args=extra)
            bc = stack.enter_context(p2.wait_bridge(client_inst / "bridge_endpoint.json", proc_c, timeout_s=120.0))
            ok_h, _ = p3.exec_json(bh, "net.host udp 27095")
            ok_c, _ = p3.exec_json(bc, "net.join udp 127.0.0.1:27095")
            print(f"  [net] host={ok_h} join={ok_c}", flush=True)
            time.sleep(3.0)

            # Straight to Bright Falls on both (the single-instance natural run
            # proved this jump point works); the episode is verified, not assumed.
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

            pre = snap("pre_entry")
            frame(hwnd_c).save(EVID / "coop_pre_entry.png")

            press_tab(bc)
            entered = False
            for i in range(10):
                time.sleep(1.5)
                row = snap(f"in_cs_{i}")
                if row["client"]["in_cs"]:
                    entered = True
                    break
            result["entered"] = entered
            frame(hwnd_c).save(EVID / "coop_in_cs.png")
            print(f"[ENTRY] entered={entered}", flush=True)

            if entered:
                time.sleep(3.0)
                press_tab(bc)
                exited = False
                for i in range(10):
                    time.sleep(1.5)
                    row = snap(f"after_exit_{i}")
                    if not row["client"]["in_cs"]:
                        exited = True
                        break
                result["exited"] = exited
                time.sleep(2.0)
                post = snap("post_exit")
                img = frame(hwnd_c)
                img.save(EVID / "coop_post_exit.png")
                ok_r, luma, grad = render_ok(img)
                host_img = frame(hwnd_h)
                host_img.save(EVID / "coop_post_exit_host.png")
                ok_hr, hluma, hgrad = render_ok(host_img)
                result["render"] = {"client_ok": ok_r, "client_luma": round(luma, 1),
                                    "client_grad": round(grad, 1),
                                    "host_ok": ok_hr, "host_luma": round(hluma, 1),
                                    "host_grad": round(hgrad, 1)}
                result["win"] = bool(
                    not post["client"]["in_cs"] and post["client"]["ecs"] and ok_r
                    and post["host"]["puppet_bound"] and not post["host"]["puppet_hidden"]
                    and post["host"].get("dist_m", 99) < 4.0)
                print(f"  [RESULT] exited={exited} render={result['render']} win={result['win']}", flush=True)

            (EVID / "coop_natural.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
            print("T14-CN DONE", flush=True)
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
            p2.verify_original_manifest("post_t14_cn")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        gameslot.release(owner=owner)


if __name__ == "__main__":
    raise SystemExit(main())
