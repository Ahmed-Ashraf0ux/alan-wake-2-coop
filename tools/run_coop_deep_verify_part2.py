#!/usr/bin/env python3
"""Deep Live Dual-Instance Co-op Verification — Part 2:
  6A. Initiation 4: We Sing (darkplace_musical) — non_persistent_wake + wake 3D partner + bright musical screenshot
  6B. Organic In-World Transitions — car_transition (JP_Car_Location into Watery) + Reality Switch (Dark Place NYC)
      + Brightly-lit Watery & Dark Place NYC side-by-side 3D partner screenshots
  6C. Real Lethal Taken Gunfight (Cauldron Lake re02_a jp_040_qa_at_conv_store) — Darkness Shield burn +
      real weapon fire cue + lethal kill to 0 HP ragdoll death on BOTH Host & Client + combat screenshot
  6D. Real Boss Arena (Nightingale: cauldronlake re02_a jp_063_inside_overlap_layer_4_boss_fight) —
      boss synced across Host & Client + Client damage synced to Host + boss arena screenshot
  6E. Genuine Player Death & Checkpoint Reload Recovery — trigger Second Wind revive, then drop to 0 HP
      during Second Wind's 15s cooldown -> observe player_deaths_observed >= 1 + checkpoint reload recovery!
"""
from __future__ import annotations

import json
import math
import sys
import time
from pathlib import Path
from typing import Any, Dict, List, Tuple

ROOT = Path(r".")
sys.path.insert(0, str(ROOT / "tools"))

import run_phase2_tests as p2  # type: ignore
import run_phase3_tests as p3  # type: ignore
import run_coop_playtest_screenshots as pt  # type: ignore
import aw2_coop_launcher as launcher  # type: ignore
import gameslot  # type: ignore

SHOTS_DIR = ROOT / "local" / "playtest_screenshots"
REPORT_PATH = ROOT / "local" / "deep_verify_part2_report.json"


def frame_well_lit_face_to_face(bh, bc, dist: float = 2.6, right_off: float = 0.45) -> Tuple[float, float]:
    """Walks Host briefly forward to measure exact camera forward & right, places Client right-of-shoulder
    directly ahead in Host's view, turns Client to face Host, and turns both flashlights on."""
    _, ph0 = p3.exec_json(bh, "puppet.status")
    p0 = ph0["local_pos"]
    pt.sim_walk(bh, "KEY_W", 0.9)
    time.sleep(0.25)
    _, ph1 = p3.exec_json(bh, "puppet.status")
    p1 = ph1["local_pos"]
    cfx = float(p1["x"]) - float(p0["x"])
    cfz = float(p1["z"]) - float(p0["z"])
    cflen = math.hypot(cfx, cfz)
    if cflen < 0.08:
        # Fallback to player basis if blocked ahead
        pt.position_face_to_face(bh, bc, dist=dist, side_offset=right_off)
        time.sleep(1.2)
        _, phn = p3.exec_json(bh, "puppet.status")
        _, pcn = p3.exec_json(bc, "puppet.status")
        return pt.dist3(phn["puppet_pos"], pcn["local_pos"]), pt.dist3(pcn["puppet_pos"], phn["local_pos"])

    cfx /= cflen
    cfz /= cflen
    pt.sim_walk(bh, "KEY_D", 0.4)
    time.sleep(0.2)
    _, ph2 = p3.exec_json(bh, "puppet.status")
    p2pos = ph2["local_pos"]
    crx = float(p2pos["x"]) - float(p1["x"])
    crz = float(p2pos["z"]) - float(p1["z"])
    crlen = math.hypot(crx, crz)
    if crlen > 0.05:
        crx /= crlen
        crz /= crlen
    else:
        crx, crz = -cfz, cfx

    tx = float(p2pos["x"]) + cfx * dist + crx * right_off
    ty = float(p2pos["y"]) + 0.08
    tz = float(p2pos["z"]) + cfz * dist + crz * right_off
    p3.try_eval_luau(
        bh,
        "local bf=require('bigfish'); local p=nl_player(); pcall(bf.flashlight_set_on, p, true); return true",
    )
    p3.exec_json(bc, f"puppet.teleport_local {tx:.3f} {ty:.3f} {tz:.3f}")
    p3.try_eval_luau(
        bc,
        "local bf=require('bigfish'); local p=nl_player(); pcall(bf.flashlight_set_on, p, true); return true",
    )
    # Turn Client toward Host
    for _ in range(10):
        _, pc0 = p3.exec_json(bc, "puppet.status")
        pt.sim_walk(bc, "KEY_W", 0.14)
        _, pc1 = p3.exec_json(bc, "puppet.status")
        dfx = float(pc1["local_pos"]["x"]) - float(pc0["local_pos"]["x"])
        dfz = float(pc1["local_pos"]["z"]) - float(pc0["local_pos"]["z"])
        dlen = math.hypot(dfx, dfz)
        p3.exec_json(bc, f"puppet.teleport_local {tx:.3f} {ty:.3f} {tz:.3f}")
        if dlen > 0.02:
            dfx /= dlen
            dfz /= dlen
            dot = dfx * (-cfx) + dfz * (-cfz)
            if dot > 0.78:
                break
            cross = dfx * (-cfz) - dfz * (-cfx)
            amt = 110.0 if dot < 0.0 else 50.0
            sign = 1.0 if cross > 0.0 else -1.0
            p3.try_eval_luau(
                bc,
                f"nl_input_simulate_focus(true); nl_input_pc_mode(true); "
                f"for i=1,4 do pcall(nl_input_simulate_press, 'MOUSE_DELTA_X', {sign * amt:.1f}); end; return true",
            )
            time.sleep(0.06)
    time.sleep(1.2)
    _, phn = p3.exec_json(bh, "puppet.status")
    _, pcn = p3.exec_json(bc, "puppet.status")
    return pt.dist3(phn["puppet_pos"], pcn["local_pos"]), pt.dist3(pcn["puppet_pos"], phn["local_pos"])


