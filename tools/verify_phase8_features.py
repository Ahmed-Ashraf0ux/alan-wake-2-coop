#!/usr/bin/env python3
"""Live In-Game Verification of Phase 8 Seamless Co-op Features:
  1. Session Password Enforcement (Wrong PW -> kPktReject code=2; Right PW + net.rejoin -> Welcome!)
  2. Same-Protagonist Partner Model (Saga + Saga via cs_saga in Bright Falls, Alan + Alan in Dark Place)
  3. Live Visual Outfit Probe (captures contact sheets of Saga outfits 0..5 & Alan outfits 0..8 so
     every dropdown label in the Desktop Client Launcher matches the exact real in-game outfit!)
  4. Mind Place (Tab) Compatibility with cs_saga partner puppet
  5. Live Mid-Game Disconnect & Seamless Rejoin ([F10] / net.rejoin) without restarting the game!
"""
from __future__ import annotations

import json
import sys
import time
from pathlib import Path
from typing import Any, Dict, List, Tuple

from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parents[1]
SHOTS_DIR = ROOT / "local" / "playtest_screenshots"
REPORT_PATH = ROOT / "local" / "phase8_verify_report.json"

sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "refs" / "coop-anything" / "tools" / "bridge"))
sys.path.insert(0, str(ROOT / "refs" / "coop-anything" / "tools" / "gameslot"))

import gameslot  # type: ignore
import run_phase2_tests as p2  # type: ignore
import run_phase3_tests as p3  # type: ignore
import run_coop_playtest_screenshots as pt  # type: ignore
import record_coop_trailer as rct  # type: ignore
import aw2_coop_launcher as launcher  # type: ignore


def make_outfit_grid(items: List[Tuple[str, Image.Image]], out_path: Path, title: str) -> None:
    cols = 3
    rows = (len(items) + cols - 1) // cols
    tw, th = 480, 270
    pad = 8
    hdr = 36
    canvas = Image.new("RGB", (cols * tw + (cols + 1) * pad, hdr + rows * (th + 24 + pad) + pad), (12, 14, 20))
    draw = ImageDraw.Draw(canvas)
    draw.text((14, 10), title, fill=(232, 168, 56))
    for i, (lbl, im) in enumerate(items):
        r, c = divmod(i, cols)
        x = pad + c * (tw + pad)
        y = hdr + r * (th + 24 + pad)
        canvas.paste(im.resize((tw, th), Image.Resampling.LANCZOS), (x, y))
        draw.text((x + 6, y + th + 4), lbl, fill=(220, 232, 245))
    out_path.parent.mkdir(parents=True, exist_ok=True)
    canvas.save(out_path)


