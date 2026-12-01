#!/usr/bin/env python3
"""Task-14: walk the entity tree from the player (a real script entity).

Inside the character space `nl_script_name(nl_player())` answers
`player_saga_cs`, so the player IS a userdata script entity -- the handle type
every script binding accepts. This walks up (`nl_parent`), down
(`nl_children`, `nl_children_recursive`) and across
(`nl_find_sibling_entity`, `nl_find_child_entity`) from it, naming every
script entity it can, and runs nl_has_function on any controller-looking hit.
Read only.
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

EVID = ROOT / ".omo" / "evidence" / "phase9" / "task-14-cpp-hook" / "tree_player"
EVID.mkdir(parents=True, exist_ok=True)

PROBE = r"""
local out = {steps={}, names={}, hits={}}
local function step(name, fn)
  local ok, a, b = pcall(fn)
  table.insert(out.steps, {name=name, ok=ok, a=tostring(a), b=b ~= nil and tostring(b) or nil})
  return ok, a
end

local p = nl_player()
out.player = {t=type(p), s=tostring(p)}
step('player_name', function() return nl_script_name(p) end)

-- Up
local chain = {}
local node = p
for i = 1, 16 do
  local ok, par = pcall(nl_parent, node)
  if not ok or par == nil then break end
  local okn, nm = pcall(nl_script_name, par)
  chain[#chain + 1] = {type=type(par), name=(okn and tostring(nm) or nil)}
  node = par
end
out.parent_chain = chain
out.root = {t=type(node), s=tostring(node)}
step('root_name', function() return nl_script_name(node) end)

-- Siblings of the player and of the root
local function try_find(fn, base, name)
  local ok, e = pcall(fn, base, name)
  if ok and e ~= nil then
    local okn, nm = pcall(nl_script_name, e)
    local okh, hv = pcall(nl_has_function, e, 'transition_to_realworld')
    return {ok=true, t=type(e), s=tostring(e), name=(okn and tostring(nm) or nil),
            trans=(okh and hv or false)}
  end
  return {ok=false, err=(ok and 'nil' or tostring(e))}
end
local cands = {'characterspace_controller','characterspace_streamer','module_switcher',
               'mind_place_streamer','gameworld_mind_place','character_space'}
out.finds = {}
for _, n in ipairs(cands) do
  out.finds[n] = {
    sib_player = try_find(nl_find_sibling_entity, p, n),
    child_player = try_find(nl_find_child_entity, p, n),
    sib_root = try_find(nl_find_sibling_entity, node, n),
    child_root = try_find(nl_find_child_entity, node, n),
  }
end

-- Down: direct children and recursive, naming each script entity
local function collect(list)
  local names = {}
  local n = 0
  for _, e in ipairs(list) do
    n = n + 1
    if n <= 3000 then
      local okn, nm = pcall(nl_script_name, e)
      if okn and type(nm) == 'string' then
        if not names[nm] then names[nm] = 0 end
        names[nm] = names[nm] + 1
        local lower = string.lower(nm)
        if string.find(lower, 'character', 1, true) or string.find(lower, 'mind', 1, true)
           or string.find(lower, 'module', 1, true) or string.find(lower, 'switch', 1, true) then
          local okh, hv = pcall(nl_has_function, e, 'transition_to_realworld')
          local okh2, hv2 = pcall(nl_has_function, e, 'request_transition')
          table.insert(out.hits, {name=nm, s=tostring(e),
                                  trans=(okh and hv or false),
                                  request=(okh2 and hv2 or false)})
        end
      end
    end
  end
  return n, names
end
local okc, kids = pcall(nl_children, p)
if okc and type(kids) == 'table' then
  local n, names = collect(kids)
  out.children = {n=n, names=names}
else
  out.children = {err=tostring(kids)}
end
local okr, all = pcall(nl_children_recursive, p)
if okr and type(all) == 'table' then
  local n, names = collect(all)
  out.recursive = {n=n, names=names}
else
  out.recursive = {err=tostring(all)}
end
local okr2, all2 = pcall(nl_children_recursive, node)
if okr2 and type(all2) == 'table' then
  local n, names = collect(all2)
  out.recursive_root = {n=n, names=names}
else
  out.recursive_root = {err=tostring(all2)}
end
return out
"""


def main() -> int:
    host_dir = ROOT / "test_game_host"
    host_inst = ROOT / "local" / "instances" / "t14_treep_host"
    p2.deploy_mod_to(host_dir)
    p2.verify_original_manifest("pre_t14_treep")
    owner = f"t14_treep_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=1, ttl=1500, wait=20)
    proc = None
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    try:
        proc = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                  username="T14TP", account_id="164090", extra_args=extra)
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
            (EVID / "tree_from_player.json").write_text(
                json.dumps({"entered": entered, "ok": ok, "value": val, "err": err}, indent=2),
                encoding="utf-8")
            print(f"[PROBE] ok={ok} err={str(err)[:200]}", flush=True)
            if isinstance(val, dict):
                print(f"  player={val.get('player')} root={val.get('root')}", flush=True)
                print(f"  parent_chain={json.dumps(val.get('parent_chain'))}", flush=True)
                for s in val.get("steps", []):
                    print(f"  {s.get('name'):20s} ok={s.get('ok')} a={s.get('a')}", flush=True)
                for n, row in (val.get("finds") or {}).items():
                    print(f"  find {n}: {json.dumps(row)[:300]}", flush=True)
                for k in ("children", "recursive", "recursive_root"):
                    row = val.get(k) or {}
                    print(f"  {k}: n={row.get('n')} err={row.get('err')} "
                          f"names={json.dumps(row.get('names'))[:300]}", flush=True)
                print(f"  hits={json.dumps(val.get('hits'))[:600]}", flush=True)
            print("T14-TREEP DONE", flush=True)
            return 0
    finally:
        if proc is not None:
            try:
                proc.terminate(); proc.wait(timeout=8)
            except Exception:
                try: proc.kill()
                except Exception: pass
        try:
            p2.verify_original_manifest("post_t14_treep")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        gameslot.release(owner=owner)


if __name__ == "__main__":
    raise SystemExit(main())
