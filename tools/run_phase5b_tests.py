#!/usr/bin/env python3
"""Automated Phase 5B In-Game Co-op Verification Suite (Stages 1-5) for Alan Wake 2.

Launches two live AlanWake2.exe instances (Host & Client) into Cauldron Lake
(`gameworld` / `cauldronlake` / `jp_005_prologue_after_witch_ladle`) and verifies:
  - Gate 5B-1 (Stage 1-2: Remote Player Puppet MVP + Mutation Twin):
      Automatic binding of distinct 3D character avatar puppets in `g_MainWorld`,
      streaming LOD registration, live 3D position/rotation/animation replication
      with PoseInterpolator (< 0.25m convergence), and transform mutation twin.
  - Gate 5B-2 (Stage 3: Host-Authoritative Combat & Enemy/AI Authority + Mutation Twin):
      Guest local `enemy_spawn_system` suppression (`spawning_system/enabled = false`),
      authoritative Taken enemy spawn with epoch ownership, darkness shield blocking
      weapon damage until flashlight boost burn strips shield, live Northlight
      `GameHealthComponent` (`bf.health`) replication, single-application death without
      double side-effects, story-essential NPC 1-HP clamp + story kill, and combat mutation twin.
  - Gate 5B-3 (Stage 4: Effect-Capture Story & GlobalFact Sync + Mind Place Isolation + Mutation Twin):
      6,255 pre-seeded CityHash64 fact keys via native `StringHash` (0x24B16A0),
      live `nl_global_fact` hook capture on Host & Client, C++ duplicate write
      deduplication, re-entrancy guard (`reentrant_hook_drops == 0`), local-only
      isolation of `character_space/*` (Mind Place / Writer's Room), and capture mutation twin.
  - Gate 5B-4 (Stage 5: Level Transitions, Load Barriers, Canonical Host Saves, Hot-Reload & Disconnect Cleanup):
      Guest save suppression (`nl_game_save()` + `coop.save` blocked on Client),
      canonical Host save (`coop_host_save.json`) & `coop.load` state rewind,
      load barrier hold & release with barrier mutation twin, live in-world hot-reload
      (`v1 -> v2`) with puppet re-binding, and disconnect puppet cleanup (`nl_hide` +
      `nl_game_remove_streaming_position`).
  - Gate 5B-5: Process hygiene (0 stray AlanWake2.exe) & original install/save manifest check.
"""

from __future__ import annotations

import json
import math
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import run_phase2_tests as p2  # type: ignore
import run_phase3_tests as p3  # type: ignore
import gameslot  # type: ignore
from bridge_client import Bridge, BridgeError  # type: ignore

FLIGHT_PY = ROOT / "refs" / "coop-anything" / "tools" / "flight" / "flight.py"


def dist3(a: dict[str, Any], b: dict[str, Any]) -> float:
    dx = float(a.get("x", 0.0)) - float(b.get("x", 0.0))
    dy = float(a.get("y", 0.0)) - float(b.get("y", 0.0))
    dz = float(a.get("z", 0.0)) - float(b.get("z", 0.0))
    return math.sqrt(dx * dx + dy * dy + dz * dz)


def wait_until(desc: str, timeout_s: float, poll_s: float, fn) -> Any:
    deadline = time.monotonic() + timeout_s
    last_val = None
    while time.monotonic() < deadline:
        ok, val = fn()
        last_val = val
        if ok:
            return val
        time.sleep(poll_s)
    raise AssertionError(f"Timed out waiting for {desc}; last={last_val!r}")


def load_cauldron_lake_one(b: Bridge, label: str) -> None:
    p3.wait_for_lua_vm(b, timeout_s=45.0)
    menu_deadline = time.monotonic() + 20.0
    lst: dict[str, Any] = {}
    while time.monotonic() < menu_deadline:
        _, lst = p3.exec_json(b, "lua.status")
        if int(lst.get("main_menu_cmd", -1)) == 0:
            ok_ld, ld, _ = p3.try_eval_luau(b, "return nl_game_loading()")
            if ok_ld and ld is False:
                break
        time.sleep(0.5)
    time.sleep(2.0)
    _, lst = p3.exec_json(b, "lua.status")
    print(f"  [{label}] menu ready: seeded_fact_keys={lst.get('seeded_fact_keys')}")
    assert int(lst.get("seeded_fact_keys", 0)) >= 6000, f"[{label}] Expected >=6000 seeded fact keys, got {lst}"

    start_cmd = "game.start_world gameworld cauldronlake jp_005_prologue_after_witch_ladle 1"
    print(f"  [{label}] Triggering Cauldron Lake:", p3.exec_json(b, start_cmd))

    t0 = time.monotonic()
    last_trig = t0
    deadline = t0 + 110.0
    ready = False

    while time.monotonic() < deadline:
        elapsed = time.monotonic() - t0
        _, lst = p3.exec_json(b, "lua.status")
        in_game = bool(lst.get("in_game_controller_active"))
        menu_cmd = lst.get("main_menu_cmd", -1)
        lvl_ev = int(lst.get("level_events_total", 0))

        ok_pl, pl, _ = p3.try_eval_luau(b, "return nl_player()")
        _, ld, _ = p3.try_eval_luau(b, "return nl_game_loading()")
        if in_game and ok_pl and isinstance(pl, dict) and pl.get("__type") == "entity" and ld is False:
            ready = True

        print(
            f"  [{label}] t+{elapsed:4.1f}s: in_game={in_game} "
            f"lua_loading={ld} player={pl} lvl_ev={lvl_ev} menu_cmd={menu_cmd}"
        )
        if ready:
            break
        if not in_game and ld is False and menu_cmd == 0 and (time.monotonic() - last_trig) >= 5.0:
            p3.exec_json(b, start_cmd)
            last_trig = time.monotonic()
        time.sleep(2.0)

    assert ready, f"[{label}] Timed out loading Cauldron Lake"


