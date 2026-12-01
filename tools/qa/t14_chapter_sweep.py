#!/usr/bin/env python3
"""Start-to-finish breadth: carry the co-op session through the game's chapters.

One local pair (UDP). For each story episode -- Cauldron Lake (Saga prologue),
Bright Falls (Saga), Watery (Saga), Dark Place (Alan) -- load both peers at a
real jump point and verify:

  * both peers report the requested episode, in_world, not loading
  * the mod's puppet is bound, not hidden, within 4 m on the other peer
  * both windows render (stddev + edge energy, calibrated: real frames
    sd>=12 / edge>=3, flat void <5 / <1)

A chapter that fails is recorded and the sweep continues, so one bad episode
does not hide the rest. Evidence: .omo/evidence/phase9/chapter-sweep/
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

EVID = ROOT / ".omo" / "evidence" / "phase9" / "chapter-sweep"
EVID.mkdir(parents=True, exist_ok=True)

CHAPTERS = [
    ("cauldronlake", "jp_000_arrival_at_parking_area", "Saga prologue - Cauldron Lake"),
    ("brightfalls", "jp_010_front_of_diner", "Saga - Bright Falls"),
    ("watery", "jp_010_watery_exploration", "Saga - Watery"),
    ("darkplace", "jp_010_new_york_streets", "Alan - Dark Place"),
]


def render_metrics(img: Image.Image) -> dict:
    gray = img.convert("L").resize((480, 270))
    px = list(gray.get_flattened_data())
    mean = sum(px) / len(px)
    sd = statistics.pstdev(px)
    edge = sum(gray.filter(ImageFilter.FIND_EDGES).get_flattened_data()) / len(px)
    return {"mean": round(mean, 1), "sd": round(sd, 1), "edge": round(edge, 2),
            "ok": bool(sd >= 12.0 and 8.0 <= mean <= 200.0 and edge >= 3.0)}


def dist3(a: dict, b: dict) -> float:
    return math.sqrt(sum((float(a[k]) - float(b[k])) ** 2 for k in "xyz"))


def wait_episode(b, ep: str, timeout_s: float) -> dict:
    deadline = time.monotonic() + timeout_s
    last = {}
    while time.monotonic() < deadline:
        try:
            _, lh = p3.exec_json(b, "lua.status")
            _, ph = p3.exec_json(b, "puppet.status")
        except Exception as exc:
            last = {"err": str(exc)}
            time.sleep(2.0)
            continue
        last = {"ep": ph.get("episode"), "in_w": ph.get("in_world"),
                "ld": ph.get("loading"), "lvl": lh.get("is_loading_level")}
        if (ph.get("in_world") is True and ph.get("loading") is False
                and lh.get("is_loading_level") is False and ph.get("episode") == ep):
            return last
        time.sleep(1.5)
    return last


def main() -> int:
    result: dict = {"sweep": "chapter", "chapters": []}
    host_dir = ROOT / "test_game_host"
    client_dir = ROOT / "test_game_client"
    host_inst = ROOT / "local" / "instances" / "t14_sw_host"
    client_inst = ROOT / "local" / "instances" / "t14_sw_client"

    p2.deploy_mod_to(host_dir)
    p2.deploy_mod_to(client_dir)
    p2.verify_original_manifest("pre_t14_sweep")
    launcher.write_coop_ini(host_dir, transport="udp", role="host", port=27095, target="",
                            session_password="", partner_model="match", saga_outfit=0,
                            alan_outfit=0, auto_reconnect=True, debug_menu=False)
    launcher.write_coop_ini(client_dir, transport="udp", role="client", port=27095,
                            target="127.0.0.1:27095", session_password="", partner_model="match",
                            saga_outfit=0, alan_outfit=0, auto_reconnect=True, debug_menu=False)

    owner = f"t14_sweep_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=2, ttl=5400, wait=20)
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    proc_h = proc_c = None
    try:
        proc_h = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                    username="T14SwH", account_id="164090", extra_args=extra)
        with ExitStack() as stack:
            bh = stack.enter_context(p2.wait_bridge(host_inst / "bridge_endpoint.json", proc_h, timeout_s=120.0))
            proc_c = p2.launch_instance(client_dir, client_inst, slot=slots[1], owner=owner,
                                        username="T14SwC", account_id="164091", extra_args=extra)
            bc = stack.enter_context(p2.wait_bridge(client_inst / "bridge_endpoint.json", proc_c, timeout_s=120.0))
            ok_h, _ = p3.exec_json(bh, "net.host udp 27095")
            ok_c, _ = p3.exec_json(bc, "net.join udp 127.0.0.1:27095")
            print(f"  [net] host={ok_h} join={ok_c}", flush=True)
            time.sleep(3.0)

            hwnd_h = pt.find_aw2_hwnd(proc_h.pid)
            hwnd_c = pt.find_aw2_hwnd(proc_c.pid)
            assert hwnd_h and hwnd_c, "windows not found"

            def frame(hwnd) -> Image.Image:
                return pt.capture_window_img(hwnd).resize((960, 540), Image.Resampling.LANCZOS)

            for ep, jp, title in CHAPTERS:
                row = {"episode": ep, "jump_point": jp, "title": title}
                try:
                    p3.exec_json(bc, f"game.start_world gameworld {ep} {jp} 1")
                    cl = wait_episode(bc, ep, 600.0)
                    p3.exec_json(bh, f"game.start_world gameworld {ep} {jp} 1")
                    hl = wait_episode(bh, ep, 600.0)
                    row["client_load"] = cl
                    row["host_load"] = hl
                    time.sleep(5.0)
                    _, pc = p3.exec_json(bc, "puppet.status")
                    _, ph = p3.exec_json(bh, "puppet.status")
                    _, pc2 = p3.exec_json(bh, "puppet.status")
                    row["client"] = {"episode": pc.get("episode"),
                                     "in_world": pc.get("in_world"),
                                     "pos": pc.get("local_pos"),
                                     "ecs": pc.get("local_ecs_ready")}
                    row["host"] = {"episode": ph.get("episode"),
                                   "in_world": ph.get("in_world"),
                                   "pos": ph.get("local_pos"),
                                   "ecs": ph.get("local_ecs_ready")}
                    row["host_sees_puppet"] = {"bound": bool(ph.get("puppet_bound")),
                                               "hidden": bool(ph.get("puppet_hidden"))}
                    row["client_sees_puppet"] = {"bound": bool(pc.get("puppet_bound")),
                                                 "hidden": bool(pc.get("puppet_hidden"))}
                    if pc.get("local_pos") and ph.get("puppet_pos"):
                        row["host_puppet_dist_m"] = round(dist3(pc["local_pos"], ph["puppet_pos"]), 2)
                    if ph.get("local_pos") and pc.get("puppet_pos"):
                        row["client_puppet_dist_m"] = round(dist3(ph["local_pos"], pc["puppet_pos"]), 2)
                    img_c = frame(hwnd_c)
                    img_h = frame(hwnd_h)
                    img_c.save(EVID / f"{ep}_client.png")
                    img_h.save(EVID / f"{ep}_host.png")
                    row["render_client"] = render_metrics(img_c)
                    row["render_host"] = render_metrics(img_h)
                    row["ok"] = bool(
                        pc.get("episode") == ep and ph.get("episode") == ep
                        and pc.get("in_world") and ph.get("in_world")
                        and ph.get("puppet_bound") and not ph.get("puppet_hidden")
                        and pc.get("puppet_bound") and not pc.get("puppet_hidden")
                        and row.get("host_puppet_dist_m", 99) < 4.0
                        and row.get("client_puppet_dist_m", 99) < 4.0
                        and row["render_client"]["ok"] and row["render_host"]["ok"])
                except Exception as exc:
                    row["ok"] = False
                    row["error"] = str(exc)
                result["chapters"].append(row)
                print(f"  [{ep}] ok={row.get('ok')} client={json.dumps(row.get('client'))[:160]} "
                      f"host={json.dumps(row.get('host'))[:160]} "
                      f"dist_h={row.get('host_puppet_dist_m')} dist_c={row.get('client_puppet_dist_m')} "
                      f"render_c={row.get('render_client')} render_h={row.get('render_host')}", flush=True)

            ok_n = sum(1 for c in result["chapters"] if c.get("ok"))
            result["chapters_ok"] = ok_n
            result["all_ok"] = ok_n == len(result["chapters"])
            (EVID / "chapter_sweep.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
            print(f"[RESULT] {ok_n}/{len(result['chapters'])} chapters ok", flush=True)
            print("T14-SWEEP DONE", flush=True)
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
            p2.verify_original_manifest("post_t14_sweep")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        gameslot.release(owner=owner)


if __name__ == "__main__":
    raise SystemExit(main())
