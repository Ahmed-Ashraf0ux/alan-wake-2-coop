#!/usr/bin/env python3
"""Task-14: hunt the controller's entity handle from inside the character space.

Knowns: the forced entry works on one local instance at Cauldron Lake
(in_cs=true), and the script API takes a lightuserdata/userdata entity handle
(`nl_has_function(player, ...)` answered "entity '<unknown>' does not have a
lua script component" rather than a type error).

This tests, read-only, every handle source we have:
  1. a system table from require_system('audio.global_state_manager') --
     does it carry __gid / convert with nl_script_entity?
  2. from that entity, nl_find_sibling_entity / nl_find_child_entity by each
     candidate script name
  3. nl_has_function on plain tables, on tag-iterator handles, on player
Everything is reported as (input, type, ok, value/error) to one JSON.
"""
from __future__ import annotations

import json
import sys
import time
from contextlib import ExitStack
from pathlib import Path

ROOT = Path(r".")
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "refs" / "coop-anything" / "tools" / "bridge"))
sys.path.insert(0, str(ROOT / "refs" / "coop-anything" / "tools" / "gameslot"))

import run_phase2_tests as p2
import run_phase3_tests as p3
import gameslot

EVID = ROOT / ".omo" / "evidence" / "phase9" / "task-14-cpp-hook" / "handles"
EVID.mkdir(parents=True, exist_ok=True)

PROBE = r"""
local out = {steps={}}
local function step(name, fn)
  local ok, a, b, c = pcall(fn)
  table.insert(out.steps, {name=name, ok=ok, a=tostring(a), b=b ~= nil and tostring(b) or nil,
                           c=c ~= nil and tostring(c) or nil})
  return ok, a, b, c
end

local sys = require_system('audio.global_state_manager')
out.sys_type = type(sys)
step('sys.__gid', function() return type(sys.__gid), tostring(sys.__gid) end)
step('sys.set_state', function() return type(sys.set_state) end)
step('has_fn_table', function() return nl_has_function(sys, 'set_state') end)
step('has_fn_table_absent', function() return nl_has_function(sys, 'no_such_fn_xyz') end)

local ok_ent, ent = step('script_entity(sys)', function() return nl_script_entity(sys) end)
if ok_ent and ent ~= nil then
  out.ent_type = type(ent)
  step('script_name(ent)', function() return nl_script_name(ent) end)
  step('script_id(ent)', function() return nl_script_id(ent) end)
  local names = {'characterspace_controller','characterspace_streamer','module_switcher',
                 'mind_place_streamer','characterspace_controller.binlua'}
  for _, n in ipairs(names) do
    step('find_sibling:' .. n, function()
      local e = nl_find_sibling_entity(ent, n)
      if e == nil then return 'nil' end
      local t = type(e)
      local okh, hv = pcall(nl_has_function, e, 'transition_to_realworld')
      return t, tostring(e), 'has_trans=' .. tostring(okh and hv or false)
    end)
    step('find_child:' .. n, function()
      local e = nl_find_child_entity(ent, n)
      if e == nil then return 'nil' end
      local t = type(e)
      local okh, hv = pcall(nl_has_function, e, 'transition_to_realworld')
      return t, tostring(e), 'has_trans=' .. tostring(okh and hv or false)
    end)
  end
end

-- Tag handles: what can be done with them?
local first_player = nil
pcall(function() for e in nl_entities_with_tag('player') do first_player = e break end end)
if first_player ~= nil then
  out.player_handle = {t=type(first_player), s=tostring(first_player)}
  step('has_fn_tag_handle', function() return nl_has_function(first_player, 'transition_to_realworld') end)
  step('is_script_tag_handle', function() return nl_is_script(first_player) end)
  step('parent_tag_handle', function() local p = nl_parent(first_player); return p == nil and 'nil' or type(p) end)
  step('children_tag_handle', function()
    local ok, kids = pcall(nl_children_recursive, first_player)
    if not ok then return 'err', tostring(kids) end
    if type(kids) ~= 'table' then return type(kids) end
    local n = 0
    for _ in pairs(kids) do n = n + 1 end
    return 'table', 'n=' .. n
  end)
end

-- Player object (userdata) as a handle
local p = nl_player()
out.player_obj = {t=type(p), s=tostring(p)}
step('has_fn_player', function() return nl_has_function(p, 'transition_to_realworld') end)
step('script_name_player', function() return nl_script_name(p) end)

return out
"""