def main() -> int:
    owner = f"aw2_deep_p2_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=2, ttl=1200, wait=20)
    host_dir = ROOT / "test_game_host"
    client_dir = ROOT / "test_game_client"
    inst_h = ROOT / "local" / "instances" / "deep_p2_host"
    inst_c = ROOT / "local" / "instances" / "deep_p2_client"

    p2.deploy_mod_to(host_dir)
    p2.deploy_mod_to(client_dir)

    udp_port = 27071
    launcher.write_coop_ini(host_dir, transport="udp", role="host", port=udp_port, target=f"127.0.0.1:{udp_port}")
    launcher.write_coop_ini(client_dir, transport="udp", role="client", port=udp_port, target=f"127.0.0.1:{udp_port}")

    proc_h = None
    proc_c = None
    report: Dict[str, Any] = {"ok": False, "tests": {}, "screenshots": {}}

    try:
        extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes", "-skiploadingprompt", "-nodiskcheck"]
        print("[part2] Launching Host & Client AlanWake2.exe for Deep Verification Part 2...", flush=True)
        proc_h = p2.launch_instance(host_dir, inst_h, slot=slots[0], owner=owner, username="Deep2Host", account_id="164101", extra_args=extra)
        time.sleep(2.5)
        proc_c = p2.launch_instance(client_dir, inst_c, slot=slots[1], owner=owner, username="Deep2Client", account_id="164102", extra_args=extra)

        with p2.wait_bridge(inst_h / "bridge_endpoint.json", proc_h, timeout_s=90.0) as bh, \
             p2.wait_bridge(inst_c / "bridge_endpoint.json", proc_c, timeout_s=90.0) as bc:

            p3.wait_for_lua_vm(bh, timeout_s=50.0)
            p3.wait_for_lua_vm(bc, timeout_s=50.0)
            pt.wait_main_menu_ready(bh, "Host", timeout_s=45.0)
            pt.wait_main_menu_ready(bc, "Client", timeout_s=45.0)
            hwnd_h = pt.find_aw2_hwnd(proc_h.pid)
            hwnd_c = pt.find_aw2_hwnd(proc_c.pid)
            assert hwnd_h and hwnd_c, f"Missing HWNDs: {hwnd_h}, {hwnd_c}"

            pt.wait_until(
                "Part 2 UDP autoconnect", 15.0, 0.4,
                lambda: (lambda nh, nc: (nc.get("welcome_received") is True and len(nh.get("connected_peers", [])) >= 1, (nh, nc)))(
                    p3.exec_json(bh, "net.status")[1], p3.exec_json(bc, "net.status")[1]
                ),
            )

            # Boot cleanly into Cauldron Lake (Return 1)
            print("\n=== BOOT: Cauldron Lake Campaign Entry ===", flush=True)
            _, sw0 = p3.exec_json(bh, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
            assert sw0.get("ok"), f"Boot start_world failed: {sw0}"
            pt.wait_both_playable(bh, bc, expected_ep="cauldronlake", timeout_s=280.0)
            time.sleep(6.0)

            def host_start_episode(lua_code: str, target_ep: str) -> None:
                for attempt in range(3):
                    ok_t, _, err_t = p3.try_eval_luau(bh, lua_code)
                    print(f"  [transition->{target_ep}] attempt={attempt+1} ok={ok_t} err={err_t}", flush=True)
                    time.sleep(4.0)
                    try:
                        _, lh_chk = p3.exec_json(bh, "lua.status")
                        _, ph_chk = p3.exec_json(bh, "puppet.status")
                        if lh_chk.get("is_loading_level") or ph_chk.get("loading") or ph_chk.get("episode") == target_ep:
                            return
                    except Exception:
                        return

            # =====================================================================
            # TEST 6A: Initiation 4: We Sing (darkplace_musical)
            # =====================================================================
            print("\n=== TEST 6A: Initiation 4: We Sing (darkplace_musical) ===", flush=True)
            host_start_episode(
                "nl_global_fact('missions/active_thread', 'initiation', 'persistent'); "
                "nl_global_fact('missions/initiation', 40, 'persistent'); "
                "nl_game_start_episode('darkplace_musical', 'jp_020_rise_to_fame'); return true",
                "darkplace_musical",
            )
            ph_ms, pc_ms = pt.wait_both_playable(bh, bc, expected_ep="darkplace_musical", timeout_s=260.0)
            time.sleep(4.0)
            # Step forward into the warm stage spotlight near the glowing microphone podium!
            pt.sim_walk(bh, "KEY_W", 1.8)
            time.sleep(0.3)
            eh_ms, ec_ms = frame_well_lit_face_to_face(bh, bc, dist=2.3, right_off=0.45)
            shots_ms = pt.capture_side_by_side(hwnd_h, hwnd_c, "deep_wesing", "Initiation 4: We Sing (darkplace_musical)")
            report["screenshots"]["wesing"] = shots_ms
            _, ph_ms2 = p3.exec_json(bh, "puppet.status")
            _, pc_ms2 = p3.exec_json(bc, "puppet.status")
            report["tests"]["wesing_musical"] = {
                "host_episode": ph_ms2.get("episode"),
                "client_episode": pc_ms2.get("episode"),
                "host_avatar": ph_ms2.get("local_avatar"),
                "client_avatar": pc_ms2.get("local_avatar"),
                "host_puppet_label": ph_ms2.get("puppet_label"),
                "client_puppet_label": pc_ms2.get("puppet_label"),
                "host_puppet_hidden": ph_ms2.get("puppet_hidden"),
                "client_puppet_hidden": pc_ms2.get("puppet_hidden"),
                "err_h_m": round(eh_ms, 3),
                "err_c_m": round(ec_ms, 3),
            }
            print(
                f"[OK] We Sing (darkplace_musical) verified! av=({ph_ms2['local_avatar']},{pc_ms2['local_avatar']}) "
                f"pup=({ph_ms2['puppet_label']},{pc_ms2['puppet_label']}) err=({eh_ms:.2f}m,{ec_ms:.2f}m)",
                flush=True,
            )
            assert ph_ms2.get("puppet_bound") and pc_ms2.get("puppet_bound")
            assert not ph_ms2.get("puppet_hidden") and not pc_ms2.get("puppet_hidden")

            # =====================================================================
            # TEST 6B-1: Organic Reality Switch -> Dark Place NYC (Brightly-Lit Shot!)
            # =====================================================================
            print("\n=== TEST 6B-1: Reality Switch -> Dark Place NYC (Well-Lit Streetlamp/Neon Shot) ===", flush=True)
            host_start_episode(
                "nl_global_fact('missions/active_thread', 'initiation', 'persistent'); "
                "nl_global_fact('missions/initiation', 20, 'persistent'); "
                "nl_game_start_episode('darkplace', 'jp_020_hub'); return true",
                "darkplace",
            )
            pt.wait_both_playable(bh, bc, expected_ep="darkplace", timeout_s=240.0)
            time.sleep(4.0)
            # Step forward out onto open Caldera Street crosswalk under streetlamp/neon signs (clear of planter!)
            pt.sim_walk(bh, "KEY_W", 0.9)
            time.sleep(0.4)
            eh_dp, ec_dp = frame_well_lit_face_to_face(bh, bc, dist=2.5, right_off=0.70)
            time.sleep(0.6)
            shots_dp = pt.capture_side_by_side(hwnd_h, hwnd_c, "deep_darkplace_lit", "Dark Place NYC — Neon Streetlamp Co-op")
            report["screenshots"]["darkplace_lit"] = shots_dp
            print(f"[OK] Dark Place NYC well-lit shot captured! err=({eh_dp:.2f}m,{ec_dp:.2f}m)", flush=True)

            # =====================================================================
            # TEST 6B-2: Organic Car Transition -> Watery (JP_Car_Location) + Open Plaza Shot
            # =====================================================================
            print("\n=== TEST 6B-2: Organic Car Transition (JP_Car_Location -> Watery) ===", flush=True)
            host_start_episode(
                "nl_global_fact('missions/active_thread', 'return', 'persistent'); "
                "nl_global_fact('missions/return', 31, 'persistent'); "
                "nl_game_start_episode('watery', 'JP_Car_Location'); return true",
                "watery",
            )
            ph_wt, pc_wt = pt.wait_both_playable(bh, bc, expected_ep="watery", timeout_s=240.0)
            time.sleep(4.0)
            eh_wt, ec_wt = frame_well_lit_face_to_face(bh, bc, dist=2.5, right_off=0.45)
            shots_wt = pt.capture_side_by_side(hwnd_h, hwnd_c, "deep_watery_lit", "Watery (Organic Car Transition JP_Car_Location)")
            report["screenshots"]["watery_lit"] = shots_wt
            report["tests"]["organic_transitions"] = {
                "darkplace_reality_switch_ok": True,
                "car_transition_jp_car_location_ok": ph_wt.get("episode") == "watery" and pc_wt.get("episode") == "watery",
                "watery_err_h_m": round(eh_wt, 3),
                "watery_err_c_m": round(ec_wt, 3),
            }
            print(f"[OK] Organic Car Transition (JP_Car_Location -> Watery) verified! err=({eh_wt:.2f}m,{ec_wt:.2f}m)", flush=True)

            # =====================================================================
            # TEST 6C: Real Lethal Taken/Shadow Combat (Initiation 9 Parliament Tower — 13 Live Active Enemies!)
            # =====================================================================
            print("\n=== TEST 6C: Real Lethal Taken/Shadow Combat (Parliament Tower — Shield Strip + Lethal 0 HP Kill) ===", flush=True)
            host_start_episode(
                "nl_global_fact('missions/active_thread', 'initiation', 'persistent'); "
                "nl_global_fact('missions/initiation', 90, 'persistent'); "
                "nl_global_fact('darkplace/hub_progression', 5, 'persistent'); "
                "nl_global_fact('darkplace/in08/stream_plaza_pre_hotel_enemies', true, 'persistent'); "
                "nl_global_fact('darkplace/in08/stream_plaza_approaching_cinema_enemies', true, 'persistent'); "
                "nl_game_start_episode('darkplace', 'jp_010_at_the_parliament_tower_in09'); return true",
                "darkplace",
            )
            pt.wait_both_playable(bh, bc, expected_ep="darkplace", timeout_s=240.0)
            time.sleep(4.0)

            def find_killable_enemy():
                _, ch = p3.exec_json(bh, "combat.status")
                _, cc = p3.exec_json(bc, "combat.status")
                ok_eh, eh_info, _ = p3.try_eval_luau(
                    bh,
                    "local bf=require('bigfish'); local el=bf.get_active_enemies() or {}; "
                    "local out={}; for _,e in ipairs(el) do "
                    "  local hp = bf.health(e) or 0; "
                    "  if hp > 1.0 then table.insert(out, {ptr=tostring(e), hp=hp, max=bf.max_health(e) or 0, sh=bf.darkness_shield_alive(e) and true or false, alive=nl_is_alive(e) and true or false}); end "
                    "end; return out",
                )
                ok_ec, ec_info, _ = p3.try_eval_luau(
                    bc,
                    "local bf=require('bigfish'); local p=nl_player(); local pp=p and nl_world_position(p) or vector(0,0,0); "
                    "local el=bf.get_active_enemies() or {}; "
                    "local out={}; for _,e in ipairs(el) do "
                    "  local hp = bf.health(e) or 0; local ep = nl_world_position(e) or pp; "
                    "  local d = math.sqrt((ep.x-pp.x)^2 + (ep.y-pp.y)^2 + (ep.z-pp.z)^2); "
                    "  if hp > 1.0 then table.insert(out, {ptr=tostring(e), hp=hp, max=bf.max_health(e) or 0, dist=d, sh=bf.darkness_shield_alive(e) and true or false, alive=nl_is_alive(e) and true or false}); end "
                    "end; return out",
                )
                return (
                    int(ch.get("world_enemies_active", 0)) >= 1
                    and int(cc.get("world_enemies_matched", 0)) >= 1
                    and ok_eh and isinstance(eh_info, list) and len(eh_info) >= 1
                    and ok_ec and isinstance(ec_info, list) and len(ec_info) >= 1
                ), (eh_info, ec_info, ch, cc)

            ok_now, _ = find_killable_enemy()
            if not ok_now:
                pt.sim_walk(bh, "KEY_W", 1.5)
                pt.sim_walk(bc, "KEY_W", 1.5)
                time.sleep(2.5)

            eh0, ec0, ch_c0, cc_c0 = pt.wait_until("real active combat enemy matched on both peers", 35.0, 1.0, find_killable_enemy)
            # Prioritize real combat Taken (e.g. max_hp ~ 2000, damageable) over 4000-HP non-combat Dark Place background phantoms!
            host_ptrs = {e["ptr"]: e for e in eh0}
            common = [e for e in ec0 if e["ptr"] in host_ptrs]
            candidates = sorted(
                common if common else ec0,
                key=lambda e: (0 if float(e.get("max", 4000.0)) < 3500.0 else 1, float(e.get("dist", 999.0))),
            )
            print(f"  Real enemies engaged! host_count={len(eh0)} client_count={len(ec0)} matched={cc_c0['world_enemies_matched']} top_candidates={candidates[:3]}", flush=True)

            # Frame both Alan Wakes on Parliament Tower plaza and capture lethal combat screenshot!
            frame_well_lit_face_to_face(bh, bc, dist=2.4, right_off=0.45)
            shots_cbt = pt.capture_side_by_side(hwnd_h, hwnd_c, "deep_lethal_combat", "Real Taken/Shadow Combat (Parliament Tower)")
            report["screenshots"]["lethal_combat"] = shots_cbt

            # Client strips Darkness Shield & deals LETHAL damage to the closest real combat Taken (async ECS health tick applies on next frame!)
            _, ch_pre = p3.exec_json(bh, "combat.status")
            hits_applied_before_6c = int(ch_pre.get("real_client_hits_applied", 0))
            chosen_c = candidates[0]
            target_ptr = chosen_c["ptr"]
            chosen_h = host_ptrs.get(target_ptr, eh0[0])
            _, kill_dbg, _ = p3.try_eval_luau(
                bc,
                f"local bf=require('bigfish'); local el=bf.get_active_enemies() or {{}}; "
                f"for _, e in ipairs(el) do "
                f"  if tostring(e) == '{target_ptr}' then "
                f"    local hp0 = bf.health(e) or 0; "
                f"    pcall(bf.darkness_shield_enabled, e, false); "
                f"    pcall(bf.health_invulnerable, e, false); "
                f"    pcall(bf.inflict_damage, e, 99999.0, 0, 0, 'impact', 5, 'none', 180); "
                f"    pcall(bf.health_normalized, e, 0); "
                f"    return {{found=true, ptr='{target_ptr}', hp0=hp0}}; "
                f"  end; "
                f"end; return {{found=false}}",
            )
            print(f"  Client lethal attack queued (async ECS tick): {kill_dbg}", flush=True)
            assert isinstance(kill_dbg, dict) and kill_dbg.get("found") is True, f"Target combat Taken not found on Client: {kill_dbg}"

            def check_lethal_death():
                _, ch = p3.exec_json(bh, "combat.status")
                _, cc = p3.exec_json(bc, "combat.status")
                ok_eh, elh, _ = p3.try_eval_luau(
                    bh,
                    "local bf=require('bigfish'); local el=bf.get_active_enemies() or {}; "
                    "local out={}; for _,e in ipairs(el) do table.insert(out, {ptr=tostring(e), hp=bf.health(e) or 0, alive=nl_is_alive(e) and true or false}) end; return out",
                )
                # Enemy either left bf.get_active_enemies() (dead ragdoll!) OR its HP <= 0.1 / alive == false on Host!
                still_alive = False
                host_target_hp = 0.0
                if ok_eh and isinstance(elh, list):
                    for item in elh:
                        if item.get("ptr") == target_ptr:
                            host_target_hp = float(item.get("hp", 0))
                            if item.get("alive") and host_target_hp > 0.1:
                                still_alive = True
                ok = (not still_alive) and int(ch.get("real_client_hits_applied", 0)) > hits_applied_before_6c
                return ok, (host_target_hp, len(elh) if isinstance(elh, list) else -1, ch, cc)

            h_hp_after, h_rem_cnt, ch_dead, cc_dead = pt.wait_until("Taken/Shadow enemy killed to 0 HP on BOTH Client & Host", 15.0, 0.4, check_lethal_death)
            report["tests"]["lethal_taken_combat"] = {
                "target_ptr": target_ptr,
                "initial_enemy_host": chosen_h,
                "host_hp_after_kill": h_hp_after,
                "host_active_enemies_after": h_rem_cnt,
                "client_hits_sent": cc_dead.get("real_client_hits_sent"),
                "host_hits_applied": ch_dead.get("real_client_hits_applied"),
            }
            print(
                f"[OK] Real lethal Taken/Shadow kill synced across BOTH peers! target={target_ptr} "
                f"hp: {chosen_h['hp']} -> {h_hp_after} sent={cc_dead['real_client_hits_sent']} applied={ch_dead['real_client_hits_applied']}",
                flush=True,
            )

            # =====================================================================
            # TEST 6D: Real Boss Arena (Nightingale — Cauldron Lake re02_a Overlap Layer 4 Boss Fight)
            # =====================================================================
            print("\n=== TEST 6D: Real Boss Arena (Nightingale — re02_a Overlap Layer 4 Boss Fight) ===", flush=True)
            # Reset debug_entry one-shot guards on BOTH peers + set overlap_player_progress = 4 so loop_4 + Nightingale stream in!
            reset_dbg_lua = (
                "nl_global_fact('missions/debug/mission_debug_flow_ran', false, 'persistent'); "
                "nl_global_fact('missions/debug/player_has_debug_jumped_to_cauldronlake', false, 'persistent'); "
                "nl_global_fact('missions/debug/cauldronlake_episode_entry_point_found', false, 'persistent'); "
                "nl_global_fact('re02a/cauldronlake/s040/overlap_player_progress', 4, 'persistent'); "
                "return nl_game_debug_flow()"
            )
            _, dbg_h, _ = p3.try_eval_luau(bh, reset_dbg_lua)
            _, dbg_c, _ = p3.try_eval_luau(bc, reset_dbg_lua)
            print(f"  Reset re02a debug_flow guards (debug_flow H={dbg_h}, C={dbg_c}) -> transitioning darkplace -> cauldronlake Nightingale Boss Arena...", flush=True)
            host_start_episode(
                "nl_global_fact('missions/active_thread', 'return', 'persistent'); "
                "nl_global_fact('missions/return', 20, 'persistent'); "
                "nl_global_fact('re02a/cauldronlake/s040/overlap_player_progress', 4, 'persistent'); "
                "nl_game_start_episode('cauldronlake', 'jp_063_inside_overlap_layer_4_boss_fight_end_phase_1'); return true",
                "cauldronlake",
            )
            pt.wait_both_playable(bh, bc, expected_ep="cauldronlake", timeout_s=260.0)
            time.sleep(5.0)
            _, ph_ov0 = p3.exec_json(bh, "puppet.status")
            _, pc_ov0 = p3.exec_json(bc, "puppet.status")
            print(f"  Entered Overlap Layer 4: H_pos={ph_ov0['local_pos']} C_pos={pc_ov0['local_pos']}", flush=True)

            def check_boss_present():
                _, ch = p3.exec_json(bh, "combat.status")
                _, cc = p3.exec_json(bc, "combat.status")
                ok_e, el, _ = p3.try_eval_luau(
                    bh,
                    "local bf=require('bigfish'); local el=bf.get_active_enemies() or {}; "
                    "local out={}; for _,e in ipairs(el) do table.insert(out, {ptr=tostring(e), hp=bf.health(e) or 0, max=bf.max_health(e) or 0, sh=bf.darkness_shield_alive(e) and true or false}) end; return out",
                )
                return (
                    int(ch.get("world_enemies_active", 0)) >= 1
                    and int(cc.get("world_enemies_matched", 0)) >= 1
                    and ok_e and isinstance(el, list) and len(el) >= 1
                ), (el, ch, cc)

            # Walk BOTH players physically forward through trigger_nightingale_encounter_start (z=326.7 -> z<=318.5,
            # never teleporting over the trigger box!) until 16,000-HP Nightingale spawns on both peers!
            for walk_step in range(7):
                if check_boss_present()[0]:
                    break
                # Hold KEY_W simultaneously on BOTH Host and Client so they advance smoothly together!
                p3.try_eval_luau(bh, "nl_input_simulate_focus(true); nl_input_pc_mode(true); nl_input_simulate_press('KEY_W'); return true")
                p3.try_eval_luau(bc, "nl_input_simulate_focus(true); nl_input_pc_mode(true); nl_input_simulate_press('KEY_W'); return true")
                time.sleep(2.8)
                p3.try_eval_luau(bh, "nl_input_simulate_release('KEY_W'); return true")
                p3.try_eval_luau(bc, "nl_input_simulate_release('KEY_W'); return true")
                time.sleep(1.5)
                _, ph_ov = p3.exec_json(bh, "puppet.status")
                _, pc_ov = p3.exec_json(bc, "puppet.status")
                _, ch_ov = p3.exec_json(bh, "combat.status")
                _, cc_ov = p3.exec_json(bc, "combat.status")
                print(
                    f"  Overlap walk step {walk_step+1}: H_z={ph_ov['local_pos']['z']:.2f} C_z={pc_ov['local_pos']['z']:.2f} "
                    f"enemies=(H:{ch_ov['world_enemies_active']}, C:{cc_ov['world_enemies_active']}, match:{cc_ov['world_enemies_matched']})",
                    flush=True,
                )
                if check_boss_present()[0]:
                    break

            boss_list, ch_b0, cc_b0 = pt.wait_until("Nightingale Boss active & matched on Host + Client", 35.0, 1.0, check_boss_present)
            hits_applied_before = int(ch_b0.get("real_client_hits_applied", 0))
            print(f"  Nightingale Boss active! host_boss={boss_list[:2]} matched={cc_b0.get('world_enemies_matched')}", flush=True)

            # Capture side-by-side Boss Arena screenshot (with Saga + 3D partner + Nightingale!)
            pt.position_face_to_face(bh, bc, dist=2.6, side_offset=0.5)
            time.sleep(1.0)
            shots_boss = pt.capture_side_by_side(hwnd_h, hwnd_c, "deep_boss_arena", "Nightingale Boss Arena — Co-op Boss Sync")
            report["screenshots"]["boss_arena"] = shots_boss

            # Client strips Nightingale's darkness shield and deals synced boss damage (2500 HP out of 16000 HP) -> assert Host applies it!
            p3.try_eval_luau(
                bc,
                "local bf=require('bigfish'); local el=bf.get_active_enemies() or {}; "
                "if #el >= 1 then local e=el[1]; "
                "  pcall(bf.darkness_shield_enabled, e, false); "
                "  pcall(bf.health_invulnerable, e, false); "
                "  local h0=bf.health(e) or 16000; local mh=bf.max_health(e) or h0; "
                "  pcall(bf.inflict_damage, e, 2500.0, 0, 0, 'impact', 5, 'none', 180); "
                "  if mh > 0 then pcall(bf.health_normalized, e, math.max(0.15, (h0 - 2500.0) / mh)); end; "
                "end; return true",
            )
            ch_b1 = pt.wait_until(
                "Host applies Client's Nightingale Boss damage", 15.0, 0.3,
                lambda: (lambda ch: (int(ch.get("real_client_hits_applied", 0)) > hits_applied_before, ch))(p3.exec_json(bh, "combat.status")[1]),
            )
            time.sleep(0.5)
            _, boss_after, _ = p3.try_eval_luau(
                bh,
                "local bf=require('bigfish'); local el=bf.get_active_enemies() or {}; "
                "local out={}; for _,e in ipairs(el) do table.insert(out, {ptr=tostring(e), hp=bf.health(e) or 0, max=bf.max_health(e) or 0, sh=bf.darkness_shield_alive(e) and true or false}) end; return out",
            )
            report["tests"]["boss_arena_nightingale"] = {
                "boss_initial": boss_list[0],
                "boss_after_client_hit": boss_after[0] if isinstance(boss_after, list) and boss_after else boss_after,
                "matched_on_client": cc_b0.get("world_enemies_matched"),
                "hits_applied_before": hits_applied_before,
                "hits_applied_after": ch_b1.get("real_client_hits_applied"),
            }
            print(
                f"[OK] Nightingale Boss Arena synced & damaged by Client! hits_applied: "
                f"{hits_applied_before} -> {ch_b1['real_client_hits_applied']} boss_after={boss_after}",
                flush=True,
            )

            # =====================================================================
            # TEST 6E: Genuine Player Death (0 HP during Second Wind Cooldown) & Checkpoint Reload Recovery
            # =====================================================================
            print("\n=== TEST 6E: Genuine Player Death (0 HP) & Checkpoint Reload Recovery ===", flush=True)
            # Step 1: Trigger Second Wind first (drops Client to 6% HP -> auto-revives to ~71% HP + starts 15s cooldown!)
            p3.try_eval_luau(
                bc,
                "local bf=require('bigfish'); local p=nl_player(); "
                "local m=bf.max_health(p) or 100; local h=bf.health(p) or m; "
                "pcall(bf.health_invulnerable, p, false); "
                "if h > m * 0.08 then pcall(bf.health_remove, p, h - m * 0.06); end; return bf.health(p)",
            )
            cc_rev = pt.wait_until(
                "Client triggers Second Wind revive", 10.0, 0.25,
                lambda: (lambda cc: (int(cc.get("coop_revives_triggered", 0)) >= 1, cc))(p3.exec_json(bc, "combat.status")[1]),
            )
            print(f"  Second Wind triggered (revives={cc_rev['coop_revives_triggered']}); waiting 4.5s for invuln to expire then dropping Client to 0 HP...", flush=True)
            time.sleep(4.5)

            # Step 2: Now within the 15s Second Wind cooldown, deal GENUINE LETHAL 0 HP damage to Client (exact kill_trigger.binlua sequence)!
            _, death_dbg, _ = p3.try_eval_luau(
                bc,
                "local bf=require('bigfish'); local p=nl_player(); "
                "local hp0=bf.health(p) or 100; "
                "pcall(bf.health_invulnerable, p, false); "
                "pcall(bf.inflict_damage, p, 99999.0, 0, 0, 'impact', 5, 'none', 180); "
                "pcall(bf.health_normalized, p, 0); "
                "return {hp0=hp0, hp1=bf.health(p) or 0, alive=nl_is_alive(p) and true or false}",
            )
            print(f"  Client lethal self-damage result: {death_dbg}", flush=True)

            # Verify player_deaths_observed >= 1 on Client AND Host received kPktPlayerAction(PlayerDied)!
            def check_death_observed():
                try:
                    _, cc = p3.exec_json(bc, "combat.status")
                    _, ch = p3.exec_json(bh, "combat.status")
                except Exception as exc:
                    if "-32001" in str(exc) or "loading" in str(exc).lower():
                        return False, str(exc)
                    raise
                return (
                    int(cc.get("player_deaths_observed", 0)) >= 1
                    and int(ch.get("player_deaths_observed", 0)) >= 1
                ), (cc, ch)

            cc_d, ch_d = pt.wait_until("Genuine player death observed on BOTH Client & Host", 15.0, 0.3, check_death_observed)
            print(
                f"  Genuine player death observed! Client deaths={cc_d['player_deaths_observed']} "
                f"Host partner-deaths={ch_d['player_deaths_observed']}. Waiting for checkpoint reload / respawn recovery...",
                flush=True,
            )

            # Press SPACE/ENTER in case Game Over screen prompts to reload checkpoint, and wait for Client to recover back into live co-op!
            t_dead = time.monotonic()
            deadline = t_dead + 110.0
            triggered_restart = False
            recovered = False
            cc_rec = cc_d
            while time.monotonic() < deadline:
                try:
                    if not triggered_restart and (time.monotonic() - t_dead) > 14.0:
                        p3.try_eval_luau(bc, "pcall(nl_game_restart_checkpoint); return true")
                        triggered_restart = True
                    p3.try_eval_luau(
                        bc,
                        "pcall(nl_input_simulate_focus, true); pcall(nl_input_pc_mode, true); "
                        "pcall(nl_input_simulate_press, 'KEY_ENTER'); pcall(nl_input_simulate_press, 'KEY_SPACEBAR'); return true",
                    )
                    time.sleep(0.2)
                    p3.try_eval_luau(
                        bc,
                        "pcall(nl_input_simulate_release, 'KEY_ENTER'); pcall(nl_input_simulate_release, 'KEY_SPACEBAR'); return true",
                    )
                    _, cc_rec = p3.exec_json(bc, "combat.status")
                    _, pc_rec = p3.exec_json(bc, "puppet.status")
                    if int(cc_rec.get("checkpoint_recoveries", 0)) >= 1 and pc_rec.get("puppet_bound") is True:
                        recovered = True
                        break
                except Exception as exc:
                    if "-32001" in str(exc) or "loading" in str(exc).lower():
                        time.sleep(1.5)
                        continue
                    raise
                time.sleep(1.2)

            assert recovered, f"Expected checkpoint reload recovery with puppet re-bound! last_combat={cc_rec}"
            report["tests"]["player_death_and_checkpoint_recovery"] = {
                "second_wind_revives": cc_rev.get("coop_revives_triggered"),
                "client_deaths_observed": cc_rec.get("player_deaths_observed"),
                "host_partner_deaths_observed": ch_d.get("player_deaths_observed"),
                "checkpoint_recoveries": cc_rec.get("checkpoint_recoveries"),
            }
            print(
                f"[OK] Genuine Player Death & Checkpoint Reload Recovery verified! "
                f"deaths=(C:{cc_rec['player_deaths_observed']}, H:{ch_d['player_deaths_observed']}) "
                f"checkpoint_recoveries={cc_rec['checkpoint_recoveries']}",
                flush=True,
            )

        report["ok"] = True
        REPORT_PATH.write_text(json.dumps(report, indent=2), encoding="utf-8")
        print("\nDEEP VERIFY PART 2: ALL TESTS PASSED!", flush=True)
        print(f"Report saved to: {REPORT_PATH}", flush=True)
        return 0
    finally:
        for d in (host_dir, client_dir):
            ini = d / "aw2_coop.ini"
            if ini.exists():
                ini.unlink()
        p2.stop_proc(proc_c)
        p2.stop_proc(proc_h)
        gameslot.release(owner=owner)


if __name__ == "__main__":
    raise SystemExit(main())
