#!/usr/bin/env python3
"""Task-14: which loader gives us the character-space controller's script table?

`nl_script_entity`, `nl_has_function` and `nl_call_function` all take a script
*table* (it carries a hidden `__gid` lightuserdata, per the disassembly at
0x1F06700). So the question is which loader call returns the controller's
table. This asks the engine, on the gameplay VM only (running require on
menu/audio VMs crashed the game in earlier attempts), and reports each
result's type, whether it has our entry points, and its key names.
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

EVID = ROOT / ".omo" / "evidence" / "phase9" / "task-14-cpp-hook" / "require"
EVID.mkdir(parents=True, exist_ok=True)

PROBE = r"""
local out = {tries={}, systems={}}
local names = {
  'character_space',
  'characterspace_controller',
  'generic/character_space/characterspace_controller',
  'characterspace_streamer',
  'module_switcher',
  'generic/character_space/module_switcher',
  'mind_place_streamer',
  'gameworld_mind_place/mind_place_streamer',
  'audio.global_state_manager',
}
local function keys_of(t, cap)
  local ks = {}
  local n = 0
  if type(t) ~= 'table' then return ks end
  pcall(function()
    for k, _ in pairs(t) do
      n = n + 1
      if n <= cap then table.insert(ks, tostring(k)) end
    end
  end)
  ks.n = n
  return ks
end
local function describe(v)
  local d = {t=type(v)}
  if type(v) == 'table' then
    local okh, hv = pcall(nl_has_function, v, 'transition_to_realworld')
    d.has_trans = okh and hv or false
    local okd, dv = pcall(nl_has_function, v, 'debug_info')
    d.has_debug = okd and dv or false
    local okr, rv = pcall(nl_has_function, v, 'request_transition')
    d.has_request = okr and rv or false
    d.keys = keys_of(v, 40)
  end
  return d
end
for _, n in ipairs(names) do
  local row = {name=n}
  local ok1, v1 = pcall(require_system, n)
  row.rs_ok = ok1
  row.rs = ok1 and describe(v1) or {err=tostring(v1)}
  local ok2, v2 = pcall(require, n)
  row.r_ok = ok2
  row.r = ok2 and describe(v2) or {err=tostring(v2)}
  table.insert(out.tries, row)
end
for _, s in ipairs({'motion_system','character_space','characterspace_controller','gameplay.enemy_spawn_system'}) do
  local ok, v = pcall(nl_system_entities, s)
  local row = {name=s, ok=ok, t=type(v)}
  if ok and type(v) == 'table' then
    local n = 0
    for _ in pairs(v) do n = n + 1 end
    row.count = n
    local first = v[1]
    row.first_t = type(first)
    if first ~= nil then
      local oks, sn = pcall(nl_script_name, first)
      row.script_name = oks and tostring(sn) or nil
    end
  end
  table.insert(out.systems, row)
end
return out
"""


def main() -> int:
    host_dir = ROOT / "test_game_host"
    host_inst = ROOT / "local" / "instances" / "t14_require_host"
    p2.deploy_mod_to(host_dir)
    p2.verify_original_manifest("pre_t14_require")
    owner = f"t14_require_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=1, ttl=1200, wait=20)
    proc = None
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    try:
        proc = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                  username="T14Req", account_id="164090", extra_args=extra)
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

            ok, val, err = p3.try_eval_luau(b, PROBE)
            (EVID / "require_probe.json").write_text(
                json.dumps({"ok": ok, "value": val, "err": err}, indent=2), encoding="utf-8")
            print(f"[REQUIRE] ok={ok} err={err}", flush=True)
            if isinstance(val, dict):
                for row in val.get("tries", []):
                    print(f"  {row.get('name')}", flush=True)
                    print(f"     require_system: {json.dumps(row.get('rs'))[:400]}", flush=True)
                    print(f"     require       : {json.dumps(row.get('r'))[:400]}", flush=True)
                for row in val.get("systems", []):
                    print(f"  system {row}", flush=True)
            print("T14-REQUIRE DONE", flush=True)
            return 0
    finally:
        if proc is not None:
            try:
                proc.terminate(); proc.wait(timeout=8)
            except Exception:
                try: proc.kill()
                except Exception: pass
        try:
            p2.verify_original_manifest("post_t14_require")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        gameslot.release(owner=owner)


if __name__ == "__main__":
    raise SystemExit(main())