def main() -> int:
    host_dir = ROOT / "test_game_host"
    host_inst = ROOT / "local" / "instances" / "t14_handles_host"
    p2.deploy_mod_to(host_dir)
    p2.verify_original_manifest("pre_t14_handles")
    owner = f"t14_handles_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=1, ttl=1500, wait=20)
    proc = None
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    try:
        proc = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                  username="T14H", account_id="164090", extra_args=extra)
        with ExitStack() as stack:
            b = stack.enter_context(p2.wait_bridge(host_inst / "bridge_endpoint.json", proc, timeout_s=120.0))
            p3.exec_json(b, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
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
            time.sleep(3.0)

            # Forced entry (works at Cauldron Lake on one instance).
            p3.try_eval_luau(
                b,
                "pcall(nl_global_fact, 'character_space/locked_outside', false); "
                "pcall(nl_global_fact, 'character_space/lock_in_current_space', false); "
                "pcall(nl_global_fact, 'character_space/critical_dialogue_in_progress', false); "
                "pcall(nl_global_fact, 'character_space/timeline_in_progress', false); "
                "pcall(nl_global_fact, 'tutorials/completed/MIND_PLACE_PAUSING', true); "
                "pcall(nl_global_fact, 'character_space/modules/module_evidence_board/active', true); return true",
            )
            time.sleep(0.5)
            p3.try_eval_luau(b, "local bf=require('bigfish'); "
                                "pcall(nl_global_fact, 'character_space/player_position', 'inside'); "
                                "pcall(nl_global_fact, 'character_space/in_character_space', true); "
                                "pcall(bf.avatar_id, 'saga_character_space', false, false); return true")
            p3.try_eval_luau(b, "nl_input_simulate_focus(true); nl_input_pc_mode(true); "
                                "nl_input_simulate_press('KEY_TAB'); return true")
            time.sleep(0.25)
            p3.try_eval_luau(b, "nl_input_simulate_release('KEY_TAB'); return true")
            entered = False
            for _ in range(25):
                time.sleep(1.0)
                _, pc = p3.exec_json(b, "puppet.status")
                if pc.get("local_in_character_space"):
                    entered = True
                    break
            print(f"[ENTRY] in_cs={entered}", flush=True)
            time.sleep(2.0)

            ok, val, err = p3.try_eval_luau(b, PROBE)
            (EVID / "handle_hunt.json").write_text(
                json.dumps({"entered": entered, "ok": ok, "value": val, "err": err}, indent=2),
                encoding="utf-8")
            print(f"[PROBE] ok={ok} err={str(err)[:200]}", flush=True)
            if isinstance(val, dict):
                print(f"  sys_type={val.get('sys_type')} ent_type={val.get('ent_type')}", flush=True)
                for s in val.get("steps", []):
                    print(f"  {s.get('name'):46s} ok={s.get('ok')} a={s.get('a')} "
                          f"b={s.get('b')} c={s.get('c')}", flush=True)
                print(f"  player_handle={val.get('player_handle')}", flush=True)
                print(f"  player_obj={val.get('player_obj')}", flush=True)
            print("T14-HANDLES DONE", flush=True)
            return 0
    finally:
        if proc is not None:
            try:
                proc.terminate(); proc.wait(timeout=8)
            except Exception:
                try: proc.kill()
                except Exception: pass
        try:
            p2.verify_original_manifest("post_t14_handles")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        gameslot.release(owner=owner)


if __name__ == "__main__":
    raise SystemExit(main())
