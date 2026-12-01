#!/usr/bin/env python3
"""Task-14: walk the entity tree from the player and name every script entity.

Scripts in Northlight are entities: nl_is_script(e), nl_script_name(e). The
bindings work on a lightuserdata entity handle (disassembly of
nl_call_function/nl_has_function/nl_entity_data), so once the controller's
entity is found, nl_call_function(entity, "transition_to_realworld", true) is
one call. This walks parents up to the root, then the child tree down, and
reports every script name (read only).

Also re-tests nl_entities_with_tag with its real shape (a generic-for
iterator) and confirms nl_has_function accepts a lightuserdata handle.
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

EVID = ROOT / ".omo" / "evidence" / "phase9" / "task-14-cpp-hook" / "tree"
EVID.mkdir(parents=True, exist_ok=True)

SCAN = r"""
local out = {tag_counts={}, scripts={}, hits={}, errors={}}
local function key(e)
  return tostring(e)
end
-- 1. Tag iterator, correct shape: for e in nl_entities_with_tag(tag) do ... end
local tags = {'script','scripts','trigger','player','light_element','oob_gate_helper',
              'character_space','characterspace','mind_place','module','system'}
for _, tag in ipairs(tags) do
  local n, err = 0, nil
  local ok = pcall(function()
    for _ in nl_entities_with_tag(tag) do n = n + 1 end
  end)
  if not ok then err = 'iter_failed' end
  out.tag_counts[tag] = {n=n, err=err}
end
-- 2. Walk up from the player to the root.
local player = nl_player()
out.player_type = type(player)
local okh, hv = pcall(nl_has_function, player, 'debug_info')
out.player_has_fn_ok = okh
out.player_has_fn_err = okh and nil or tostring(hv)
local root = player
local depth = 0
while root ~= nil and depth < 64 do
  local ok, p = pcall(nl_parent, root)
  if not ok or p == nil then break end
  root = p
  depth = depth + 1
end
out.root_type = type(root)
out.root_depth = depth
local okn, rn = pcall(nl_script_name, root)
out.root_name = okn and tostring(rn) or nil
-- 3. Breadth-first walk down from the root, collecting script names.
local queue = {root}
local head = 1
local visited = 0
local seen = {}
local names = {}
local cap = 60000
while head <= #queue and visited < cap do
  local e = queue[head]; head = head + 1
  visited = visited + 1
  local k = key(e)
  if not seen[k] then
    seen[k] = true
    local oks, is_s = pcall(nl_is_script, e)
    if oks and is_s then
      local oknm, nm = pcall(nl_script_name, e)
      if oknm and type(nm) == 'string' then
        names[nm] = (names[nm] or 0) + 1
        local lower = string.lower(nm)
        if string.find(lower, 'character', 1, true) or string.find(lower, 'mind', 1, true)
           or string.find(lower, 'module_switch', 1, true) then
          local h = {name=nm}
          local okt, ht = pcall(nl_has_function, e, 'transition_to_realworld')
          h.trans = okt and ht or false
          local okr, hr = pcall(nl_has_function, e, 'request_transition')
          h.request = okr and hr or false
          local okd, hd = pcall(nl_has_function, e, 'debug_info')
          h.debug = okd and hd or false
          h.handle = tostring(e)
          table.insert(out.hits, h)
        end
      end
    end
    local okc, kids = pcall(nl_children, e)
    if okc and type(kids) == 'table' then
      for _, c in ipairs(kids) do
        local ck = key(c)
        if not seen[ck] then queue[#queue + 1] = c end
      end
    end
  end
end
out.visited = visited
local total = 0
for _ in pairs(names) do total = total + 1 end
out.script_name_count = total
local sample = {}
for nm, _ in pairs(names) do
  if #sample < 80 then sample[#sample + 1] = nm end
end
out.script_names = sample
return out
"""


def main() -> int:
    host_dir = ROOT / "test_game_host"
    host_inst = ROOT / "local" / "instances" / "t14_tree_host"
    p2.deploy_mod_to(host_dir)
    p2.verify_original_manifest("pre_t14_tree")
    owner = f"t14_tree_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=1, ttl=1800, wait=20)
    proc = None
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    try:
        proc = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                  username="T14Tree", account_id="164090", extra_args=extra)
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

            ok, val, err = p3.try_eval_luau(b, SCAN)
            (EVID / "tree_scan.json").write_text(
                json.dumps({"ok": ok, "value": val, "err": err}, indent=2), encoding="utf-8")
            print(f"[TREE] ok={ok} err={str(err)[:160]}", flush=True)
            if isinstance(val, dict):
                print(f"  tag_counts={json.dumps(val.get('tag_counts'))[:400]}", flush=True)
                print(f"  player_type={val.get('player_type')} root_name={val.get('root_name')} "
                      f"root_depth={val.get('root_depth')} visited={val.get('visited')} "
                      f"script_names={val.get('script_name_count')}", flush=True)
                for h in val.get("hits", [])[:30]:
                    print(f"  HIT {h}", flush=True)
                print(f"  sample names={json.dumps(val.get('script_names'))[:600]}", flush=True)
            print("T14-TREE DONE", flush=True)
            return 0
    finally:
        if proc is not None:
            try:
                proc.terminate(); proc.wait(timeout=8)
            except Exception:
                try: proc.kill()
                except Exception: pass
        try:
            p2.verify_original_manifest("post_t14_tree")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        gameslot.release(owner=owner)


if __name__ == "__main__":
    raise SystemExit(main())
