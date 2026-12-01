#!/usr/bin/env python3
"""Task-14: discover + call the controller inside a REAL mind-place entry.

Everything probed at Cauldron Lake came back empty because the mind-place
content streams with Bright Falls, not Cauldron Lake. This runs the local
two-instance route (UDP, client-first Cauldron Lake -> Bright Falls), forces
the entry, and then, once the client reports local_in_character_space:

  * mindplace.probe_globals (C++)
  * an inline entity/script scan (nl_entities_with_tag, nl_children_recursive,
    nl_script_name, nl_has_function) on the client
  * if a script entity answers has_function('transition_to_realworld'), call
    nl_call_function(entity, 'transition_to_realworld', true) once and report
    the resulting facts/state.

Read only until the single exit call. Evidence under
.omo/evidence/phase9/task-14-cpp-hook/bf_discover/.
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
import aw2_coop_launcher as launcher
import gameslot

EVID = ROOT / ".omo" / "evidence" / "phase9" / "task-14-cpp-hook" / "bf_discover"
EVID.mkdir(parents=True, exist_ok=True)

DISCOVER = r"""
local out = {tags={}, names={}, hits={}, counts={}}
local function note(tag, e)
  local okn, nm = pcall(nl_script_name, e)
  if okn and type(nm) == 'string' then
    out.names[nm] = (out.names[nm] or 0) + 1
    local lower = string.lower(nm)
    if string.find(lower, 'character', 1, true) or string.find(lower, 'mind', 1, true)
       or string.find(lower, 'module', 1, true) or string.find(lower, 'switch', 1, true)
       or string.find(lower, 'space', 1, true) then
      local okh, hv = pcall(nl_has_function, e, 'transition_to_realworld')
      local okh2, hv2 = pcall(nl_has_function, e, 'request_transition')
      local okh3, hv3 = pcall(nl_has_function, e, 'manual_switch_to_real_world')
      local okh4, hv4 = pcall(nl_has_function, e, 'debug_info')
      table.insert(out.hits, {name=nm, tag=tag, s=tostring(e),
                              trans=(okh and hv or false),
                              request=(okh2 and hv2 or false),
                              manual=(okh3 and hv3 or false),
                              debug=(okh4 and hv4 or false)})
    end
    return true
  end
  return false
end
local p = nl_player()
out.player = {t=type(p), s=tostring(p)}
local okp, pn = pcall(nl_script_name, p)
out.player.name = okp and tostring(pn) or nil

-- tag iterators: the mind-place scripts are placed entities with tags
local tags = {'player','script','scripts','character','character_space','characterspace',
              'mind_place','mindplace','module','system','systems','trigger','level','world'}
for _, tag in ipairs(tags) do
  local n, s = 0, 0
  local ok, err = pcall(function()
    for e in nl_entities_with_tag(tag) do
      n = n + 1
      if n <= 3000 then
        if note(tag, e) then s = s + 1 end
      else
        break
      end
    end
  end)
  out.tags[tag] = {n=n, scripts=s, err=(ok and nil or tostring(err))}
end
-- tree from the player's parent
local okpar, par = pcall(nl_parent, p)
if okpar and par ~= nil then
  local n, s = 0, 0
  pcall(function()
    for e in nl_children_recursive(par) do
      n = n + 1
      if n <= 30000 then
        if note('recursive_parent', e) then s = s + 1 end
      else
        break
      end
    end
  end)
  out.counts.recursive_parent = {n=n, scripts=s}
end
local total = 0
for _ in pairs(out.names) do total = total + 1 end
out.unique_script_names = total
return out
"""

CALL_EXIT = r"""
local out = {attempts={}}
local function try(handle, fn, ...)
  local okh, hv = pcall(nl_has_function, handle, fn)
  local row = {fn=fn, has=(okh and hv or false)}
  if okh and hv then
    local ok, res = pcall(nl_call_function, handle, fn, ...)
    row.called = ok
    row.result = tostring(res)
  end
  table.insert(out.attempts, row)
  return okh and hv or false