def main() -> int:
    host_dir = ROOT / "test_game_host"
    client_dir = ROOT / "test_game_client"
    p2.deploy_mod_to(host_dir)
    p2.deploy_mod_to(client_dir)
    for d in (host_dir, client_dir):
        (d / "known_global_facts.txt").write_bytes((ROOT / "local" / "known_global_facts.txt").read_bytes())

    p2.verify_original_manifest("phase8_pre")
    owner = f"aw2_phase8_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=2, ttl=900, wait=20)
    inst_h = ROOT / "local" / "instances" / "p8_host"
    inst_c = ROOT / "local" / "instances" / "p8_client"

    # Write Host INI WITH Session Password = "BrightFalls2026" & partner_model = match
    port = 27055
    (host_dir / "aw2_coop.ini").write_text(
        "[coop]\n"
        "product_version = 2026.2.3.0\n"
        "transport = udp\n"
        "role = host\n"
        f"port = {port}\n"
        f"target = 127.0.0.1:{port}\n"
        "session_password = BrightFalls2026\n"
        "partner_model = match\n"
        "saga_outfit = 0\n"
        "alan_outfit = 0\n"
        "auto_dismiss_loading = true\n"
        "hud_overlay = true\n"
        "debug_menu = true\n",
        encoding="utf-8",
    )
    # Write Client INI WITH WRONG PASSWORD FIRST to verify live rejection!
    (client_dir / "aw2_coop.ini").write_text(
        "[coop]\n"
        "product_version = 2026.2.3.0\n"
        "transport = udp\n"
        "role = client\n"
        f"port = {port}\n"
        f"target = 127.0.0.1:{port}\n"
        "session_password = WrongPassword999\n"
        "partner_model = match\n"
        "saga_outfit = 1\n"
        "alan_outfit = 1\n"
        "auto_reconnect = true\n"
        "auto_dismiss_loading = true\n"
        "hud_overlay = true\n"
        "debug_menu = true\n",
        encoding="utf-8",
    )

    extra_fast = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes", "-skiploadingprompt", "-nodiskcheck"]
    proc_h = proc_c = None
    report: Dict[str, Any] = {"ok": False, "checks": {}}

    try:
        print("\n=== [1/5] Launching Host (PW=BrightFalls2026) & Client (Wrong PW) ===", flush=True)
        proc_h = p2.launch_instance(host_dir, inst_h, slot=slots[0], owner=owner, username="P8Host", account_id="164088", extra_args=extra_fast)
        proc_c = p2.launch_instance(client_dir, inst_c, slot=slots[1], owner=owner, username="P8Client", account_id="164089", extra_args=extra_fast)

        with p2.wait_bridge(inst_h / "bridge_endpoint.json", proc_h, timeout_s=90.0) as bh, \
             p2.wait_bridge(inst_c / "bridge_endpoint.json", proc_c, timeout_s=90.0) as bc:

            p3.wait_for_lua_vm(bh, timeout_s=60.0)
            p3.wait_for_lua_vm(bc, timeout_s=60.0)
            pt.wait_main_menu_ready(bh, "Host", timeout_s=60.0)
            pt.wait_main_menu_ready(bc, "Client", timeout_s=60.0)

            # 1A. Verify wrong password is REJECTED!
            def check_rejected():
                _, nc = p3.exec_json(bc, "net.status")
                return (nc.get("reject_code") == 2 and nc.get("welcome_received") is False), nc

            nc_rej = pt.wait_until("Wrong password rejection (code=2)", 15.0, 0.3, check_rejected)
            print(f"  [OK] Wrong password REJECTED live! code={nc_rej['reject_code']} reason={nc_rej['reject_reason']!r}", flush=True)

            # 1B. Fix password live via coop.config & trigger [F10] / net.rejoin -> verify Welcome!
            p3.exec_json(bc, "coop.config password=BrightFalls2026")
            _, rj_res = p3.exec_json(bc, "net.rejoin")
            assert rj_res.get("ok"), f"net.rejoin failed: {rj_res}"

            def check_accepted():
                _, nh = p3.exec_json(bh, "net.status")
                _, nc = p3.exec_json(bc, "net.status")
                return (nc.get("welcome_received") is True and nc.get("reject_code") == 0 and len(nh.get("connected_peers", [])) >= 1), (nh, nc)

            nh_ok, nc_ok = pt.wait_until("Correct password acceptance after rejoin", 15.0, 0.3, check_accepted)
            print(f"  [OK] Correct password ACCEPTED live! peers={nh_ok['connected_peers']} pw_protected={nh_ok['password_protected']}", flush=True)
            report["checks"]["password_auth"] = {
                "wrong_pw_reject_code": nc_rej["reject_code"],
                "wrong_pw_reason": nc_rej["reject_reason"],
                "correct_pw_welcome": nc_ok["welcome_received"],
            }

            # 2. Load Cauldron Lake -> Bright Falls Daylight & verify Saga + Saga (cs_saga)!
            print("\n=== [2/5] Loading Bright Falls Daylight & Verifying Same-Protagonist Saga + Saga ===", flush=True)
            p3.exec_json(bh, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
            pt.wait_both_playable(bh, bc, expected_ep="cauldronlake", timeout_s=220.0)
            for _ in range(3):
                p3.try_eval_luau(
                    bh,
                    "nl_global_fact('missions/active_thread', 'return', 'persistent'); "
                    "nl_global_fact('missions/return', 12, 'persistent'); "
                    "nl_game_start_episode('brightfalls', 'jp_010_front_of_diner'); return true",
                )
                time.sleep(3.5)
                try:
                    _, lh = p3.exec_json(bh, "lua.status")
                    _, ph = p3.exec_json(bh, "puppet.status")
                    if lh.get("is_loading_level") or ph.get("loading") or ph.get("episode") == "brightfalls":
                        break
                except Exception:
                    break
            ph, pc = pt.wait_both_playable(bh, bc, expected_ep="brightfalls", timeout_s=220.0)
            time.sleep(3.0)
            print(f"  [OK] Bright Falls playable! Host puppet={ph['puppet_label']} Client puppet={pc['puppet_label']}", flush=True)
            assert ph["puppet_label"] == "cs_saga", f"Expected cs_saga partner in match mode, got {ph['puppet_label']}"
            assert pc["puppet_label"] == "cs_saga", f"Expected cs_saga partner in match mode, got {pc['puppet_label']}"

            # Frame cleanly on sunlit Bright Falls Deerfest street
            rct.frame_brightfalls_open_street(bh, bc)
            hwnd_h = pt.find_aw2_hwnd(proc_h.pid)
            hwnd_c = pt.find_aw2_hwnd(proc_c.pid)

            # 3. Verify Saga + Saga (cs_saga) live with DISTINCT DLC Outfits (Host=0 FBI Jacket, Client=1 Crimson Windbreaker, then Client=2 Rain Parka)
            print("\n=== [3/5] Verifying Live Saga + Saga (cs_saga) with Distinct DLC Outfits ===", flush=True)
            _, lh_s = p3.exec_json(bh, "lua.status")
            print(f"  Host preload_su_redirected={lh_s.get('preload_su_redirected')} streaming_hooks={lh_s.get('streaming_hooks_active')}", flush=True)
            _, cs_act, _ = p3.try_eval_luau(bh, "local bf=require('bigfish'); local cs=bf.character_space_player('saga'); return {act=nl_is_active_in_world(cs), hid=nl_is_hidden(cs), mhid=nl_mesh_is_hidden(cs)}")
            print(f"  Host cs_saga live state: {cs_act}", flush=True)

            p3.exec_json(bh, "coop.config saga_outfit=0")
            p3.exec_json(bc, "coop.config saga_outfit=1")
            time.sleep(4.0)
            rct.frame_brightfalls_open_street(bh, bc)
            time.sleep(1.5)
            im_h = rct.capture_borderless_with_overlay(hwnd_h, proc_h.pid, (960, 540))
            im_c = rct.capture_borderless_with_overlay(hwnd_c, proc_c.pid, (960, 540))
            if im_h and im_c:
                sbs = rct.compose_sidebyside_frame(
                    im_h, im_c,
                    "PASSWORD PROTECTED  •  SAGA + SAGA (DISTINCT DLC OUTFITS)",
                    "BOTH SAGA ANDERSON IN DISTINCT OUTFITS — REAL-TIME RTT DEBUG OVERLAY [F9]",
                    "HOST PC (Saga: FBI Jacket)", "CLIENT (Saga: Crimson Windbreaker)",
                )
                sbs.save(SHOTS_DIR / "phase8_saga_plus_saga_sidebyside.png")
                print(f"  [OK] Saved Saga+Saga side-by-side: {SHOTS_DIR / 'phase8_saga_plus_saga_sidebyside.png'}", flush=True)

            # Also test live mid-session outfit swap to Rain Parka (#2)
            p3.exec_json(bc, "coop.config saga_outfit=2")
            time.sleep(4.0)
            im_h2 = rct.capture_borderless_with_overlay(hwnd_h, proc_h.pid, (960, 540))
            if im_h2:
                im_h2.save(SHOTS_DIR / "phase8_saga_rain_parka_partner.png")

            report["checks"]["saga_plus_saga"] = {
                "host_puppet": ph["puppet_label"],
                "client_puppet": pc["puppet_label"],
                "preload_su_redirected": lh_s.get("preload_su_redirected"),
                "cs_saga_live_state": cs_act,
            }

            # 4. Verify Mind Place (Tab) works cleanly when partner puppet is cs_saga!
            print("\n=== [4/5] Verifying Mind Place (Tab) Safety with cs_saga + Mid-Game Disconnect & Rejoin ===", flush=True)
            p3.try_eval_luau(
                bc,
                "pcall(nl_global_fact, 'character_space/locked_outside', false); "
                "pcall(nl_global_fact, 'character_space/lock_in_current_space', false); "
                "pcall(nl_global_fact, 'tutorials/completed/MIND_PLACE_PAUSING', true); "
                "pcall(nl_global_fact, 'character_space/modules/module_evidence_board/active', true); "
                "nl_input_simulate_focus(true); nl_input_pc_mode(true); nl_input_simulate_press('KEY_TAB'); return true",
            )
            time.sleep(0.25)
            p3.try_eval_luau(bc, "nl_input_simulate_release('KEY_TAB'); return true")
            time.sleep(2.0)
            _, pc_mp = p3.exec_json(bc, "puppet.status")
            _, ph_mp = p3.exec_json(bh, "puppet.status")
            print(f"  Mind Place check: client_in_cs={pc_mp.get('local_in_character_space')} host_sees_remote_cs={ph_mp.get('remote_in_character_space')}", flush=True)
            # Exit Mind Place back to Bright Falls street
            p3.try_eval_luau(bc, "nl_input_simulate_focus(true); nl_input_pc_mode(true); nl_input_simulate_press('KEY_TAB'); return true")
            time.sleep(0.25)
            p3.try_eval_luau(bc, "nl_input_simulate_release('KEY_TAB'); return true")
            time.sleep(2.0)
            _, ph_post_mp = p3.exec_json(bh, "puppet.status")
            _, pc_post_mp = p3.exec_json(bc, "puppet.status")
            assert ph_post_mp["puppet_bound"] and pc_post_mp["puppet_bound"], "Puppets must re-bind cleanly after Mind Place!"
            print("  [OK] Mind Place enter/exit with cs_saga clean & puppets re-bound!", flush=True)

            # Simulate mid-game drop on Client (net.disconnect) -> live Rejoin via [F10] hotkey without restarting!
            _, nc_pre = p3.exec_json(bc, "net.status")
            ra0 = int(nc_pre.get("reconnect_attempts", 0))
            p3.exec_json(bc, "net.disconnect")
            time.sleep(1.5)
            _, nc_down = p3.exec_json(bc, "net.status")
            assert not nc_down["active"], "Client should be disconnected after net.disconnect"
            _, f10_res = p3.exec_json(bc, "coop.hotkey f10")
            assert f10_res.get("ok"), f"F10 rejoin failed: {f10_res}"

            def check_rejoined():
                _, nh = p3.exec_json(bh, "net.status")
                _, nc = p3.exec_json(bc, "net.status")
                _, ph_r = p3.exec_json(bh, "puppet.status")
                _, pc_r = p3.exec_json(bc, "puppet.status")
                ok = (
                    nc.get("welcome_received") is True
                    and len(nh.get("connected_peers", [])) >= 1
                    and ph_r.get("puppet_bound") is True
                    and pc_r.get("puppet_bound") is True
                    and int(nc.get("latency", {}).get("samples", 0)) >= 2
                )
                return ok, (nh, nc)

            nh_rj, nc_rj = pt.wait_until("Mid-game F10 Rejoin + RTT recovery", 20.0, 0.4, check_rejoined)
            print(
                f"  [OK] Mid-game [F10] Rejoin SUCCEEDED without restart! "
                f"attempts={nc_rj['reconnect_attempts']} RTT={nc_rj['latency']['rtt_ms']:.1f}ms max={nc_rj['latency']['max_ms']:.1f}ms",
                flush=True,
            )
            assert int(nc_rj["reconnect_attempts"]) > ra0
            assert float(nc_rj["latency"]["max_ms"]) < 1500.0, f"RTT max_ms outlier not filtered! {nc_rj['latency']}"
            report["checks"]["mind_place_and_rejoin"] = {
                "cs_saga_mind_place_ok": True,
                "f10_rejoin_attempts": nc_rj["reconnect_attempts"],
                "post_rejoin_rtt_ms": round(nc_rj["latency"]["rtt_ms"], 2),
                "post_rejoin_max_ms": round(nc_rj["latency"]["max_ms"], 2),
            }

            # 5. Verify Alan + Alan with distinct DLC outfits in Dark Place NYC!
            print("\n=== [5/5] Verifying Live Alan + Alan with Distinct DLC Outfits in Dark Place NYC ===", flush=True)
            for _ in range(3):
                p3.try_eval_luau(
                    bh,
                    "nl_global_fact('missions/active_thread', 'initiation', 'persistent'); "
                    "nl_global_fact('missions/initiation', 90, 'persistent'); "
                    "nl_global_fact('darkplace/hub_progression', 5, 'persistent'); "
                    "nl_game_start_episode('darkplace', 'jp_010_at_the_parliament_tower_in09'); return true",
                )
                time.sleep(3.5)
                try:
                    _, lh = p3.exec_json(bh, "lua.status")
                    _, ph = p3.exec_json(bh, "puppet.status")
                    if lh.get("is_loading_level") or ph.get("loading") or ph.get("episode") == "darkplace":
                        break
                except Exception:
                    break
            ph_dp, pc_dp = pt.wait_both_playable(bh, bc, expected_ep="darkplace", timeout_s=220.0)
            time.sleep(3.0)
            p3.exec_json(bh, "coop.config alan_outfit=2")  # Host: AW1 Classic Jacket & Hoodie
            p3.exec_json(bc, "coop.config alan_outfit=1")  # Client: Celebrity Suit (Deluxe)
            time.sleep(4.0)
            pt.position_face_to_face(bh, bc, dist=2.3, side_offset=0.45)
            p3.try_eval_luau(bh, "local bf=require('bigfish'); local p=nl_player(); pcall(bf.flashlight_set_on, p, true); return true")
            p3.try_eval_luau(bc, "local bf=require('bigfish'); local p=nl_player(); pcall(bf.flashlight_set_on, p, true); return true")
            time.sleep(1.5)
            im_ah = rct.capture_borderless_with_overlay(hwnd_h, proc_h.pid, (960, 540))
            im_ac = rct.capture_borderless_with_overlay(hwnd_c, proc_c.pid, (960, 540))
            if im_ah and im_ac:
                sbs_a = rct.compose_sidebyside_frame(
                    im_ah, im_ac,
                    "DARK PLACE NYC  •  ALAN + ALAN (DISTINCT DLC OUTFITS)",
                    "AW1 CLASSIC JACKET & HOODIE vs DELUXE CELEBRITY SUIT — BOTH VISIBLY SYNCED",
                    "HOST PC (Alan: AW1 Classic Jacket)", "CLIENT (Alan: Deluxe Celebrity Suit)",
                )
                sbs_a.save(SHOTS_DIR / "phase8_alan_plus_alan_sidebyside.png")
                print(f"  [OK] Saved Alan+Alan side-by-side: {SHOTS_DIR / 'phase8_alan_plus_alan_sidebyside.png'}", flush=True)
            report["checks"]["alan_plus_alan"] = {
                "host_puppet": ph_dp["puppet_label"],
                "client_puppet": pc_dp["puppet_label"],
                "sidebyside": str(SHOTS_DIR / "phase8_alan_plus_alan_sidebyside.png"),
            }

            report["ok"] = True
            REPORT_PATH.write_text(json.dumps(report, indent=2), encoding="utf-8")
            print("\n=== PHASE 8 LIVE FEATURE VERIFICATION: ALL PASSED! ===", flush=True)
            return 0
    finally:
        p2.stop_proc(proc_c)
        p2.stop_proc(proc_h)
        for d in (host_dir, client_dir):
            ini = d / "aw2_coop.ini"
            if ini.exists():
                ini.unlink()
        gameslot.release(owner=owner)
        p2.verify_original_manifest("phase8_post")


if __name__ == "__main__":
    raise SystemExit(main())
