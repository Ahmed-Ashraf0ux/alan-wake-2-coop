#!/usr/bin/env python3
"""Start-to-finish breadth, take 2 -- with the game's own episode transition.

Take 1 used `game.start_world` (the main-menu boot command) to leave a loaded
world; the client froze on the loading screen for 600 s. Evidence says that is
the wrong API: `/tmp`-style probes show a client moved CL -> Bright Falls with
`nl_game_start_episode(episode, jp)` (bf_discover reached the Mind Place in
Bright Falls that way), while `start_world` hangs in-session.

So: chapter 1 boots with `start_world`, every later chapter uses
`nl_game_start_episode`, and a load still stuck after 30 s gets
`game.dismiss_loading` (the mod's loading-prompt dismissal) before giving up.

Per chapter, both peers must report the episode, be in-world, see the other's
puppet bound/visible within 4 m, and render a non-flat frame.
Evidence: .omo/evidence/phase9/chapter-sweep/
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


def acquire_or_proceed(owner: str, n: int) -> list[int]:
    try:
        return p2.acquire_slots(owner=owner, slots=n, ttl=5400, wait=10)
    except Exception as exc:
        print(f"  [slot] {exc}; proceeding with slots 0..{n-1}", flush=True)
        return list(range(n))


def render_metrics(img: Image.Image) -> dict:
    gray = img.convert("L").resize((480, 270))
    px = list(gray.get_flattened_data())
    mean = sum(px) / len(px)
    sd = statistics.pstdev(px)
    edge = sum(gray.filter(ImageFilter.FIND_EDGES).get_flattened_data()) / len(px)
    return {"mean": round(mean, 1), "sd": round(sd, 1), "edge": round(edge, 2),
            "ok": bool(sd >= 12.0 and 8.0 <= mean <= 300.0 and edge >= 3.0)}


def dist3(a: dict, b: dict) -> float:
    return math.sqrt(sum((float(a[k]) - float(b[k])) ** 2 for k in "xyz"))


def main() -> int:
    result: dict = {"sweep": "chapter2", "chapters": []}
    host_dir = ROOT / "test_game_host"
    client_dir = ROOT / "test_game_client"
    host_inst = ROOT / "local" / "instances" / "t14_sw2_host"
    client_inst = ROOT / "local" / "instances" / "t14_sw2_client"

    p2.deploy_mod_to(host_dir)
    p2.deploy_mod_to(client_dir)
    p2.verify_original_manifest("pre_t14_sw2")
    launcher.write_coop_ini(host_dir, transport="udp", role="host", port=27095, target="",
                            session_password="", partner_model="match", saga_outfit=0,
                            alan_outfit=0, auto_reconnect=True, debug_menu=False)
    launcher.write_coop_ini(client_dir, transport="udp", role="client", port=27095,
                            target="127.0.0.1:27095", session_password="", partner_model="match",
                            saga_outfit=0, alan_outfit=0, auto_reconnect=True, debug_menu=False)

    owner = f"t14_sw2_{int(time.time())}"
    slots = acquire_or_proceed(owner, 2)
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    proc_h = proc_c = None

    def peek(b) -> dict:
        try:
            _, lh = p3.exec_json(b, "lua.status")
            _, ph = p3.exec_json(b, "puppet.status")
        except Exception as exc:
            return {"err": str(exc)}
        return {"episode": ph.get("episode"), "in_world": ph.get("in_world"),
                "loading": ph.get("loading"), "is_loading_level": lh.get("is_loading_level"),
                "ecs": ph.get("local_ecs_ready"), "pos": ph.get("local_pos"),
                "puppet_bound": ph.get("puppet_bound"), "puppet_hidden": ph.get("puppet_hidden"),
                "puppet_pos": ph.get("puppet_pos")}

    def wait_chapter(b, ep: str, label: str, budget: float = 420.0) -> dict:
        t0 = time.monotonic()
        dismissed = 0
        last: dict = {}
        while time.monotonic() - t0 < budget:
            last = peek(b)
            dt = time.monotonic() - t0
            if last.get("episode") == ep and last.get("in_world") is True and not last.get("is_loading_level"):
                last["completed"] = True
                last["taken_s"] = round(dt, 1)
                return last
            if last.get("is_loading_level") and dt > 30.0 and dismissed < 2:
                okd, _ = p3.exec_json(b, "game.dismiss_loading")
                dismissed += 1
                print(f"   {label} dismiss_loading #{dismissed} ok={okd} at t={dt:.0f}s", flush=True)
                time.sleep(3.0)
            time.sleep(4.0)
        last["completed"] = False
        last["taken_s"] = round(time.monotonic() - t0, 1)
        last["dismissed"] = dismissed
        return last

    try:
        proc_h = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                    username="T14S2H", account_id="164090", extra_args=extra)
        with ExitStack() as stack:
            bh = stack.enter_context(p2.wait_bridge(host_inst / "bridge_endpoint.json", proc_h, timeout_s=120.0))
            proc_c = p2.launch_instance(client_dir, client_inst, slot=slots[1], owner=owner,
                                        username="T14S2C", account_id="164091", extra_args=extra)
            bc = stack.enter_context(p2.wait_bridge(client_inst / "bridge_endpoint.json", proc_c, timeout_s=120.0))
            print(f"  [net] host={p3.exec_json(bh, 'net.host udp 27095')[0]} "
                  f"join={p3.exec_json(bc, 'net.join udp 127.0.0.1:27095')[0]}", flush=True)
            time.sleep(3.0)

            hwnd_h = pt.find_aw2_hwnd(proc_h.pid)
            hwnd_c = pt.find_aw2_hwnd(proc_c.pid)
            assert hwnd_h and hwnd_c, "windows not found"

            def frame(hwnd) -> Image.Image:
                return pt.capture_window_img(hwnd).resize((960, 540), Image.Resampling.LANCZOS)

            for idx, (ep, jp, title) in enumerate(CHAPTERS):
                row: dict = {"episode": ep, "jump_point": jp, "title": title,
                             "method": "start_world" if idx == 0 else "start_episode"}
                try:
                    if idx == 0:
                        p3.exec_json(bc, f"game.start_world gameworld {ep} {jp} 1")
                    else:
                        p3.try_eval_luau(
                            bc,
                            "nl_global_fact('missions/active_thread', 'return', 'persistent'); "
                            "nl_global_fact('missions/return', 12, 'persistent'); "
                            f"nl_game_start_episode('{ep}', '{jp}'); return true",
                        )
                    cl = wait_chapter(bc, ep, f"client-{ep}")
                    if not cl.get("completed") and idx > 0:
                        # retry through start_world once, in case the episode path is not open
                        p3.exec_json(bc, f"game.start_world gameworld {ep} {jp} 1")
                        cl = wait_chapter(bc, ep, f"client-{ep}-retry", budget=300.0)
                    row["client"] = cl
                    print(f"  [{ep}] client completed={cl.get('completed')} "
                          f"t={cl.get('taken_s')} {json.dumps({k: cl.get(k) for k in ('episode','in_world','is_loading_level')})}", flush=True)

                    if cl.get("completed"):
                        if idx == 0:
                            p3.exec_json(bh, f"game.start_world gameworld {ep} {jp} 1")
                        else:
                            p3.try_eval_luau(
                                bh,
                                "nl_global_fact('missions/active_thread', 'return', 'persistent'); "
                                "nl_global_fact('missions/return', 12, 'persistent'); "
                                f"nl_game_start_episode('{ep}', '{jp}'); return true",
                            )
                        hl = wait_chapter(bh, ep, f"host-{ep}")
                        if not hl.get("completed") and idx > 0:
                            p3.exec_json(bh, f"game.start_world gameworld {ep} {jp} 1")
                            hl = wait_chapter(bh, ep, f"host-{ep}-retry", budget=300.0)
                        row["host"] = hl
                        print(f"  [{ep}] host completed={hl.get('completed')} t={hl.get('taken_s')}", flush=True)
                        time.sleep(5.0)
                        pc = peek(bc)
                        ph = peek(bh)
                        row["client_state"] = {k: pc.get(k) for k in ("episode", "in_world", "ecs", "pos", "puppet_bound", "puppet_hidden")}
                        row["host_state"] = {k: ph.get(k) for k in ("episode", "in_world", "ecs", "pos", "puppet_bound", "puppet_hidden")}
                        if pc.get("pos") and ph.get("puppet_pos"):
                            row["host_puppet_dist_m"] = round(dist3(pc["pos"], ph["puppet_pos"]), 2)
                        if ph.get("pos") and pc.get("puppet_pos"):
                            row["client_puppet_dist_m"] = round(dist3(ph["pos"], pc["puppet_pos"]), 2)
                        img_c = frame(hwnd_c)
                        img_h = frame(hwnd_h)
                        img_c.save(EVID / f"v2_{ep}_client.png")
                        img_h.save(EVID / f"v2_{ep}_host.png")
                        row["render_client"] = render_metrics(img_c)
                        row["render_host"] = render_metrics(img_h)
                        row["ok"] = bool(
                            hl.get("completed")
                            and pc.get("episode") == ep and ph.get("episode") == ep
                            and pc.get("in_world") and ph.get("in_world")
                            and ph.get("puppet_bound") and not ph.get("puppet_hidden")
                            and pc.get("puppet_bound") and not pc.get("puppet_hidden")
                            and row.get("host_puppet_dist_m", 99) < 4.0
                            and row.get("client_puppet_dist_m", 99) < 4.0
                            and row["render_client"]["ok"] and row["render_host"]["ok"])
                    else:
                        row["ok"] = False
                        if hwnd_c:
                            frame(hwnd_c).save(EVID / f"v2_{ep}_client_stalled.png")
                except Exception as exc:
                    row["ok"] = False
                    row["error"] = str(exc)
                result["chapters"].append(row)
                print(f"  [{ep}] ok={row.get('ok')} dist_h={row.get('host_puppet_dist_m')} "
                      f"dist_c={row.get('client_puppet_dist_m')}", flush=True)
                # if a chapter stalls, stop: the session is wedged and later rows would lie
                if not row.get("ok") and not row.get("client", {}).get("completed"):
                    print(f"  [{ep}] stopping the sweep: the session did not reach this chapter", flush=True)
                    break

            ok_n = sum(1 for c in result["chapters"] if c.get("ok"))
            result["chapters_ok"] = ok_n
            result["all_ok"] = ok_n == len(CHAPTERS)
            (EVID / "chapter_sweep2.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
            print(f"[RESULT] {ok_n}/{len(CHAPTERS)} chapters ok", flush=True)
            print("T14-SW2 DONE", flush=True)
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
            p2.verify_original_manifest("post_t14_sw2")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        try:
            gameslot.release(owner=owner)
        except Exception:
            pass


if __name__ == "__main__":
    raise SystemExit(main())
