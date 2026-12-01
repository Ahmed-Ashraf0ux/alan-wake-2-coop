#!/usr/bin/env python3
"""Task-14: nl_children / nl_children_recursive are iterator factories.

Earlier "returned a function" was the factory itself, so the walk never
happened. This iterates them correctly from the player entity (inside the
character space), names every script entity it meets, and runs
nl_has_function on controller-looking ones. Read only.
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

EVID = ROOT / ".omo" / "evidence" / "phase9" / "task-14-cpp-hook" / "tree_iter"
EVID.mkdir(parents=True, exist_ok=True)

PROBE = r"""
local out = {hits={}, names={}, counts={}}
local function note(e)
  local okn, nm = pcall(nl_script_name, e)
  if okn and type(nm) == 'string' then
    out.names[nm] = (out.names[nm] or 0) + 1
    local lower = string.lower(nm)
    if string.find(lower, 'character', 1, true) or string.find(lower, 'mind', 1, true)
       or string.find(lower, 'module', 1, true) or string.find(lower, 'switch', 1, true) then
      local okh, hv = pcall(nl_has_function, e, 'transition_to_realworld')
      local okh2, hv2 = pcall(nl_has_function, e, 'request_transition')
      local okh3, hv3 = pcall(nl_has_function, e, 'manual_switch_to_real_world')
      table.insert(out.hits, {name=nm, s=tostring(e),
                              trans=(okh and hv or false),
                              request=(okh2 and hv2 or false),
                              manual=(okh3 and hv3 or false)})
    end
    return true
  end
  return false
end
local function walk(label, iter)
  local n, scripts, cap = 0, 0, 4000
  local ok, err = pcall(function()
    for e in iter do
      n = n + 1
      if n > cap then break end
      if note(e) then scripts = scripts + 1 end
    end
  end)
  out.counts[label] = {n=n, scripts=scripts, err=(ok and nil or tostring(err))}
end

local p = nl_player()
out.player = {t=type(p), s=tostring(p)}
walk('children_player', nl_children(p))
walk('recursive_player', nl_children_recursive(p))

-- walk up two levels and iterate there too
local node = p
for i = 1, 2 do
  local ok, par = pcall(nl_parent, node)
  if not ok or par == nil then break end
  out['parent' .. i] = {t=type(par), s=tostring(par)}
  local okn, nm = pcall(nl_script_name, par)
  out['parent' .. i].name = okn and tostring(nm) or nil
  walk('children_parent' .. i, nl_children(par))
  walk('recursive_parent' .. i, nl_children_recursive(par))
  node = par
end
-- Also: every tag iterator we know that yields entities inside the space
for _, tag in ipairs({'player','character'}) do
  local okk, it = pcall(nl_entities_with_tag, tag)
  if okk then walk('tag_' .. tag, it) end
end
local total = 0
for _ in pairs(out.names) do total = total + 1 end
out.unique_script_names = total
return out
"""


def main() -> int:
    host_dir = ROOT / "test_game_host"
    host_inst = ROOT / "local" / "instances" / "t14_ti_host"
    p2.deploy_mod_to(host_dir)
    p2.verify_original_manifest("pre_t14_ti")
    owner = f"t14_ti_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=1, ttl=1500, wait=20)
    proc = None
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    try:
        proc = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                  username="T14TI", account_id="164090", extra_args=extra)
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
            (EVID / "tree_iter.json").write_text(
                json.dumps({"entered": entered, "ok": ok, "value": val, "err": err}, indent=2),
                encoding="utf-8")
            print(f"[PROBE] ok={ok} err={str(err)[:160]}", flush=True)
            if isinstance(val, dict):
                print(f"  counts={json.dumps(val.get('counts'))}", flush=True)
                print(f"  unique_script_names={val.get('unique_script_names')}", flush=True)
                print(f"  names={json.dumps(val.get('names'))[:900]}", flush=True)
                print(f"  hits={json.dumps(val.get('hits'))[:700]}", flush=True)
            print("T14-TI DONE", flush=True)
            return 0
    finally:
        if proc is not None:
            try:
                proc.terminate(); proc.wait(timeout=8)
            except Exception:
                try: proc.kill()
                except Exception: pass
        try:
            p2.verify_original_manifest("post_t14_ti")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        gameslot.release(owner=owner)


if __name__ == "__main__":
    raise SystemExit(main())
