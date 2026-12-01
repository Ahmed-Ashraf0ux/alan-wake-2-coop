#!/usr/bin/env python3
"""Automated Phase 3 Verification Suite (Gates 3A-3E) for Alan Wake 2 Co-op.

Gates:
  3A: Static analysis artifacts & zero-TLS verification on v1/v2 core DLLs.
  3B: Live main-thread Luau VM attachment, 24/24 nl_* binding probe, Luau eval,
      compile-error resilience, zero stack leak, and GlobalFact observer check.
  3C: Live hot-reload DLL swap (v1 -> v2) with 9 Phase 3 SafetyHooks installed
      and continuous lua_State* + eval + fact observer operation on v2.
  3D: In-world live read-only probe (nl_game_start_world / nl_player / world
      position & rotation / nl_game_world / nl_game_episode / live fact writes).
  3E: Clean shutdown, zero stray AlanWake2.exe processes, and original install/save
      manifest integrity verification.
"""

from __future__ import annotations

import json
import math
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

import pefile

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import run_phase2_tests as p2  # type: ignore
from bridge_client import Bridge, BridgeError  # type: ignore
import gameslot  # type: ignore


NL_BINDINGS_JSON = ROOT / "local" / "nl_bindings_2026_2_3_0.json"
NORTHLIGHT_MAP_JSON = ROOT / "local" / "northlight_map_2026_2_3_0.json"
V1_CORE_DLL = ROOT / "build" / "bin" / "aw2_coop_core.dll"
V2_CORE_DLL = p2.BUILD_V2_CORE

EXPECTED_RTTI_CLASSES = (
    "DynamicSpawnerSingletonComponent",
    "GameSpawnerSingletonComponent",
    "EntitySpawnerComponent",
    "GameHealthComponent",
    "BodyPartDamageReceiver",
    "DamageReactionComponent",
    "QuestNodeComponent",
    "ProgramFlowServerStateLoadingLevel",
)


def exec_json(bridge: Bridge, cmd: str, timeout_ms: int | None = None) -> tuple[bool, dict[str, Any]]:
    res = bridge.exec(cmd, timeout_ms=timeout_ms)
    out = res.get("output", "")
    parsed = json.loads(out) if out else {}
    return bool(res.get("ok")), parsed


def try_eval_luau(bridge: Bridge, expr: str) -> tuple[bool, Any, dict[str, Any]]:
    try:
        ok, data = exec_json(bridge, f"lua.eval {expr}")
        return ok and bool(data.get("ok")), data.get("result"), data
    except BridgeError as exc:
        return False, None, {"bridge_error": str(exc)}


def assert_finite_vec(vec: Any, label: str) -> None:
    assert isinstance(vec, dict), f"{label} expected vector dict, got {vec!r}"
    assert vec.get("__type") == "vector", f"{label} expected __type=='vector', got {vec!r}"
    for axis in ("x", "y", "z"):
        val = vec.get(axis)
        assert isinstance(val, (int, float)) and not isinstance(val, bool), f"{label}.{axis} not number: {val!r}"
        assert math.isfinite(float(val)), f"{label}.{axis} not finite: {val!r}"


def count_alan_wake_processes() -> list[int]:
    out = subprocess.check_output(
        ["tasklist", "/FI", "IMAGENAME eq AlanWake2.exe", "/FO", "CSV", "/NH"],
        text=True,
        errors="replace",
    )
    pids: list[int] = []
    for line in out.splitlines():
        line = line.strip()
        if not line or "AlanWake2.exe" not in line:
            continue
        parts = [c.strip().strip('"') for c in line.split(",")]
        if len(parts) >= 2 and parts[1].isdigit():
            pids.append(int(parts[1]))
    return pids


