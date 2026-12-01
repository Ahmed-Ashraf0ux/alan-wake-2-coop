#!/usr/bin/env python3
"""Task-14: find the character-space controller's script ENTITY.

Disassembly of the bindings settles the shapes:
  nl_call_function(entity, "fn", ...)   arg1 lightuserdata, arg2 string
  nl_has_function(entity_or_table, "fn") arg1 lightuserdata or script table
  nl_entity_data(entity)                arg1 lightuserdata
  nl_script_entity(script_table)        arg1 table -> its __gid handle

So the exit is one call away IF we can name the controller's entity. This scan
is read-only: tag queries, script names, and has_function lookups.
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

EVID = ROOT / ".omo" / "evidence" / "phase9" / "task-14-cpp-hook" / "entity_scan"
EVID.mkdir(parents=True, exist_ok=True)

SCAN = r"""
local out = {tags={}, scripts={}, hits={}}
local tags = {'script','scripts','system','systems','generic','level','world',
              'character_space','characterspace','mind_place','player','trigger'}
local function name_of(e)
  local ok, n = pcall(nl_script_name, e)
  if ok and type(n) == 'string' then return n end
  return nil
end
local seen_names = {}
local total_scripts = 0
for _, tag in ipairs(tags) do
  local row = {tag=tag}
  local ok, list = pcall(nl_entities_with_tag, tag)
  row.ok = ok
  if not ok then
    row.err = tostring(list)
  else
    row.t = type(list)
    if type(list) == 'table' then
      local n = 0
      local names = {}
      for _, e in ipairs(list) do
        n = n + 1
        if n <= 600 then
          local oks, is_s = pcall(nl_is_script, e)
          if oks and is_s then
            local nm = name_of(e)
            if nm ~= nil then
              total_scripts = total_scripts + 1
              if not seen_names[nm] then
                seen_names[nm] = true
                if #names < 60 then table.insert(names, nm) end
              end
              local lower = string.lower(nm)
              if string.find(lower, 'character', 1, true) or string.find(lower, 'mind', 1, true)
                 or string.find(lower, 'module', 1, true) or string.find(lower, 'switch', 1, true) then
                local h = {name=nm, tag=tag}
                local okt, ht = pcall(nl_has_function, e, 'transition_to_realworld')
                h.trans = okt and ht or false
                local okd, hd = pcall(nl_has_function, e, 'debug_info')
                h.debug = okd and hd or false
                local okr, hr = pcall(nl_has_function, e, 'request_transition')
                h.request = okr and hr or false
                table.insert(out.hits, h)
              end
            end
          end
        end
      end
      row.count = n
      row.names = names
    end
  end
  table.insert(out.tags, row)
end
out.total_scripts = total_scripts
-- What does entity data look like on a script we can name?
if #out.hits > 0 then
  local ok, list = pcall(nl_entities_with_tag, out.hits[1].tag)
  if ok and type(list) == 'table' then
    for _, e in ipairs(list) do
      if name_of(e) == out.hits[1].name then
        local okd, d = pcall(nl_entity_data, e)
        out.sample_data = {ok=okd, t=type(d)}
        if okd and type(d) == 'table' then
          local ks = {}
          local n = 0
          pcall(function() for k,_ in pairs(d) do n=n+1; if n<=20 then table.insert(ks, tostring(k)) end end end)
          out.sample_data.keys = ks
        else
          out.sample_data.err = tostring(d)
        end
        break
      end
    end
  end
end
return out
"""


def main() -> int:
    host_dir = ROOT / "test_game_host"
    host_inst = ROOT / "local" / "instances" / "t14_entity_host"
    p2.deploy_mod_to(host_dir)
    p2.verify_original_manifest("pre_t14_entity")
    owner = f"t14_entity_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=1, ttl=1500, wait=20)
    proc = None
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    try:
        proc = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                  username="T14Ent", account_id="164090", extra_args=extra)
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
            (EVID / "entity_scan.json").write_text(
                json.dumps({"ok": ok, "value": val, "err": err}, indent=2), encoding="utf-8")
            print(f"[SCAN] ok={ok} err={str(err)[:200]}", flush=True)
            if isinstance(val, dict):
                for row in val.get("tags", []):
                    print(f"  tag {row.get('tag'):16s} ok={row.get('ok')} t={row.get('t')} "
                          f"count={row.get('count')} names={json.dumps(row.get('names'))[:220]}", flush=True)
                print(f"  total_scripts={val.get('total_scripts')}", flush=True)
                for h in val.get("hits", [])[:30]:
                    print(f"  HIT {h}", flush=True)
                print(f"  sample_data={json.dumps(val.get('sample_data'))[:300]}", flush=True)
            print("T14-ENTITY DONE", flush=True)
            return 0
    finally:
        if proc is not None:
            try:
                proc.terminate(); proc.wait(timeout=8)
            except Exception:
                try: proc.kill()
                except Exception: pass
        try:
            p2.verify_original_manifest("post_t14_entity")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        gameslot.release(owner=owner)


if __name__ == "__main__":
    raise SystemExit(main())
