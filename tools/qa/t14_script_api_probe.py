#!/usr/bin/env python3
"""Task-14: find the character-space controller as a script entity.

The bindings table has the script-entity API the earlier probes never tried:
  nl_script_entity(name)          -> script entity handle (or nil)
  nl_script_name(ent)             -> the entity's script name
  nl_has_function(ent, fname)     -> does that script define fname?
  nl_call_function(ent, fname...) -> call it through the engine

Single local instance, Cauldron Lake (no forced entry, no second copy): the
controller script is loaded with the world, so this is enough to prove the
lookup and a harmless call (debug_info) before the exit is wired to it.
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

EVID = ROOT / ".omo" / "evidence" / "phase9" / "task-14-cpp-hook" / "script_api"
EVID.mkdir(parents=True, exist_ok=True)

DISCOVER = r"""
local out = {names={}, hits={}}
local names = {
  'characterspace_controller',
  'characterspace_controller.binlua',
  'generic/character_space/characterspace_controller',
  'data/lua_scripts/generic/character_space/characterspace_controller',
  'data/lua_scripts/generic/character_space/characterspace_controller.binlua',
  'character_space',
  'characterspace_streamer',
  'module_switcher',
  'generic/character_space/module_switcher',
  'mind_place_streamer',
  'gameworld_mind_place/mind_place_streamer',
  's015_mind_place_tutorial_checks',
}
for _, n in ipairs(names) do
  local ok, ent = pcall(nl_script_entity, n)
  local row = {name=n, ok=ok, t=type(ent)}
  if ok and ent ~= nil then
    local okn, nm = pcall(nl_script_name, ent)
    if okn then row.script_name = tostring(nm) end
    local oki, id = pcall(nl_script_id, ent)
    if oki then row.script_id = tostring(id) end
    local okh, has = pcall(nl_has_function, ent, 'debug_info')
    row.has_debug_info = okh and has or false
    local okh2, has2 = pcall(nl_has_function, ent, 'transition_to_realworld')
    row.has_transition = okh2 and has2 or false
    local okh3, has3 = pcall(nl_has_function, ent, 'request_transition')
    row.has_request = okh3 and has3 or false
    table.insert(out.hits, row)
  end
  table.insert(out.names, row)
end
return out
"""

CALL_DEBUG = r"""
local out = {}
local ent = nl_script_entity('characterspace_controller')
out.ent_type = type(ent)
if ent ~= nil then
  local ok, res = pcall(nl_call_function, ent, 'debug_info')
  out.call_ok = ok
  out.call_result = tostring(res)
  local ok2, res2 = pcall(nl_call_function, ent, 'debug_info', 'aw2_probe')
  out.call_ok_arg = ok2
  out.call_result_arg = tostring(res2)
end
return out
"""


def main() -> int:
    host_dir = ROOT / "test_game_host"
    host_inst = ROOT / "local" / "instances" / "t14_scriptapi_host"
    p2.deploy_mod_to(host_dir)
    p2.verify_original_manifest("pre_t14_scriptapi")
    owner = f"t14_scriptapi_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=1, ttl=1200, wait=20)
    proc = None
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    result: dict = {}
    try:
        proc = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                  username="T14Api", account_id="164090", extra_args=extra)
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

            ok, val, err = p3.try_eval_luau(b, DISCOVER)
            result["discover"] = {"ok": ok, "value": val, "err": err}
            print(f"[DISCOVER] ok={ok} err={err}", flush=True)
            if isinstance(val, dict):
                for row in val.get("names", []):
                    print(f"   {row.get('name'):70s} t={row.get('t')} "
                          f"script_name={row.get('script_name')} "
                          f"debug={row.get('has_debug_info')} trans={row.get('has_transition')}", flush=True)

            ok2, val2, err2 = p3.try_eval_luau(b, CALL_DEBUG)
            result["call"] = {"ok": ok2, "value": val2, "err": err2}
            print(f"[CALL] ok={ok2} value={json.dumps(val2)[:400]} err={err2}", flush=True)

            (EVID / "script_api_probe.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
            print("T14-SCRIPTAPI DONE", flush=True)
            return 0
    finally:
        if proc is not None:
            try:
                proc.terminate(); proc.wait(timeout=8)
            except Exception:
                try: proc.kill()
                except Exception: pass
        try:
            p2.verify_original_manifest("post_t14_scriptapi")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        gameslot.release(owner=owner)


if __name__ == "__main__":
    raise SystemExit(main())