end
local TARGETS = {}
local p = nl_player()
TARGETS[#TARGETS + 1] = p
local okpar, par = pcall(nl_parent, p)
if okpar and par ~= nil then TARGETS[#TARGETS + 1] = par end
for _, tag in ipairs({'character','character_space','characterspace','mind_place','module','script'}) do
  pcall(function()
    for e in nl_entities_with_tag(tag) do
      local okn, nm = pcall(nl_script_name, e)
      if okn and type(nm) == 'string' then
        local lower = string.lower(nm)
        if string.find(lower, 'character', 1, true) or string.find(lower, 'mind', 1, true)
           or string.find(lower, 'module', 1, true) then
          TARGETS[#TARGETS + 1] = e
        end
      end
    end
  end)
end
local acted = false
for _, h in ipairs(TARGETS) do
  if acted then break end
  if try(h, 'manual_switch_to_real_world', false) then acted = true end
  if not acted and try(h, 'request_transition', false, true) then acted = true end
  if not acted and try(h, 'transition_to_realworld', true) then acted = true end
end
out.acted = acted
local facts = {'character_space/transition_status','character_space/player_position',
               'character_space/in_character_space'}
out.facts = {}
for _, f in ipairs(facts) do
  local okf, v = pcall(nl_global_fact, f)
  out.facts[f] = okf and tostring(v) or ('ERR ' .. tostring(v))
end
return out
"""


def wait_world(b, ep: str, timeout_s: float) -> dict:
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
    raise AssertionError(f"never in world {ep}: {last}")


def start_episode(b) -> None:
    for _ in range(4):
        p3.try_eval_luau(
            b,
            "nl_global_fact('missions/active_thread', 'return', 'persistent'); "
            "nl_global_fact('missions/return', 12, 'persistent'); "
            "nl_game_start_episode('brightfalls', 'jp_010_front_of_diner'); return true",
        )
        time.sleep(4.0)
        try:
            _, ph = p3.exec_json(b, "puppet.status")
            _, lh = p3.exec_json(b, "lua.status")
            hx = float(ph.get("local_pos", {}).get("x", 999.0))
            if lh.get("is_loading_level") or ph.get("loading") or (
                    ph.get("episode") == "brightfalls" and hx < 180.0):
                return
        except Exception:
            return


def enter_cs(b, timeout_s: float = 30.0) -> bool:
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
    while time.monotonic() < deadline:
        time.sleep(1.0)
        try:
            _, pc = p3.exec_json(b, "puppet.status")
        except Exception:
            return False
        if pc.get("local_in_character_space"):
            return True
    return False


def main() -> int:
    result: dict = {"probe": "bf_discover", "attempts": []}
    host_dir = ROOT / "test_game_host"
    client_dir = ROOT / "test_game_client"
    host_inst = ROOT / "local" / "instances" / "t14_bfd_host"
    client_inst = ROOT / "local" / "instances" / "t14_bfd_client"

    p2.deploy_mod_to(host_dir)
    p2.deploy_mod_to(client_dir)
    p2.verify_original_manifest("pre_t14_bfd")
    launcher.write_coop_ini(host_dir, transport="udp", role="host", port=27095, target="",
                            session_password="", partner_model="match", saga_outfit=0,
                            alan_outfit=0, auto_reconnect=True, debug_menu=False)
    launcher.write_coop_ini(client_dir, transport="udp", role="client", port=27095,
                            target="127.0.0.1:27095", session_password="", partner_model="match",
                            saga_outfit=0, alan_outfit=0, auto_reconnect=True, debug_menu=False)

    owner = f"t14_bfd_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=2, ttl=3000, wait=20)
    extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes",
             "-skiploadingprompt", "-nodiskcheck"]
    proc_h = proc_c = None
    try:
        proc_h = p2.launch_instance(host_dir, host_inst, slot=slots[0], owner=owner,
                                    username="T14BFH", account_id="164090", extra_args=extra)
        with ExitStack() as stack:
            bh = stack.enter_context(p2.wait_bridge(host_inst / "bridge_endpoint.json", proc_h, timeout_s=120.0))
            proc_c = p2.launch_instance(client_dir, client_inst, slot=slots[1], owner=owner,
                                        username="T14BFC", account_id="164091", extra_args=extra)
            bc = stack.enter_context(p2.wait_bridge(client_inst / "bridge_endpoint.json", proc_c, timeout_s=120.0))
            ok_h, _ = p3.exec_json(bh, "net.host udp 27095")
            ok_c, _ = p3.exec_json(bc, "net.join udp 127.0.0.1:27095")
            print(f"  [net] host={ok_h} join={ok_c}", flush=True)
            time.sleep(3.0)

            p3.exec_json(bc, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
            wait_world(bc, "cauldronlake", 600.0)
            p3.exec_json(bh, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
            wait_world(bh, "cauldronlake", 600.0)
            start_episode(bc)
            wait_world(bc, "brightfalls", 600.0)
            start_episode(bh)
            wait_world(bh, "brightfalls", 600.0)
            print("[OK] both in Bright Falls", flush=True)

            entered = enter_cs(bc)
            result["entered"] = entered
            print(f"[ENTRY] client in_cs={entered}", flush=True)

            if entered:
                time.sleep(2.0)
                ok_g, res_g = p3.exec_json(bc, "mindplace.probe_globals")
                result["globals"] = {"ok": ok_g, "result": res_g}
                det = (res_g or {}).get("detail") or {}
                for vm in (det.get("vms") or []):
                    print(f"  [GLOB] {vm.get('lua_state')} seen={vm.get('globals_seen')} "
                          f"matched={vm.get('matched')}", flush=True)

                ok_d, val_d, err_d = p3.try_eval_luau(bc, DISCOVER)
                result["discover"] = {"ok": ok_d, "value": val_d, "err": err_d}
                print(f"[DISCOVER] ok={ok_d} err={str(err_d)[:160]}", flush=True)
                if isinstance(val_d, dict):
                    print(f"  player={val_d.get('player')}", flush=True)
                    print(f"  tags={json.dumps(val_d.get('tags'))[:400]}", flush=True)
                    print(f"  counts={json.dumps(val_d.get('counts'))}", flush=True)
                    print(f"  unique_names={val_d.get('unique_script_names')} "
                          f"names={json.dumps(val_d.get('names'))[:700]}", flush=True)
                    print(f"  hits={json.dumps(val_d.get('hits'))[:800]}", flush=True)

                ok_e, val_e, err_e = p3.try_eval_luau(bc, CALL_EXIT)
                result["exit"] = {"ok": ok_e, "value": val_e, "err": err_e}
                print(f"[EXIT] ok={ok_e} value={json.dumps(val_e)[:600]} err={str(err_e)[:200]}", flush=True)

                for _ in range(6):
                    time.sleep(3.0)
                    _, pc = p3.exec_json(bc, "puppet.status")
                    print(f"  [POST] in_cs={pc.get('local_in_character_space')} "
                          f"ecs={pc.get('local_ecs_ready')} pos={pc.get('local_pos')}", flush=True)
                    if not pc.get("local_in_character_space"):
                        break

            (EVID / "bf_discover.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
            print("T14-BFD DONE", flush=True)
            return 0
    finally:
        for proc in (proc_h, proc_c):
            if proc is not None:
                try:
                    proc.terminate(); proc.wait(timeout=8)
                except Exception:
                    try: proc.kill()
                    except Exception: pass
        try:
            p2.verify_original_manifest("post_t14_bfd")
            print("[OK] manifest intact", flush=True)
        except Exception as exc:
            print(f"[FAIL] manifest: {exc}", flush=True)
        gameslot.release(owner=owner)


if __name__ == "__main__":
    raise SystemExit(main())
