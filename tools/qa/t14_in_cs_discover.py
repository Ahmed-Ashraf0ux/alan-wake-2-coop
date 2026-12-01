#!/usr/bin/env python3
"""Task-14: discover the controller INSIDE the character space, on one instance.

Everything found so far was probed outside the Mind Place, where the
controller's script entity most likely does not exist yet. This runs the
forced entry (the same T2 fact/avatar/TAB sequence) on a single local
instance -- Cauldron Lake first, Bright Falls as fallback -- and once
`local_in_character_space` is true it runs, read-only:

  * mindplace.probe_globals   (C++ global-table probe, every VM)
  * a Lua scan: tag iterator counts, entity handle types, every script name
    reachable from the tag iterators, and nl_has_function on any hit

so the next run can call the exit on the real handle.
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

EVID = ROOT / ".omo" / "evidence" / "phase9" / "task-14-cpp-hook" / "in_cs"
EVID.mkdir(parents=True, exist_ok=True)

SCAN = r"""
local out = {tags={}, handles={}, hits={}, vm_globals={}}
local tags = {'player','script','scripts','trigger','character_space','characterspace',
              'mind_place','mindplace','module','system','systems','saga','character',
              'player_character','gameplay','level','world','generic'}
for _, tag in ipairs(tags) do
  local row = {tag=tag, n=0, scripts=0, names={}}
  local ok, err = pcall(function()
    for e in nl_entities_with_tag(tag) do
      row.n = row.n + 1
      if row.n <= 400 then
        local okt, t = pcall(function() return type(e) end)
        if row.n == 1 then row.handle_type = t end
        local oks, is_s = pcall(nl_is_script, e)
        if oks and is_s then
          row.scripts = row.scripts + 1
          local okn, nm = pcall(nl_script_name, e)
          if okn and type(nm) == 'string' then
            if #row.names < 40 then table.insert(row.names, nm) end
            local lower = string.lower(nm)
            if string.find(lower, 'character', 1, true) or string.find(lower, 'mind', 1, true)
               or string.find(lower, 'module', 1, true) or string.find(lower, 'switch', 1, true) then
              local h = {name=nm, tag=tag, handle=tostring(e)}
              local ok1, v1 = pcall(nl_has_function, e, 'transition_to_realworld')
              h.trans = ok1 and v1 or false
              local ok2, v2 = pcall(nl_has_function, e, 'request_transition')
              h.request = ok2 and v2 or false
              local ok3, v3 = pcall(nl_has_function, e, 'debug_info')
              h.debug = ok3 and v3 or false
              table.insert(out.hits, h)
            end
          end
        end
      else
        break
      end
    end
  end)
  if not ok then row.err = tostring(err) end
  table.insert(out.tags, row)
end
-- Player handle: type + whether the script API accepts it
local p = nl_player()
out.player = {t=type(p), s=tostring(p)}
local okp, vp = pcall(nl_has_function, p, 'debug_info')
out.player.has_fn_ok = okp
out.player.has_fn_err = okp and nil or tostring(vp)
-- Global facts that describe the space state
local facts = {'character_space/transition_status','character_space/player_position',
               'character_space/in_character_space','character_space/modules/module_evidence_board/active'}
out.facts = {}
for _, f in ipairs(facts) do
  local okf, v = pcall(nl_global_fact, f)
  out.facts[f] = okf and tostring(v) or ('ERR ' .. tostring(v))
end
return out
"""


def enter_cs(b, label: str, timeout_s: float = 25.0) -> dict:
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
    deadline = time.monotonic() + timeout_s
    last = {}
    while time.monotonic() < deadline:
        time.sleep(1.0)
        try:
            _, pc = p3.exec_json(b, "puppet.status")
        except Exception as exc:
            return {"entered": False, "err": str(exc)}
        last = {"in_cs": pc.get("local_in_character_space"), "ecs": pc.get("local_ecs_ready"),
                "pos": pc.get("local_pos")}
        if pc.get("local_in_character_space"):
            return {"entered": True, **last}
    return {"entered": False, **last}


def go_world(b, episode: str, jp: str, timeout_s: float = 600.0) -> dict:
    p3.exec_json(b, f"game.start_world gameworld {episode} {jp} 1")
    deadline = time.monotonic() + timeout_s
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
            return last
        time.sleep(1.5)
    return last or {}


def main() -> int:
    host_dir = ROOT / "test_game_host"
    host_inst = ROOT / "local" / "instances" / "t14_incs_host"
    p2.deploy_mod_to(host_dir)
    p2.verify_original_manifest("pre_t14_incs")
    owner = f"t14_incs_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=1, ttl=2400, wait=20)
    proc = None
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    result: dict = {"entry": [], "scan": {}, "globals": {}}
    try:
        proc = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                  username="T14InCS", account_id="164090", extra_args=extra)
        with ExitStack() as stack:
            b = stack.enter_context(p2.wait_bridge(host_inst / "bridge_endpoint.json", proc, timeout_s=120.0))

            go_world(b, "cauldronlake", "jp_000_arrival_at_parking_area")
            time.sleep(3.0)
            e1 = enter_cs(b, "cauldronlake")
            result["entry"].append({"where": "cauldronlake", **e1})
            print(f"[ENTRY cauldronlake] {e1}", flush=True)

            if not e1.get("entered"):
                go_world(b, "brightfalls", "jp_010_front_of_diner")
                time.sleep(4.0)
                e2 = enter_cs(b, "brightfalls")
                result["entry"].append({"where": "brightfalls", **e2})
                print(f"[ENTRY brightfalls] {e2}", flush=True)

            time.sleep(2.0)
            ok, res = p3.exec_json(b, "mindplace.probe_globals")
            result["globals"] = {"ok": ok, "result": res}
            det = (res or {}).get("detail") or {}
            for vm in (det.get("vms") or []):
                print(f"  [GLOB] {vm.get('lua_state')} seen={vm.get('globals_seen')} "
                      f"matched={vm.get('matched')} found={list((vm.get('found') or {}).keys())}", flush=True)

            ok2, val2, err2 = p3.try_eval_luau(b, SCAN)
            result["scan"] = {"ok": ok2, "value": val2, "err": err2}
            print(f"[SCAN] ok={ok2} err={str(err2)[:200]}", flush=True)
            if isinstance(val2, dict):
                for row in val2.get("tags", []):
                    if row.get("n"):
                        print(f"  tag {row.get('tag'):16s} n={row.get('n')} scripts={row.get('scripts')} "
                              f"type={row.get('handle_type')} names={json.dumps(row.get('names'))[:200]}", flush=True)
                print(f"  player={val2.get('player')}", flush=True)
                print(f"  hits={json.dumps(val2.get('hits'))[:800]}", flush=True)
                print(f"  facts={json.dumps(val2.get('facts'))[:400]}", flush=True)

            (EVID / "in_cs_discover.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
            print("T14-INCS DONE", flush=True)
            return 0
    finally:
        if proc is not None:
            try:
                proc.terminate(); proc.wait(timeout=8)
            except Exception:
                try: proc.kill()
                except Exception: pass
        try:
            p2.verify_original_manifest("post_t14_incs")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        gameslot.release(owner=owner)


if __name__ == "__main__":
    raise SystemExit(main())
