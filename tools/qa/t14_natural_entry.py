#!/usr/bin/env python3
"""Task-14: does a plain TAB open the Mind Place at Bright Falls?

Every failed exit ran from a *forced* entry (facts + avatar + TAB), which
never runs the engine's own character-space transition -- and `ecs_ready`
stays false, i.e. the void. Before more engine hooks, answer the cheaper
question with one instance: start Bright Falls, press TAB with no forcing,
and report in_cs / ecs_ready / facts / render.

If the natural entry works and keeps ECS ready, the exit is a second TAB and
the forced route is what broke it.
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
import gameslot

EVID = ROOT / ".omo" / "evidence" / "phase9" / "task-14-cpp-hook" / "natural"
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


def snap(b, label: str) -> dict:
    _, pc = p3.exec_json(b, "puppet.status")
    _, lh = p3.exec_json(b, "lua.status")
    ok_t, tv, _ = p3.try_eval_luau(b, "return nl_global_fact('character_space/transition_status')")
    ok_p, pv, _ = p3.try_eval_luau(b, "return nl_global_fact('character_space/player_position')")
    ok_i, iv, _ = p3.try_eval_luau(b, "return nl_global_fact('character_space/in_character_space')")
    row = {"label": label,
           "in_cs": bool(pc.get("local_in_character_space")),
           "ecs": bool(pc.get("local_ecs_ready")),
           "pos": pc.get("local_pos"),
           "episode": pc.get("episode"),
           "scene": lh.get("scene"),
           "transition_status": tv if ok_t else None,
           "player_position": pv if ok_p else None,
           "in_character_space_fact": iv if ok_i else None}
    print(f"  [{label}] {json.dumps(row)[:400]}", flush=True)
    return row


def press_tab(b) -> None:
    p3.try_eval_luau(b, "nl_input_simulate_focus(true); nl_input_pc_mode(true); "
                        "nl_input_simulate_press('KEY_TAB'); return true")
    time.sleep(0.25)
    p3.try_eval_luau(b, "nl_input_simulate_release('KEY_TAB'); return true")


def main() -> int:
    host_dir = ROOT / "test_game_host"
    host_inst = ROOT / "local" / "instances" / "t14_nat_host"
    p2.deploy_mod_to(host_dir)
    p2.verify_original_manifest("pre_t14_nat")
    owner = f"t14_nat_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=1, ttl=1800, wait=20)
    proc = None
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    result: dict = {"rows": []}
    try:
        proc = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                  username="T14Nat", account_id="164090", extra_args=extra)
        with ExitStack() as stack:
            b = stack.enter_context(p2.wait_bridge(host_inst / "bridge_endpoint.json", proc, timeout_s=120.0))
            p3.exec_json(b, "game.start_world gameworld brightfalls jp_010_front_of_diner 1")
            deadline = time.monotonic() + 600.0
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
                        and lh.get("is_loading_level") is False):
                    break
                time.sleep(1.5)
            else:
                raise AssertionError(f"never in world: {last}")
            time.sleep(4.0)
            result["rows"].append(snap(b, "pre_tab"))
            hwnd = pt.find_aw2_hwnd(proc.pid)
            if hwnd:
                pt.capture_window_img(hwnd).resize((960, 540), Image.Resampling.LANCZOS).save(
                    EVID / "natural_pre_tab.png")

            press_tab(b)
            for i in range(8):
                time.sleep(2.0)
                result["rows"].append(snap(b, f"after_tab_{i}"))
            if hwnd:
                img = pt.capture_window_img(hwnd).resize((960, 540), Image.Resampling.LANCZOS)
                img.save(EVID / "natural_after_tab.png")
                ok_r, luma, grad = render_ok(img)
                result["render"] = {"ok": ok_r, "luma": round(luma, 1), "grad": round(grad, 1)}

            # Exiting: second TAB
            press_tab(b)
            for i in range(8):
                time.sleep(2.0)
                result["rows"].append(snap(b, f"after_tab2_{i}"))
            if hwnd:
                img2 = pt.capture_window_img(hwnd).resize((960, 540), Image.Resampling.LANCZOS)
                img2.save(EVID / "natural_after_exit.png")
                ok_r2, luma2, grad2 = render_ok(img2)
                result["render_after_exit"] = {"ok": ok_r2, "luma": round(luma2, 1), "grad": round(grad2, 1)}

            (EVID / "natural_entry.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
            print("T14-NAT DONE", flush=True)
            return 0
    finally:
        if proc is not None:
            try:
                proc.terminate(); proc.wait(timeout=8)
            except Exception:
                try: proc.kill()
                except Exception: pass
        try:
            p2.verify_original_manifest("post_t14_nat")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        gameslot.release(owner=owner)


if __name__ == "__main__":
    raise SystemExit(main())