def gate_3a() -> dict[str, Any]:
    print("\n=== Gate 3A: Static Analysis Artifacts & Zero-TLS Binary Hygiene ===")
    assert NL_BINDINGS_JSON.is_file(), f"Missing {NL_BINDINGS_JSON}"
    nl_data = json.loads(NL_BINDINGS_JSON.read_text(encoding="utf-8"))
    nl_count = int(nl_data.get("nl_prefixed_count", 0))
    total_bindings = int(nl_data.get("total_bindings", 0))
    print(f"  nl_bindings: total={total_bindings} nl_prefixed={nl_count}")
    assert nl_count >= 500, f"Expected nl_prefixed_count >= 500, got {nl_count}"

    assert NORTHLIGHT_MAP_JSON.is_file(), f"Missing {NORTHLIGHT_MAP_JSON}"
    nmap = json.loads(NORTHLIGHT_MAP_JSON.read_text(encoding="utf-8"))
    for key in ("c_api", "hook_targets", "key_nl_targets", "rtti_vtables"):
        assert key in nmap and nmap[key], f"Missing or empty '{key}' in {NORTHLIGHT_MAP_JSON}"
    rtti = nmap["rtti_vtables"]
    for cls_name in EXPECTED_RTTI_CLASSES:
        assert cls_name in rtti and len(rtti[cls_name]) > 0, f"Missing/empty RTTI class {cls_name}"
    print(
        f"  northlight_map: c_api={len(nmap['c_api'])} hooks={len(nmap['hook_targets'])} "
        f"key_nl={len(nmap['key_nl_targets'])} rtti={len(rtti)}/8"
    )

    for dll in (V1_CORE_DLL, V2_CORE_DLL):
        assert dll.is_file(), f"Missing built core DLL: {dll}"
        pe = pefile.PE(str(dll), fast_load=True)
        tls = pe.OPTIONAL_HEADER.DATA_DIRECTORY[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_TLS"]]
        print(f"  {dll}: TLS VA=0x{tls.VirtualAddress:x} Size=0x{tls.Size:x}")
        assert tls.VirtualAddress == 0 and tls.Size == 0, f"Non-zero TLS in {dll}!"

    p2.verify_original_manifest("Gate3A-pre")
    print("[OK] Gate 3A PASSED!")
    return {"total_bindings": total_bindings, "nl_prefixed_count": nl_count, "rtti_classes": len(rtti)}


def wait_for_lua_vm(bridge: Bridge, timeout_s: float = 45.0) -> dict[str, Any]:
    deadline = time.monotonic() + timeout_s
    last: dict[str, Any] = {}
    while time.monotonic() < deadline:
        ok, st = exec_json(bridge, "lua.status")
        last = st
        if ok and st.get("has_vm") and st.get("main_tid", 0) != 0:
            return st
        time.sleep(0.25)
    raise TimeoutError(f"Timed out waiting for live gameplay lua_State; last={last}")


def gate_3b_to_3d() -> dict[str, Any]:
    game_dir = ROOT / "test_game"
    inst_dir = ROOT / "local" / "instances" / "phase3"
    p2.deploy_mod_to(game_dir)

    owner = "phase3_live"
    slot = p2.acquire_slots(owner=owner, slots=1, ttl=600, wait=15)[0]
    proc = None
    report: dict[str, Any] = {}

    try:
        print("\n=== Gate 3B: Live Main-Thread Luau VM & Fact Observer (v1) ===")
        proc = p2.launch_instance(
            game_dir,
            inst_dir,
            slot=slot,
            owner=owner,
            username="CoopPhase3",
            account_id="163810",
            extra_args=[
                "-skipsplashscreen",
                "-skipvideos",
                "-skipcutscenes",
                "-skiploadingprompt",
                "-nodiskcheck",
            ],
        )
        with p2.wait_bridge(inst_dir / "bridge_endpoint.json", proc, timeout_s=75.0) as b:
            b.ping()
            st_frames = p2.wait_frames(b, min_frames=15, timeout_s=75.0)
            assert st_frames["core"]["build_tag"] == "v1"
            assert st_frames["core"]["thread_calls_disabled"] is True

            lstatus = wait_for_lua_vm(b, timeout_s=45.0)
            print("  lua.status(v1):", json.dumps(lstatus))
            assert lstatus["installed"] is True
            assert lstatus["active"] is True
            assert lstatus["offsets_verified"] is True
            assert lstatus["hooks_active"] == 9, f"Expected 9 active hooks, got {lstatus['hooks_active']}"
            assert lstatus["has_vm"] is True
            assert lstatus["vm_count"] >= 1
            assert lstatus["main_tid"] != 0
            assert lstatus["lua_state"] != "0x0"
            assert lstatus.get("main_lua_state") not in (None, "0x0"), f"Missing main_lua_state: {lstatus}"
            assert lstatus["lua_state"] == lstatus["main_lua_state"], (
                f"Expected lua_state == main_lua_state! status={lstatus}"
            )
            print(
                f"  main_ecs_world={lstatus.get('main_ecs_world')} "
                f"main_lua_state={lstatus.get('main_lua_state')} "
                f"timeline_lua_state={lstatus.get('timeline_lua_state')}"
            )

            lua_state_v1 = lstatus["lua_state"]
            report["gate_3b"] = {
                "pid": proc.pid,
                "lua_state_v1": lua_state_v1,
                "main_ecs_world": lstatus.get("main_ecs_world"),
                "timeline_lua_state": lstatus.get("timeline_lua_state"),
                "vm_count": lstatus["vm_count"],
                "vm_tid": lstatus["vm_tid"],
                "main_tid": lstatus["main_tid"],
                "hooks_active": lstatus["hooks_active"],
                "vms": lstatus.get("vms"),
            }

            ok_p, probe1 = exec_json(b, "nl.probe")
            print(
                f"  nl.probe #1: ok={ok_p} has_vm={probe1.get('has_vm')} "
                f"{probe1.get('function_count')}/{probe1.get('probe_count')} stack_top={probe1.get('stack_top_before')}"
            )
            assert ok_p and probe1["has_vm"] is True
            assert probe1["all_functions"] is True
            assert probe1["probe_count"] == 24
            assert probe1["function_count"] == 24
            stack_top_0 = probe1["stack_top_before"]

            ok_e1, r1 = exec_json(b, "lua.eval return 21 + 21")
            print("  lua.eval 'return 21 + 21':", r1)
            assert ok_e1 and r1["ok"] is True
            assert r1["result"] == 42
            assert r1["on_main_thread"] is True

            assert b.eval("return 21 + 21") == 42
            assert b.eval("build_tag") == "v1"

            # Compile error resilience + zero stack leak
            try:
                err_res = b.exec("lua.eval return ((((")
                err_out = json.loads(err_res["output"]) if err_res.get("output") else {}
                print("  syntax error handled:", {"exec_ok": err_res.get("ok"), "err": err_out.get("error")})
                assert err_res.get("ok") is False or err_out.get("ok") is False
                assert bool(err_out.get("error")), "Expected non-empty compile error message"
            except BridgeError as exc:
                print("  syntax error raised BridgeError cleanly:", exc)

            ok_alive, r_alive = exec_json(b, "lua.eval return 'alive'")
            assert ok_alive and r_alive["ok"] is True and r_alive["result"] == "alive"

            ok_p2, probe2 = exec_json(b, "nl.probe")
            assert ok_p2 and probe2["stack_top_before"] == stack_top_0, (
                f"Stack leaked! before={stack_top_0} after={probe2['stack_top_before']}"
            )

            ok_f1, facts1 = exec_json(b, "nl.facts_recent 32")
            print(
                f"  nl.facts_recent #1: total={facts1.get('fact_writes_total')} "
                f"container={facts1.get('global_fact_container')} sample_count={facts1.get('count')}"
            )
            assert ok_f1 and isinstance(facts1.get("facts"), list)
            assert facts1.get("fact_writes_total", -1) >= 0
            report["gate_3b"]["global_fact_container_v1"] = facts1.get("global_fact_container")
            report["gate_3b"]["fact_writes_total_v1"] = facts1.get("fact_writes_total")
            print("[OK] Gate 3B PASSED!")

            # ---- Gate 3C: Live Hot-Reload Swap (v1 -> v2) ----
            print("\n=== Gate 3C: Hot-Reload Continuity with Phase 3 Hooks (v1 -> v2) ===")
            st_pre = b.state()
            frame_before = st_pre["core"]["frame_counter"]
            reload_before = st_pre["core"]["reload_count"]
            pipe_name = f"aw2_coop_reload_{slot}"

            swap = subprocess.run(
                [
                    sys.executable,
                    "-I",
                    str(p2.HOTRELOAD_PY),
                    "swap",
                    "--pipe",
                    pipe_name,
                    "--dll",
                    str(V2_CORE_DLL),
                    "--root",
                    str(game_dir),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            print("  hotreload swap exit:", swap.returncode)
            print("  hotreload swap stdout:", swap.stdout.strip())
            if swap.stderr.strip():
                print("  hotreload swap stderr:", swap.stderr.strip())
            if swap.returncode != 0:
                import re

                m = re.search(r"thread\s+(\d+)\s+is still inside", swap.stdout + "\n" + swap.stderr)
                if m:
                    p2.dump_busy_thread_diag(proc.pid, int(m.group(1)))
            assert swap.returncode == 0, f"hotreload swap failed: {swap.stdout} {swap.stderr}"
            swap_json = json.loads(swap.stdout)
            assert swap_json.get("ok") is True

            st2 = p2.wait_frames(b, min_frames=frame_before + 5, timeout_s=30.0)
            assert st2["core"]["build_tag"] == "v2"
            assert st2["core"]["reload_count"] == reload_before + 1

            ok_s2, lstatus2 = exec_json(b, "lua.status")
            print("  lua.status(v2):", json.dumps(lstatus2))
            assert ok_s2 and lstatus2["has_vm"] is True
            assert lstatus2["hooks_active"] == 9
            assert lstatus2["lua_state"] == lua_state_v1, (
                f"Expected lua_state preserved across swap! v1={lua_state_v1} v2={lstatus2['lua_state']}"
            )
            assert lstatus2["main_tid"] != 0

            ok_e2, r2 = exec_json(b, "lua.eval return 100 + 23")
            print("  lua.eval(v2) 'return 100 + 23':", r2)
            assert ok_e2 and r2["ok"] is True
            assert r2["result"] == 123
            assert r2["build_tag"] == "v2"
            assert r2["on_main_thread"] is True

            ok_f2, facts2 = exec_json(b, "nl.facts_recent 16")
            assert ok_f2 and isinstance(facts2.get("facts"), list)
            report["gate_3c"] = {
                "reload_count": st2["core"]["reload_count"],
                "lua_state_v2": lstatus2["lua_state"],
                "lua_state_preserved": lstatus2["lua_state"] == lua_state_v1,
                "hooks_active": lstatus2["hooks_active"],
            }
            print("[OK] Gate 3C PASSED!")

            # ---- Gate 3D: In-World Live Read-Only Probe ----
            print("\n=== Gate 3D: Live In-World Read-Only Probe ===")
            _, init_lst = exec_json(b, "lua.status")
            _, init_player, _ = try_eval_luau(b, "return nl_player()")
            _, init_world, _ = try_eval_luau(b, "return nl_game_world()")
            _, init_ep, _ = try_eval_luau(b, "return nl_game_episode()")
            _, init_loading, _ = try_eval_luau(b, "return nl_game_loading()")
            print(
                f"  initial state: player={init_player!r} world={init_world!r} "
                f"episode={init_ep!r} loading={init_loading!r} "
                f"in_game_ctrl={init_lst.get('in_game_controller_active')} "
                f"menu_cmd={init_lst.get('main_menu_cmd')}"
            )

            triggers_tried: list[str] = []
            if init_player is None:
                # Wait briefly until MainMenuCommand singleton or InGame controller is ready
                ready_deadline = time.monotonic() + 15.0
                while time.monotonic() < ready_deadline:
                    _, ready_lst = exec_json(b, "lua.status")
                    if ready_lst.get("in_game_controller_active") or int(ready_lst.get("main_menu_cmd", -1)) != -1:
                        break
                    time.sleep(0.25)

                trig1 = "game.start_world gameworld cauldronlake jp_005_prologue_after_witch_ladle 1"
                triggers_tried.append(trig1)
                ok_t1, res_t1 = exec_json(b, trig1)
                print(f"  trigger #1 ({trig1}): ok={ok_t1} res={res_t1}")

                t0 = time.monotonic()
                tried_fallback2 = False
                tried_fallback3 = False
                deadline = t0 + 120.0
                player_ent: Any = None
                cur_lst: dict[str, Any] = {}
                cur_w = init_world
                cur_e = init_ep
                lvl_total = 0
                fact_total = 0

                while time.monotonic() < deadline:
                    elapsed = time.monotonic() - t0
                    try:
                        _, cur_lst = exec_json(b, "lua.status")
                    except BridgeError:
                        cur_lst = {}
                    ok_pl, cur_pl, _ = try_eval_luau(b, "return nl_player()")
                    _, cur_w, _ = try_eval_luau(b, "return nl_game_world()")
                    _, cur_e, _ = try_eval_luau(b, "return nl_game_episode()")
                    _, cur_ld, _ = try_eval_luau(b, "return nl_game_loading()")

                    lvl_total = int(cur_lst.get("level_events_total", 0) or 0)
                    fact_total = int(cur_lst.get("fact_writes_total", 0) or 0)
                    in_game_ctrl = bool(cur_lst.get("in_game_controller_active"))
                    menu_cmd_val = cur_lst.get("main_menu_cmd", -1)
                    print(
                        f"  t+{elapsed:5.1f}s: player={cur_pl!r} world={cur_w!r} ep={cur_e!r} "
                        f"loading={cur_ld!r} in_game_ctrl={in_game_ctrl} menu_cmd={menu_cmd_val} "
                        f"vm={cur_lst.get('lua_state')} lvl_ev={lvl_total} facts={fact_total}"
                    )

                    if ok_pl and isinstance(cur_pl, dict) and cur_pl.get("__type") == "entity" and not cur_ld:
                        player_ent = cur_pl
                        break

                    if elapsed >= 25.0 and not tried_fallback2 and lvl_total == 0 and not in_game_ctrl and cur_pl is None:
                        tried_fallback2 = True
                        trig2 = "game.start_world gameworld brightfalls JP_Car_Location 1"
                        triggers_tried.append(trig2)
                        ok_t2, res_t2 = exec_json(b, trig2)
                        print(f"  trigger #2 ({trig2}): ok={ok_t2} res={res_t2}")

                    if elapsed >= 45.0 and not tried_fallback3 and lvl_total == 0 and not in_game_ctrl and cur_pl is None:
                        tried_fallback3 = True
                        trig3 = "game.start_world gameworld cauldronlake JP_Car_Location 0"
                        triggers_tried.append(trig3)
                        ok_t3, res_t3 = exec_json(b, trig3)
                        print(f"  trigger #3 ({trig3}): ok={ok_t3} res={res_t3}")

                    if cur_ld and deadline - time.monotonic() < 20.0 and (time.monotonic() - t0) < 160.0:
                        deadline = min(t0 + 165.0, time.monotonic() + 25.0)

                    time.sleep(2.0)

                assert player_ent is not None, (
                    f"Gate 3D timed out waiting for non-nil nl_player()! "
                    f"world={cur_w!r} ep={cur_e!r} lvl_ev={lvl_total} facts={fact_total} status={cur_lst}"
                )

            ok_pl, player, raw_pl = try_eval_luau(b, "return nl_player()")
            assert ok_pl and isinstance(player, dict) and player.get("__type") == "entity", f"Bad player: {raw_pl}"
            assert player.get("ptr") not in (None, "0x0"), f"Null player ptr: {player}"

            ok_pos, pos, raw_pos = try_eval_luau(b, "return nl_world_position(nl_player())")
            assert ok_pos, f"nl_world_position failed: {raw_pos}"
            assert_finite_vec(pos, "nl_world_position")

            ok_rot, rot, raw_rot = try_eval_luau(b, "return nl_world_rotation(nl_player())")
            assert ok_rot, f"nl_world_rotation failed: {raw_rot}"
            assert_finite_vec(rot, "nl_world_rotation")

            ok_w, world, raw_w = try_eval_luau(b, "return nl_game_world()")
            assert ok_w and isinstance(world, str) and len(world) > 0, f"Bad nl_game_world: {raw_w}"

            ok_ep, episode, raw_ep = try_eval_luau(b, "return nl_game_episode()")
            assert ok_ep and isinstance(episode, str) and len(episode) > 0, f"Bad nl_game_episode: {raw_ep}"

            ok_lst_end, lstatus_end = exec_json(b, "lua.status")
            assert ok_lst_end and lstatus_end["has_vm"] is True
            assert int(lstatus_end.get("level_events_total", 0)) > 0, (
                f"Expected level_events_total > 0 after world load, got {lstatus_end}"
            )

            ok_f3, facts3 = exec_json(b, "nl.facts_recent 64")
            assert ok_f3
            fact_writes_total = int(facts3.get("fact_writes_total", 0))
            assert fact_writes_total > 0, f"Expected live fact_writes_total > 0, got {facts3}"

            sample_facts = facts3.get("facts", [])[-10:]
            print(f"  player={player} world={world!r} episode={episode!r}")
            print(f"  pos={pos}")
            print(f"  rot={rot}")
            print(
                f"  lua_state_end={lstatus_end['lua_state']} (same_as_v1={lstatus_end['lua_state'] == lua_state_v1}) "
                f"level_events_total={lstatus_end['level_events_total']} fact_writes_total={fact_writes_total}"
            )
            print("  recent_level_events:", lstatus_end.get("recent_level_events"))
            print("  sample_facts(last 10):", json.dumps(sample_facts, indent=2))

            report["gate_3d"] = {
                "triggers_tried": triggers_tried,
                "player": player,
                "world": world,
                "episode": episode,
                "pos": pos,
                "rot": rot,
                "lua_state_end": lstatus_end["lua_state"],
                "vm_recreated_across_load": lstatus_end["lua_state"] != lua_state_v1,
                "level_events_total": lstatus_end["level_events_total"],
                "recent_level_events": lstatus_end.get("recent_level_events"),
                "fact_writes_total": fact_writes_total,
                "sample_facts": sample_facts,
            }
            print("[OK] Gate 3D PASSED!")
    finally:
        p2.stop_proc(proc)
        gameslot.release(owner=owner)

    print("\n=== Gate 3E: Process Hygiene & Original Install Integrity ===")
    stray = count_alan_wake_processes()
    print("  stray AlanWake2.exe PIDs:", stray)
    assert len(stray) == 0, f"Stray AlanWake2.exe processes found: {stray}"
    p2.verify_original_manifest("Gate3E-post")
    print("[OK] Gate 3E PASSED!")
    return report


def main() -> int:
    r3a = gate_3a()
    r_live = gate_3b_to_3d()
    summary = {"gate_3a": r3a, **r_live}
    print("\n=== PHASE 3 SUMMARY ===")
    print(json.dumps(summary, indent=2))
    print("RESULT: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