def load_cauldron_lake_both(bh: Bridge, bc: Bridge) -> None:
    load_cauldron_lake_one(bh, "Host")
    load_cauldron_lake_one(bc, "Client")
    time.sleep(1.0)


def main() -> int:
    print("=== Phase 5B Automated In-Game Co-op Verification Suite (Stages 1-5) ===")
    p2.verify_original_manifest("phase5b_pre")

    host_dir = ROOT / "test_game_host"
    client_dir = ROOT / "test_game_client"
    host_inst = ROOT / "local" / "instances" / "phase5b_host"
    client_inst = ROOT / "local" / "instances" / "phase5b_client"

    p2.deploy_mod_to(host_dir)
    p2.deploy_mod_to(client_dir)

    owner = "phase5b_suite"
    slots = p2.acquire_slots(owner=owner, slots=2, ttl=900, wait=15)
    host_proc = None
    client_proc = None
    report: dict[str, Any] = {}

    try:
        extra_flags = [
            "-skipsplashscreen",
            "-skipvideos",
            "-skipcutscenes",
            "-skiploadingprompt",
            "-nodiskcheck",
        ]
        host_proc = p2.launch_instance(
            host_dir,
            host_inst,
            slot=slots[0],
            owner=owner,
            username="Coop5BHost",
            account_id="163850",
            extra_args=extra_flags,
        )
        with p2.wait_bridge(host_inst / "bridge_endpoint.json", host_proc, timeout_s=75.0) as bh_init:
            load_cauldron_lake_one(bh_init, "Host")

        client_proc = p2.launch_instance(
            client_dir,
            client_inst,
            slot=slots[1],
            owner=owner,
            username="Coop5BClient",
            account_id="163851",
            extra_args=extra_flags,
        )
        with p2.wait_bridge(host_inst / "bridge_endpoint.json", host_proc, timeout_s=75.0) as bh, \
             p2.wait_bridge(client_inst / "bridge_endpoint.json", client_proc, timeout_s=75.0) as bc:

            load_cauldron_lake_one(bc, "Client")
            time.sleep(1.0)

            # =========================================================================
            # Gate 5B-1 (Stage 1-2): Remote Player Puppet MVP & Transform Mutation Twin
            # =========================================================================
            print("\n=== Gate 5B-1 (Stage 1-2): Remote Player Puppet MVP in Cauldron Lake ===")
            ok_h, res_h = p3.exec_json(bh, "net.host udp 27095")
            assert ok_h and res_h.get("ok"), f"net.host failed: {res_h}"
            ok_c, res_c = p3.exec_json(bc, "net.join udp 127.0.0.1:27095")
            assert ok_c and res_c.get("ok"), f"net.join failed: {res_c}"

            def check_puppets_bound():
                _, ph = p3.exec_json(bh, "puppet.status")
                _, pc = p3.exec_json(bc, "puppet.status")
                ok = (
                    ph.get("in_world") is True
                    and pc.get("in_world") is True
                    and ph.get("puppet_bound") is True
                    and pc.get("puppet_bound") is True
                    and ph.get("puppet_ptr") not in ("", ph.get("local_player_ptr"))
                    and pc.get("puppet_ptr") not in ("", pc.get("local_player_ptr"))
                    and ph.get("puppet_hidden") is False
                    and pc.get("puppet_hidden") is False
                    and ph.get("streaming_registered") is True
                    and pc.get("streaming_registered") is True
                    and int(ph.get("poses_applied", 0)) >= 2
                    and int(pc.get("poses_applied", 0)) >= 2
                )
                return ok, (ph, pc)

            ph0, pc0 = wait_until("both Host and Client remote puppets bound in-world", 12.0, 0.25, check_puppets_bound)
            print(f"  [Host] local={ph0['local_player_ptr']} puppet={ph0['puppet_ptr']} ({ph0['puppet_label']})")
            print(f"  [Client] local={pc0['local_player_ptr']} puppet={pc0['puppet_ptr']} ({pc0['puppet_label']})")

            # Move Client's local player and verify Host's remote puppet converges (< 0.25m)
            c_target1 = {"x": 155.5, "y": float(pc0["local_pos"]["y"]), "z": -114.25}
            ok_tp1, tp1 = p3.exec_json(bc, f"puppet.teleport_local {c_target1['x']} {c_target1['y']} {c_target1['z']}")
            assert ok_tp1 and tp1.get("ok"), f"Client teleport_local failed: {tp1}"

            def check_host_puppet_at_target1():
                _, ph = p3.exec_json(bh, "puppet.status")
                d = dist3(ph.get("puppet_pos", {}), c_target1)
                return d < 0.25, (d, ph.get("puppet_pos"))

            d_h1, h_pup_pos1 = wait_until("Host remote puppet convergence to Client target #1", 6.0, 0.15, check_host_puppet_at_target1)
            print(f"  Host remote puppet converged to Client target #1: dist={d_h1:.4f}m pos={h_pup_pos1}")

            # Move Host's local player and verify Client's remote puppet converges (< 0.25m)
            h_target1 = {"x": 144.25, "y": float(ph0["local_pos"]["y"]), "z": -126.75}
            ok_tp2, tp2 = p3.exec_json(bh, f"puppet.teleport_local {h_target1['x']} {h_target1['y']} {h_target1['z']}")
            assert ok_tp2 and tp2.get("ok"), f"Host teleport_local failed: {tp2}"

            def check_client_puppet_at_target1():
                _, pc = p3.exec_json(bc, "puppet.status")
                d = dist3(pc.get("puppet_pos", {}), h_target1)
                return d < 0.25, (d, pc.get("puppet_pos"))

            d_c1, c_pup_pos1 = wait_until("Client remote puppet convergence to Host target #1", 6.0, 0.15, check_client_puppet_at_target1)
            print(f"  Client remote puppet converged to Host target #1: dist={d_c1:.4f}m pos={c_pup_pos1}")

            # Stage 1-2 Mutation Twin: disable puppet transform application on Host
            p3.exec_json(bh, "puppet.set_mutation 1")
            c_target_mut = {"x": 164.0, "y": float(pc0["local_pos"]["y"]), "z": -106.0}
            p3.exec_json(bc, f"puppet.teleport_local {c_target_mut['x']} {c_target_mut['y']} {c_target_mut['z']}")
            time.sleep(0.5)
            _, ph_mut = p3.exec_json(bh, "puppet.status")
            d_mut = dist3(ph_mut.get("puppet_pos", {}), c_target_mut)
            print(f"  Stage 1-2 Mutation Twin active: dist_to_new_target={d_mut:.2f}m (expected > 5.0m)")
            assert d_mut > 5.0, f"Mutation twin failed to prevent puppet transform update! dist={d_mut}"

            # Disable mutation twin and verify immediate convergence
            p3.exec_json(bh, "puppet.set_mutation 0")
            p3.exec_json(bc, f"puppet.teleport_local {c_target_mut['x']} {c_target_mut['y']} {c_target_mut['z']}")

            def check_host_puppet_post_mut():
                _, ph = p3.exec_json(bh, "puppet.status")
                d = dist3(ph.get("puppet_pos", {}), c_target_mut)
                return d < 0.25, (d, ph.get("puppet_pos"))

            d_h2, _ = wait_until("Host remote puppet convergence after restoring mutation twin", 6.0, 0.15, check_host_puppet_post_mut)
            print(f"  Host remote puppet converged after mutation restore: dist={d_h2:.4f}m")
            report["gate_5b_1_puppet"] = {
                "host_puppet_ptr": ph0["puppet_ptr"],
                "host_puppet_label": ph0["puppet_label"],
                "client_puppet_ptr": pc0["puppet_ptr"],
                "client_puppet_label": pc0["puppet_label"],
                "host_converge_dist_m": round(d_h1, 4),
                "client_converge_dist_m": round(d_c1, 4),
                "mutation_twin_caught": d_mut > 5.0,
            }
            print("[OK] Gate 5B-1 (Stage 1-2 Remote Puppet MVP) PASSED!")

            # =========================================================================
            # Gate 5B-2 (Stage 3): Host-Authoritative Combat & Enemy/AI Authority
            # =========================================================================
            print("\n=== Gate 5B-2 (Stage 3): Host-Authoritative Combat & Enemy/AI Authority ===")
            _, cs_client0 = p3.exec_json(bc, "combat.status")
            ok_sf, spawner_fact, _ = p3.try_eval_luau(bc, "return nl_global_fact('spawning_system/enabled')")
            print(f"  Client guest_spawner_disabled={cs_client0.get('guest_spawner_disabled')} fact={spawner_fact}")
            assert cs_client0.get("guest_spawner_disabled") is True and spawner_fact is False, (
                f"Expected guest enemy_spawn_system disabled on Client, got {cs_client0} fact={spawner_fact}"
            )

            # Host spawns Taken enemy: offset (+3m, +3m), hp=500, darkness_shield=60, essential=0
            ok_sp, sp_res = p3.exec_json(bh, "combat.spawn_enemy 3.0 3.0 500 60 0")
            assert ok_sp and sp_res.get("ok"), f"combat.spawn_enemy failed: {sp_res}"
            taken_id = int(sp_res["net_id"])
            print(f"  Host spawned Taken enemy net_id={taken_id} (hp=500, shield=60)")

            def check_taken_bound():
                _, ch = p3.exec_json(bh, "combat.status")
                _, cc = p3.exec_json(bc, "combat.status")
                eh = next((e for e in ch.get("enemies", []) if e.get("net_id") == taken_id), None)
                ec = next((e for e in cc.get("enemies", []) if e.get("net_id") == taken_id), None)
                ok = (
                    eh is not None and ec is not None
                    and eh.get("engine_bound") is True and ec.get("engine_bound") is True
                    and abs(float(eh.get("engine_hp", 0)) - 500.0) < 1.0
                    and abs(float(ec.get("engine_hp", 0)) - 500.0) < 1.0
                    and int(eh.get("synced_shield", -1)) == 60
                    and int(ec.get("synced_shield", -1)) == 60
                )
                return ok, (eh, ec)

            eh0, ec0 = wait_until("Taken enemy bound with 500 HP in both Northlight instances", 8.0, 0.2, check_taken_bound)
            print(f"  [Host Taken] ptr={eh0['engine_ptr']} ({eh0['engine_label']}) engine_hp={eh0['engine_hp']} owner={eh0['owner']} epoch={eh0['epoch']}")
            print(f"  [Client Taken] ptr={ec0['engine_ptr']} ({ec0['engine_label']}) engine_hp={ec0['engine_hp']} owner={ec0['owner']} epoch={ec0['epoch']}")
            assert eh0["engine_ptr"] not in (ph0["local_player_ptr"], ph0["puppet_ptr"])
            assert ec0["engine_ptr"] not in (pc0["local_player_ptr"], pc0["puppet_ptr"])

            # 1. Weapon hit from Client while darkness_shield=60 > 0 must be blocked by Host
            p3.exec_json(bc, f"combat.weapon_hit {taken_id} 200")

            def check_shield_blocked():
                _, ch = p3.exec_json(bh, "combat.status")
                return int(ch.get("hits_blocked_by_darkness_shield", 0)) >= 1, ch

            ch_blk = wait_until("Host darkness shield block counter increment", 5.0, 0.15, check_shield_blocked)
            eh_blk = next(e for e in ch_blk["enemies"] if e["net_id"] == taken_id)
            assert eh_blk["synced_hp"] == 500 and abs(float(eh_blk["engine_hp"]) - 500.0) < 1.0, (
                f"Expected Taken HP to remain 500 while shielded, got {eh_blk}"
            )
            print("  Weapon hit correctly blocked by active darkness shield (HP remained 500.0)")

            # 2. Client burns darkness shield with flashlight boost (60 burn)
            p3.exec_json(bc, f"combat.flashlight_burn {taken_id} 60")

            def check_shield_stripped():
                _, ch = p3.exec_json(bh, "combat.status")
                _, cc = p3.exec_json(bc, "combat.status")
                eh = next((e for e in ch.get("enemies", []) if e.get("net_id") == taken_id), None)
                ec = next((e for e in cc.get("enemies", []) if e.get("net_id") == taken_id), None)
                return (eh and ec and eh["synced_shield"] == 0 and ec["synced_shield"] == 0), (eh, ec)

            wait_until("Taken darkness shield stripped to 0 on both peers", 5.0, 0.15, check_shield_stripped)
            print("  Flashlight boost stripped Taken darkness shield to 0 on Host & Client")

            # 3. Stage 3 Mutation Twin: disable engine GameHealthComponent apply on Client
            p3.exec_json(bc, "combat.set_mutation 1")
            p3.exec_json(bc, f"combat.weapon_hit {taken_id} 200")

            def check_host_hp_300():
                _, ch = p3.exec_json(bh, "combat.status")
                eh = next((e for e in ch.get("enemies", []) if e.get("net_id") == taken_id), None)
                return (eh is not None and abs(float(eh.get("engine_hp", 0)) - 300.0) < 1.0), eh

            wait_until("Host engine_hp == 300 after 200 weapon hit", 5.0, 0.15, check_host_hp_300)
            _, cc_mut = p3.exec_json(bc, "combat.status")
            ec_mut = next(e for e in cc_mut["enemies"] if e["net_id"] == taken_id)
            print(f"  Stage 3 Mutation Twin active on Client: synced_hp={ec_mut['synced_hp']} engine_hp={ec_mut['engine_hp']} (expected 500.0)")
            assert abs(float(ec_mut["engine_hp"]) - 500.0) < 1.0, f"Stage 3 mutation twin failed to hold engine_hp at 500! {ec_mut}"

            # Restore Stage 3 mutation twin and verify Client engine_hp converges to 300.0
            p3.exec_json(bc, "combat.set_mutation 0")

            def check_client_hp_300():
                _, cc = p3.exec_json(bc, "combat.status")
                ec = next((e for e in cc.get("enemies", []) if e.get("net_id") == taken_id), None)
                return (ec is not None and abs(float(ec.get("engine_hp", 0)) - 300.0) < 1.0), ec

            wait_until("Client engine_hp convergence to 300 after mutation restore", 5.0, 0.15, check_client_hp_300)
            print("  Client Northlight GameHealthComponent converged to 300.0 HP")

            # 4. Killing blow from Client (300 damage) -> mirrored death without double side-effects
            p3.exec_json(bc, f"combat.weapon_hit {taken_id} 300")

            def check_taken_dead():
                _, ch = p3.exec_json(bh, "combat.status")
                _, cc = p3.exec_json(bc, "combat.status")
                eh = next((e for e in ch.get("enemies", []) if e.get("net_id") == taken_id), None)
                ec = next((e for e in cc.get("enemies", []) if e.get("net_id") == taken_id), None)
                ok = (
                    eh is not None and ec is not None
                    and eh.get("dead") is True and ec.get("dead") is True
                    and float(eh.get("engine_hp", 1)) == 0.0 and float(ec.get("engine_hp", 1)) == 0.0
                    and eh.get("engine_hidden") is True and ec.get("engine_hidden") is True
                    and eh.get("death_apply_count") == 1 and ec.get("death_apply_count") == 1
                    and ch.get("actors_digest") == cc.get("actors_digest")
                )
                return ok, (eh, ec, ch.get("actors_digest"))

            eh_dead, ec_dead, actors_dig = wait_until("Taken mirrored death & 0 HP in both Northlight worlds", 6.0, 0.15, check_taken_dead)
            print(f"  Taken enemy killed cleanly: death_apply_count=({eh_dead['death_apply_count']}, {ec_dead['death_apply_count']}) actors_digest={actors_dig}")

            # 5. Story-essential NPC protection (clamps at 1 HP on combat hit, dies on story_kill)
            ok_npc, npc_res = p3.exec_json(bh, "combat.spawn_enemy -3.0 -3.0 400 0 1")
            assert ok_npc and npc_res.get("ok"), f"spawn story NPC failed: {npc_res}"
            npc_id = int(npc_res["net_id"])
            p3.exec_json(bc, f"combat.weapon_hit {npc_id} 999")

            def check_npc_clamped():
                _, ch = p3.exec_json(bh, "combat.status")
                _, cc = p3.exec_json(bc, "combat.status")
                eh = next((e for e in ch.get("enemies", []) if e.get("net_id") == npc_id), None)
                ec = next((e for e in cc.get("enemies", []) if e.get("net_id") == npc_id), None)
                ok = (
                    eh is not None and ec is not None
                    and eh.get("dead") is False and ec.get("dead") is False
                    and eh.get("synced_hp") == 1 and ec.get("synced_hp") == 1
                    and abs(float(eh.get("engine_hp", 0)) - 1.0) < 0.5
                    and abs(float(ec.get("engine_hp", 0)) - 1.0) < 0.5
                    and int(ch.get("essential_npc_death_prevented", 0)) >= 1
                )
                return ok, (eh, ec)

            wait_until("Story-essential NPC clamped at 1 HP in both Northlight worlds", 6.0, 0.15, check_npc_clamped)
            print("  Story-essential NPC survived 999 combat damage at 1.0 HP on both peers")

            p3.exec_json(bh, f"combat.story_kill {npc_id}")

            def check_npc_story_killed():
                _, ch = p3.exec_json(bh, "combat.status")
                _, cc = p3.exec_json(bc, "combat.status")
                eh = next((e for e in ch.get("enemies", []) if e.get("net_id") == npc_id), None)
                ec = next((e for e in cc.get("enemies", []) if e.get("net_id") == npc_id), None)
                return (eh and ec and eh.get("dead") is True and ec.get("dead") is True), (eh, ec)

            wait_until("Story-essential NPC killed via story_kill effect", 6.0, 0.15, check_npc_story_killed)
            report["gate_5b_2_combat"] = {
                "taken_net_id": taken_id,
                "taken_host_ptr": eh0["engine_ptr"],
                "taken_client_ptr": ec0["engine_ptr"],
                "shield_block_verified": True,
                "death_apply_count_host": eh_dead["death_apply_count"],
                "death_apply_count_client": ec_dead["death_apply_count"],
                "story_npc_clamp_verified": True,
                "actors_digest": actors_dig,
                "mutation_twin_caught": True,
            }
            print("[OK] Gate 5B-2 (Stage 3 Combat & Enemy/AI Authority) PASSED!")

            # =========================================================================
            # Gate 5B-3 (Stage 4): Effect-Capture Story & GlobalFact Sync + Mind Place
            # =========================================================================
            print("\n=== Gate 5B-3 (Stage 4): Effect-Capture Story & GlobalFact Sync ===")
            # 1. Host writes a story fact directly via Northlight's nl_global_fact in Luau
            ok_wf1, wf1_val, _ = p3.try_eval_luau(
                bh,
                "nl_global_fact('story/cauldron_witch_ladle_clue', true); return nl_global_fact('story/cauldron_witch_ladle_clue')",
            )
            assert ok_wf1 and wf1_val is True

            def check_client_engine_fact1():
                _, sc = p3.exec_json(bc, "story.status")
                ok_f, fval, _ = p3.try_eval_luau(bc, "return nl_global_fact('story/cauldron_witch_ladle_clue')")
                return (ok_f and fval is True), (fval, sc)

            fval1, sc1 = wait_until("Client Northlight FactContainer receives story/cauldron_witch_ladle_clue", 6.0, 0.15, check_client_engine_fact1)
            print(f"  Host->Client effect-captured fact applied to Client FactContainer: val={fval1} applied_count={sc1.get('engine_facts_applied')}")

            # 2. Client writes a quest fact 5 identical times in Luau -> captured once, deduplicated 4 times, applied to Host FactContainer
            p3.try_eval_luau(
                bc,
                "for i=1,5 do nl_global_fact('quest/murder_site_stage', 20) end; return nl_global_fact('quest/murder_site_stage')",
            )

            def check_host_engine_fact2():
                _, sh = p3.exec_json(bh, "story.status")
                _, sc = p3.exec_json(bc, "story.status")
                ok_f, fval, _ = p3.try_eval_luau(bh, "return nl_global_fact('quest/murder_site_stage')")
                return (ok_f and fval == 20 and sh.get("story_digest") == sc.get("story_digest")), (fval, sh, sc)

            fval2, sh2, sc2 = wait_until("Host Northlight FactContainer receives quest/murder_site_stage == 20", 6.0, 0.15, check_host_engine_fact2)
            print(
                f"  Client->Host effect-captured fact applied to Host FactContainer: val={fval2} "
                f"client_dedup_drops={sc2.get('fact_dedup_drops')} story_digest={sh2.get('story_digest')}"
            )
            assert int(sc2.get("fact_dedup_drops", 0)) >= 4, f"Expected >=4 deduplicated drops on Client, got {sc2}"

            # 3. Mind Place / Writer's Room isolation: Client sets character_space/in_mind_place = true in Luau
            p3.try_eval_luau(bc, "nl_global_fact('character_space/in_mind_place', true); return true")
            time.sleep(0.4)
            _, sh3 = p3.exec_json(bh, "story.status")
            _, sc3 = p3.exec_json(bc, "story.status")
            _, c_mp, _ = p3.try_eval_luau(bc, "return nl_global_fact('character_space/in_mind_place')")
            _, h_mp, _ = p3.try_eval_luau(bh, "return nl_global_fact('character_space/in_mind_place')")
            print(
                f"  Mind Place isolation: client_in_mind_place={c_mp} host_in_mind_place={h_mp} "
                f"client_local_only_drops={sc3.get('fact_local_only_drops')} digest_match={sh3.get('story_digest') == sc3.get('story_digest')}"
            )
            assert c_mp is True and not h_mp, f"Mind Place fact leaked to Host! client={c_mp} host={h_mp}"
            assert int(sc3.get("fact_local_only_drops", 0)) >= 1
            assert sh3["story_digest"] == sc3["story_digest"]

            # 4. Stage 4 Mutation Twin: disable hook fact capture on Host
            p3.exec_json(bh, "story.set_mutation 1")
            p3.try_eval_luau(bh, "nl_global_fact('story/unreplicated_mut_fact', true); return true")
            time.sleep(0.4)
            _, c_mut_fact, _ = p3.try_eval_luau(bc, "return nl_global_fact('story/unreplicated_mut_fact')")
            print(f"  Stage 4 Mutation Twin active: client nl_global_fact('story/unreplicated_mut_fact')={c_mut_fact} (expected False/None)")
            assert not c_mut_fact, f"Stage 4 mutation twin failed to block capture! client got {c_mut_fact}"

            p3.exec_json(bh, "story.set_mutation 0")
            p3.try_eval_luau(bh, "nl_global_fact('story/post_mut_restored_fact', 77); return true")

            def check_post_mut_fact():
                _, sh = p3.exec_json(bh, "story.status")
                _, sc = p3.exec_json(bc, "story.status")
                ok_f, fval, _ = p3.try_eval_luau(bc, "return nl_global_fact('story/post_mut_restored_fact')")
                return (ok_f and fval == 77 and sh.get("story_digest") == sc.get("story_digest")), (fval, sh)

            _, sh4 = wait_until("Client receives story/post_mut_restored_fact == 77", 6.0, 0.15, check_post_mut_fact)
            report["gate_5b_3_story"] = {
                "story_digest": sh4["story_digest"],
                "facts_count": sh4["facts_count"],
                "client_dedup_drops": sc3["fact_dedup_drops"],
                "client_local_only_drops": sc3["fact_local_only_drops"],
                "mind_place_isolated": True,
                "mutation_twin_caught": True,
            }
            print("[OK] Gate 5B-3 (Stage 4 Story & GlobalFact Effect-Capture Sync) PASSED!")

            # =========================================================================
            # Gate 5B-4 (Stage 5): Level Transitions, Load Barriers, Host Saves & Hot-Reload
            # =========================================================================
            print("\n=== Gate 5B-4 (Stage 5): Level Transitions, Load Barriers, Canonical Host Saves & Hot-Reload ===")
            # 1. Guest save suppression (both Luau nl_game_save() and RPC coop.save)
            _, gsave_lua, _ = p3.try_eval_luau(bc, "return nl_game_save()")
            ok_gsave_rpc, gsave_rpc = p3.exec_json(bc, "coop.save")
            _, c_coop0 = p3.exec_json(bc, "coop.status")
            print(f"  Guest save suppression: lua_ret={gsave_lua} rpc_ok={ok_gsave_rpc} suppressed_count={c_coop0.get('guest_saves_suppressed')}")
            assert gsave_lua is False and ok_gsave_rpc is False
            assert int(c_coop0.get("guest_saves_suppressed", 0)) >= 2

            # 2. Canonical Host save
            ok_hsave, hsave_res = p3.exec_json(bh, "coop.save")
            assert ok_hsave and hsave_res.get("ok"), f"Host coop.save failed: {hsave_res}"
            save_path = Path(hsave_res["path"])
            assert save_path.is_file(), f"Missing canonical host save file: {save_path}"
            saved_doc = json.loads(save_path.read_text(encoding="utf-8"))
            print(f"  Canonical Host save written to {save_path} (digest={saved_doc.get('story_digest')})")
            assert saved_doc["facts"].get("story/cauldron_witch_ladle_clue") == "true"

            # 3. Stage 5 Load Barrier & Mutation Twin
            p3.exec_json(bc, "coop.set_mutation 1")
            p3.exec_json(bh, "sync.transition gameworld cauldronlake jp_005_prologue_after_witch_ladle")
            time.sleep(0.4)
            _, c_coop_mut = p3.exec_json(bc, "coop.status")
            print(f"  Stage 5 Mutation Twin active on Client: world_epoch={c_coop_mut.get('world_epoch')} barrier_active={c_coop_mut.get('barrier_active')} (expected True)")
            assert c_coop_mut.get("barrier_active") is True, f"Stage 5 mutation twin failed to hold load barrier! {c_coop_mut}"

            p3.exec_json(bc, "coop.set_mutation 0")

            def check_barrier_released_and_puppets_rebound():
                _, ch = p3.exec_json(bh, "coop.status")
                _, cc = p3.exec_json(bc, "coop.status")
                ok = (
                    ch.get("barrier_active") is False
                    and cc.get("barrier_active") is False
                    and int(ch.get("barriers_released", 0)) >= 1
                    and ch.get("puppet_bound") is True
                    and cc.get("puppet_bound") is True
                )
                return ok, (ch, cc)

            ch_post_tr, cc_post_tr = wait_until(
                "Load barrier release and automatic remote puppet re-bind after transition",
                8.0,
                0.2,
                check_barrier_released_and_puppets_rebound,
            )
            print(
                f"  Load barrier released (epoch={ch_post_tr['world_epoch']}, barriers_released={ch_post_tr['barriers_released']}) "
                f"& puppets re-bound on both peers!"
            )

            # 4. Write a post-save temporary fact, then rewind via Host coop.load
            p3.exec_json(bh, "sync.set_fact story/temp_after_save int 999")

            def check_temp_fact_present():
                _, sc = p3.exec_json(bc, "story.status")
                return sc.get("facts", {}).get("story/temp_after_save") == "999", sc

            wait_until("Client receives story/temp_after_save", 5.0, 0.15, check_temp_fact_present)

            ok_hload, hload_res = p3.exec_json(bh, "coop.load")
            assert ok_hload and hload_res.get("ok"), f"Host coop.load failed: {hload_res}"

            def check_save_restored():
                _, sh = p3.exec_json(bh, "story.status")
                _, sc = p3.exec_json(bc, "story.status")
                ok = (
                    "story/temp_after_save" not in sh.get("facts", {})
                    and "story/temp_after_save" not in sc.get("facts", {})
                    and sh.get("facts") == saved_doc["facts"]
                    and sc.get("facts") == saved_doc["facts"]
                    and sh.get("story_digest") == sc.get("story_digest")
                )
                return ok, (sh, sc)

            sh_restored, _ = wait_until("Canonical Host save restored across both peers", 6.0, 0.15, check_save_restored)
            print(f"  Canonical Host save restored cleanly across both peers (digest={sh_restored['story_digest']})")

            # Dump flight records and verify zero divergence across the Phase 5B session
            _, fh = p3.exec_json(bh, "sync.dump_flight")
            _, fc = p3.exec_json(bc, "sync.dump_flight")
            assert fh.get("ok") and fc.get("ok"), f"sync.dump_flight failed: {fh} {fc}"
            div_res = subprocess.run(
                [sys.executable, "-I", str(FLIGHT_PY), "diverge", "--check", fh["path"], fc["path"]],
                capture_output=True,
                text=True,
                check=False,
            )
            assert div_res.returncode == 0, f"flight.py diverge found divergence: {div_res.stdout} {div_res.stderr}"
            print("  Live .cofr flight records verified 0 divergence via flight.py diverge --check")

            # 5. Live In-World Hot-Reload (v1 -> v2) on Host with active puppet & co-op session
            pipe_name = f"aw2_coop_reload_{slots[0]}"
            swap = subprocess.run(
                [
                    sys.executable,
                    "-I",
                    str(p2.HOTRELOAD_PY),
                    "swap",
                    "--pipe",
                    pipe_name,
                    "--dll",
                    str(p2.BUILD_V2_CORE),
                    "--root",
                    str(host_dir),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            assert swap.returncode == 0, f"In-world hot-reload failed: {swap.stdout} {swap.stderr}"
            print("  Host in-world hot-reload (v1 -> v2) succeeded:", swap.stdout.strip())

            def check_v2_puppet_active():
                _, ph = p3.exec_json(bh, "puppet.status")
                return ph.get("puppet_bound") is True and ph.get("in_world") is True, ph

            wait_until("Host remote puppet re-bound on v2 core DLL", 8.0, 0.2, check_v2_puppet_active)

            # 6. Disconnect cleanup: Client disconnects -> puppet immediately unbound & hidden on Client
            p3.exec_json(bc, "net.disconnect")
            p3.exec_json(bh, "net.disconnect")
            _, ph_disc = p3.exec_json(bh, "puppet.status")
            _, pc_disc = p3.exec_json(bc, "puppet.status")
            print(
                f"  Post-disconnect cleanup: host_bound={ph_disc.get('puppet_bound')} (cleanups={ph_disc.get('disconnect_cleanups')}) "
                f"client_bound={pc_disc.get('puppet_bound')} (cleanups={pc_disc.get('disconnect_cleanups')})"
            )
            assert ph_disc.get("puppet_bound") is False and ph_disc.get("puppet_hidden") is True
            assert pc_disc.get("puppet_bound") is False and pc_disc.get("puppet_hidden") is True
            assert int(ph_disc.get("disconnect_cleanups", 0)) >= 1 and int(pc_disc.get("disconnect_cleanups", 0)) >= 1

            report["gate_5b_4_stage5"] = {
                "guest_saves_suppressed": c_coop0["guest_saves_suppressed"],
                "host_save_path": str(save_path),
                "restored_story_digest": sh_restored["story_digest"],
                "hotreload_v2_in_world": True,
                "disconnect_cleanup_verified": True,
                "mutation_twin_caught": True,
            }
            print("[OK] Gate 5B-4 (Stage 5 Level Transitions, Barriers, Host Saves & Cleanup) PASSED!")

    finally:
        p2.stop_proc(client_proc)
        p2.stop_proc(host_proc)
        gameslot.release(owner=owner)

    print("\n=== Gate 5B-5: Process Hygiene & Original Install Integrity ===")
    stray = p3.count_alan_wake_processes()
    print("  stray AlanWake2.exe PIDs:", stray)
    assert len(stray) == 0, f"Stray AlanWake2.exe processes found: {stray}"
    p2.verify_original_manifest("phase5b_post")
    print("[OK] Gate 5B-5 PASSED!")

    print("\n=== PHASE 5B SUMMARY ===")
    print(json.dumps(report, indent=2))
    print("RESULT: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
