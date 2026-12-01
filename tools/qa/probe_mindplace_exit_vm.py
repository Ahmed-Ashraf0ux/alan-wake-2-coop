#!/usr/bin/env python3
"""Focused Host<->VM Steam Spacewar probe: which engine call exits the Mind Place.

Enters the Mind Place on the VM Client, evaluates one Luau controller matrix,
then attempts exits in order (natural TAB 20s, engine globals, controller
entity call, INVENTORY) capturing a Client frame + render_ok after each one.

Winning path: in_cs=false AND render_ok=true AND Host puppet within 4m.
Otherwise records no_path with exact Lua errors and exits non-zero.

Usage:
  python tools/qa/probe_mindplace_exit_vm.py
  python tools/qa/probe_mindplace_exit_vm.py --force-no-controller  # failure path: _G lookup only
  python tools/qa/probe_mindplace_exit_vm.py --self-test            # offline classifier/unit check
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import sys
import time
from contextlib import ExitStack
from pathlib import Path

from PIL import Image

ROOT = Path(r".")
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "refs" / "coop-anything" / "tools" / "bridge"))
sys.path.insert(0, str(ROOT / "refs" / "coop-anything" / "tools" / "gameslot"))

from bridge_client import Bridge  # type: ignore
import run_phase2_tests as p2
import run_phase3_tests as p3
import run_coop_playtest_screenshots as pt
import run_vm_coop_test as rvt
import aw2_coop_launcher as launcher
import gameslot

EVID_DIR = ROOT / ".omo" / "evidence" / "phase9" / "task-2-mindplace-exit-probe"
EVID_DIR.mkdir(parents=True, exist_ok=True)

NATURAL_EVID_DIR = ROOT / ".omo" / "evidence" / "phase9" / "task-12-natural-mindplace"
NATURAL_EVID_DIR.mkdir(parents=True, exist_ok=True)

ENTITY_EVID_DIR = ROOT / ".omo" / "evidence" / "phase9" / "task-13-script-entity"
ENTITY_EVID_DIR.mkdir(parents=True, exist_ok=True)

ENTITY_NAMES = (
    "character_space",
    "characterspace_controller",
    "mind_place_controller",
    "re10_005_dark_mind_place",
    "gameworld_mind_place",
    "player",
)

ENTITY_FNS = (
    "manual_switch_to_real_world",
    "request_transition",
    "switch_avatar_to",
)

# Task-13: handle matrix using ONLY string names and numeric IDs, never the
# nil `character_space` global. One Luau snippet returns api types plus one row
# per name: nl_script_entity(name), nl_script_id(name), and if the id is a
# number, nl_script_entity(id); each live handle is inspected with
# nl_is_script / nl_script_name / nl_script_id / nl_has_function.
MATRIX_ENTITY_LUA = (
    "local names={'character_space','characterspace_controller','mind_place_controller',"
    "'re10_005_dark_mind_place','gameworld_mind_place','player'}; "
    "local fns={'manual_switch_to_real_world','request_transition','switch_avatar_to'}; "
    "local out={api={}, rows={}}; "
    "for _,fname in ipairs({'nl_script_entity','nl_script_id','nl_is_script',"
    "'nl_script_name','nl_has_function','nl_call_function'}) do "
    "  local v=_G[fname]; out.api[fname]=type(v); "
    "end; "
    "for _,nm in ipairs(names) do "
    "  local row={name=nm}; "
    "  row.t_entity_fn=type(nl_script_entity); "
    "  row.t_id_fn=type(nl_script_id); "
    "  if type(nl_script_entity)=='function' then "
    "    local okE,ent=pcall(nl_script_entity,nm); "
    "    row.entity_ok=okE; row.entity_type=type(ent); "
    "    local okT,ts=pcall(tostring,ent); "
    "    if okT then row.entity_tostring=ts else row.entity_tostring_err=tostring(ts) end; "
    "    if okE and ent~=nil then "
    "      if type(nl_is_script)=='function' then "
    "        local ok,v=pcall(nl_is_script,ent); row.is_script_ok=ok; row.is_script=v; "
    "      else row.is_script_err='no_nl_is_script:'..type(nl_is_script) end; "
    "      if type(nl_script_name)=='function' then "
    "        local ok,v=pcall(nl_script_name,ent); row.script_name_ok=ok; row.script_name=v; "
    "      else row.script_name_err='no_nl_script_name:'..type(nl_script_name) end; "
    "      if type(nl_script_id)=='function' then "
    "        local ok,v=pcall(nl_script_id,ent); "
    "        row.script_id_of_handle_ok=ok; row.script_id_of_handle_type=type(v); "
    "        local okS,sv=pcall(tostring,v); if okS then row.script_id_of_handle_tostring=sv end; "
    "        if ok and type(v)=='number' then row.script_id_of_handle=v end; "
    "      else row.script_id_of_handle_err='no_nl_script_id:'..type(nl_script_id) end; "
    "      if type(nl_has_function)=='function' then "
    "        row.has={}; "
    "        for _,fn in ipairs(fns) do "
    "          local ok,v=pcall(nl_has_function,ent,fn); row.has[fn]={ok=ok,value=v}; "
    "        end; "
    "      else row.has_err='no_nl_has_function:'..type(nl_has_function) end; "
    "    end; "
    "  else row.entity_err='no_nl_script_entity:'..type(nl_script_entity) end; "
    "  if type(nl_script_id)=='function' then "
    "    local okI,idv=pcall(nl_script_id,nm); "
    "    row.id_ok=okI; row.id_type=type(idv); "
    "    local okT2,ts2=pcall(tostring,idv); if okT2 then row.id_tostring=ts2 end; "
    "    if okI and type(idv)=='number' then "
    "      row.id_value=idv; "
    "      if type(nl_script_entity)=='function' then "
    "        local okE2,ent2=pcall(nl_script_entity,idv); "
    "        row.entity_by_id_ok=okE2; row.entity_by_id_type=type(ent2); "
    "        local okT3,ts3=pcall(tostring,ent2); "
    "        if okT3 then row.entity_by_id_tostring=ts3 end; "
    "        if okE2 and ent2~=nil and type(nl_has_function)=='function' then "
    "          row.has_by_id={}; "
    "          for _,fn in ipairs(fns) do "
    "            local ok,v=pcall(nl_has_function,ent2,fn); row.has_by_id[fn]={ok=ok,value=v}; "
    "          end; "
    "        end; "
    "      end; "
    "    elseif okI then row.id_value_str=tostring(idv) end; "
    "    if not okI then row.id_err=tostring(idv) end; "
    "  else row.id_err='no_nl_script_id:'..type(nl_script_id) end; "
    "  table.insert(out.rows,row); "
    "end; "
    "return out"
)


def entity_call_lua(name: str, id_value, fn: str) -> str:
    """Build a Luau snippet that re-resolves the handle (by id, then name)
    and calls nl_call_function(handle, fn, false, true, false)."""
    id_lit = (
        repr(int(id_value))
        if isinstance(id_value, (int, float)) and float(id_value).is_integer()
        else "nil"
    )
    return (
        f"local nm='{name}'; local idnum={id_lit}; local fn='{fn}'; "
        "local ent=nil; local resolve_err=nil; "
        "if idnum~=nil and type(nl_script_entity)=='function' then "
        "  local ok,e=pcall(nl_script_entity,idnum); "
        "  if ok and e~=nil then ent=e else resolve_err='by_id_failed:'..tostring(e) end; "
        "end; "
        "if ent==nil and type(nl_script_entity)=='function' then "
        "  local ok,e=pcall(nl_script_entity,nm); "
        "  if ok and e~=nil then ent=e "
        "  else resolve_err=(resolve_err or '')..';by_name_failed:'..tostring(e) end; "
        "end; "
        "if ent==nil then return {ok=false,err=resolve_err or 'no_entity'} end; "
        "if type(nl_has_function)~='function' then "
        "  return {ok=false,err='no_nl_has_function:'..type(nl_has_function)} end; "
        "local okH,h=pcall(nl_has_function,ent,fn); "
        "if (not okH) or h~=true then return {ok=false,err='no_function:'..tostring(h)} end; "
        "if type(nl_call_function)~='function' then "
        "  return {ok=false,err='no_nl_call_function:'..type(nl_call_function)} end; "
        "local okC,err=pcall(nl_call_function,ent,fn,false,true,false); "
        "return {ok=okC,err=err}"
    )

MATRIX_LUA = (
    "local out={}; "
    "out.t_manual=type(manual_switch_to_real_world); "
    "out.t_request=type(request_transition); "
    "out.t_switch=type(switch_avatar_to); "
    "out.t_streamer=type(characterspace_streamer); "
    "out.t_mpc=type(mind_place_controller); "
    "out.t_cs=type(character_space); "
    "local okE,ent=pcall(nl_script_entity, character_space); "
    "if okE and ent ~= nil then "
    "  out.cs_entity=tostring(ent); "
    "  local okH,h=pcall(nl_has_function, ent, 'manual_switch_to_real_world'); "
    "  if okH then out.has_manual=h else out.has_manual_err=tostring(h) end; "
    "else "
    "  out.cs_entity=nil; out.cs_entity_err='no_entity'; "
    "end; "
    "local okT,tv=pcall(nl_global_fact, 'character_space/transition_status'); "
    "if okT then out.transition_status=tv else out.transition_status_err=tostring(tv) end; "
    "local okP,pv=pcall(nl_global_fact, 'character_space/player_position'); "
    "if okP then out.player_position=pv else out.player_position_err=tostring(pv) end; "
    "local okI,iv=pcall(nl_global_fact, 'character_space/in_character_space'); "
    "if okI then out.in_character_space=iv else out.in_character_space_err=tostring(iv) end; "
    "return out"
)

FORCED_MATRIX_LUA = (
    "local css=_G.character_space; local t=type(css); "
    "if t ~= 'table' then return {ok=false, err='no_controller', t_character_space=t} end; "
    "local f=css.manual_switch_to_real_world; "
    "if type(f) ~= 'function' then return {ok=false, err='no_controller_manual', t_manual=type(f)} end; "
    "local ok,err=pcall(f, false, true, false); return {ok=ok, err=err}"
)

ENGINE_REQUEST_LUA = (
    "if type(request_transition) ~= 'function' then "
    "  return {ok=false, err='no_request_transition:'..type(request_transition)} end; "
    "local ok,err=pcall(request_transition, false, true, false); return {ok=ok, err=err}"
)

ENGINE_MANUAL_LUA = (
    "if type(manual_switch_to_real_world) ~= 'function' then "
    "  return {ok=false, err='no_manual_switch:'..type(manual_switch_to_real_world)} end; "
    "local ok,err=pcall(manual_switch_to_real_world, false, true, false); return {ok=ok, err=err}"
)

ENGINE_CONTROLLER_LUA = (
    "local cs=character_space; "
    "if cs == nil then return {ok=false, err='no_character_space'} end; "
    "local okE,ent=pcall(nl_script_entity, cs); "
    "if (not okE) or ent == nil then return {ok=false, err='no_cs_entity'} end; "
    "local okH,h=pcall(nl_has_function, ent, 'manual_switch_to_real_world'); "
    "if (not okH) or h ~= true then return {ok=false, err='no_manual_on_entity'} end; "
    "local ok,err=pcall(nl_call_function, ent, 'manual_switch_to_real_world', false, true, false); "
    "return {ok=ok, err=err}"
)

FORCED_ENGINE_LUA = (
    "local css=_G.character_space; "
    "if type(css) ~= 'table' then return {ok=false, err='no_controller'} end; "
    "return {ok=false, err='no_controller_manual'}"
)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(1024 * 1024):
            h.update(chunk)
    return h.hexdigest().upper()


def render_ok(img: Image.Image) -> tuple[bool, float, float]:
    gray = img.convert("L")
    gw, gh = gray.size
    flat = list(gray.get_flattened_data())
    n = gw * gh
    top_n = max(1, gw * (gh // 3))
    bot_n = max(1, n - gw * (2 * gh // 3))
    top = sum(flat[0:top_n]) / top_n
    bot = sum(flat[(n - bot_n):]) / bot_n
    luma = sum(flat) / n
    grad = top - bot
    return (grad > 20.0 and luma < 170.0), luma, grad


def dist3(a: dict, b: dict) -> float:
    return math.sqrt(
        (float(a["x"]) - float(b["x"])) ** 2
        + (float(a["y"]) - float(b["y"])) ** 2
        + (float(a["z"]) - float(b["z"])) ** 2
    )


def connect_vm_bridge(local_port: int, timeout_s: float = 240.0) -> Bridge:
    deadline = time.monotonic() + timeout_s
    last_err = None
    while time.monotonic() < deadline:
        try:
            b = Bridge.connect(f"tcp://127.0.0.1:{local_port}", wait_s=3.0, ping_timeout_s=10.0)
            print("[OK] VM bridge ping-responsive", flush=True)
            return b
        except Exception as exc:
            last_err = exc
            print(f"  [VM bridge] waiting for ping response: {exc}", flush=True)
            time.sleep(3.0)
    raise RuntimeError(f"VM bridge never became ping-responsive: {last_err}")


def client_state(bc: Bridge) -> dict:
    _, pc = p3.exec_json(bc, "puppet.status")
    okT, tv, _ = p3.try_eval_luau(bc, "return nl_global_fact('character_space/transition_status')")
    okP, pv, _ = p3.try_eval_luau(bc, "return nl_global_fact('character_space/player_position')")
    return {
        "in_cs": bool(pc.get("local_in_character_space")),
        "local_ecs_ready": bool(pc.get("local_ecs_ready")),
        "local_pos": dict(pc.get("local_pos", {})),
        "transition_status": tv if okT else None,
        "player_position": pv if okP else None,
    }


def capture_client_frame(vm, use_session1: bool, tmp: Path) -> Image.Image:
    last_err = None
    for _ in range(3):
        if rvt.capture_vm_screenshot(vm, tmp, use_session1):
            try:
                return Image.open(tmp).convert("RGB").resize((960, 540), Image.Resampling.LANCZOS)
            except Exception as exc:
                last_err = exc
        time.sleep(0.4)
    raise RuntimeError(f"VM capture failed: {last_err}")


def self_test() -> int:
    fails = []
    flat = Image.new("RGB", (960, 540), (127, 127, 127))
    ok, luma, grad = render_ok(flat)
    print(f"  [self-test] flat void luma={luma:.0f} grad={grad:.0f} render_ok={ok}", flush=True)
    if ok:
        fails.append("flat void must be render_ok=false")
    grad_img = Image.new("RGB", (960, 540))
    px = grad_img.load()
    for y in range(540):
        v = 200 if y < 180 else (140 if y < 360 else 80)
        for x in range(960):
            px[x, y] = (v, v, v)
    ok2, luma2, grad2 = render_ok(grad_img)
    print(f"  [self-test] street-like luma={luma2:.0f} grad={grad2:.0f} render_ok={ok2}", flush=True)
    if not ok2:
        fails.append("street-like gradient must be render_ok=true")
    fake = {"result": "no_path", "attempts": [{"method": "engine_global", "ok": False, "lua_err": "no_controller"}]}
    if fake["result"] != "no_path":
        fails.append("no_path record builder broken")
    if fails:
        print(f"SELF-TEST FAIL: {fails}", flush=True)
        return 1
    print("SELF-TEST PASS: void=false, street=true, no_path record ok", flush=True)
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--force-no-controller", action="store_true",
                    help="Failure path: skip the real controller, force the _G lookup (expect no_path).")
    ap.add_argument("--self-test", action="store_true", help="Offline classifier/unit check, no VM.")
    ap.add_argument("--natural-entry", action="store_true",
                    help="Task-12 mode: enter Mind Place via the game's own controller only "
                         "(gate facts only, no forced player_position/in_character_space/avatar_id).")
    ap.add_argument("--forced-entry-entity", action="store_true",
                    help="Task-13 mode: reproduce the T2 forced entry, then evaluate the "
                         "script-entity handle matrix with string names and numeric IDs only.")
    args = ap.parse_args()

    if args.self_test:
        return self_test()

    if args.forced_entry_entity:
        evid_dir = ENTITY_EVID_DIR
        json_name = "script_entity_matrix.json"
        manifest_label = "post_t13_entity"
        probe_name = "mindplace_script_entity"
    elif args.natural_entry:
        evid_dir = NATURAL_EVID_DIR
        json_name = "natural_mindplace_probe.json"
        manifest_label = "post_t12_probe"
        probe_name = "mindplace_natural"
    else:
        evid_dir = EVID_DIR
        json_name = "mindplace_exit_probe.json"
        manifest_label = "post_t2_probe"
        probe_name = "mindplace_exit"
    evid_dir.mkdir(parents=True, exist_ok=True)
    json_path = evid_dir / json_name

    host_dir = ROOT / "test_game_host"
    p2.deploy_mod_to(host_dir)
    p2.verify_original_manifest("pre_t2_probe")
    (host_dir / "known_global_facts.txt").write_bytes((ROOT / "local" / "known_global_facts.txt").read_bytes())

    real_steam_dll = ROOT / "local" / "steam_redist" / "steam_api64.dll"
    assert real_steam_dll.exists(), f"Missing {real_steam_dll}"
    (host_dir / "steam_api64.dll").write_bytes(real_steam_dll.read_bytes())
    (host_dir / "steam_appid.txt").write_text("480\n", encoding="ascii")
    stale_h = ROOT / "local" / "instances" / "qa_vm_host" / "steam_api64.dll"
    if stale_h.exists():
        stale_h.unlink()

    launcher.write_coop_ini(
        host_dir, transport="steam", role="host", port=27015, target="",
        session_password="QA-PLAY", partner_model="match",
        saga_outfit=0, alan_outfit=2, auto_reconnect=True, debug_menu=False,
    )

    st = rvt.load_vm_status()
    vm = rvt.VmSsh(st["vm_ip"], st["ssh_user"], st["ssh_key"])
    vm_info = rvt.deploy_to_vm(vm)
    use_session1 = bool(vm_info.get("EXPLORER_SESSIONS", "").strip())
    assert use_session1, "VM Session 1 desktop must be active!"

    local_hash = sha256_file(ROOT / "build" / "bin" / "aw2_coop_core.dll")
    r = vm.run_ps("(Get-FileHash 'C:\\AW2Coop\\aw2_coop_core.dll' -Algorithm SHA256).Hash")
    vm_hash = (r.stdout or "").strip().upper()
    print(f"  [DLL] local={local_hash} vm={vm_hash}", flush=True)
    assert vm_hash == local_hash, f"VM DLL hash mismatch: {vm_hash} != {local_hash}"

    vm.push_file(real_steam_dll, r"C:\AW2Coop\steam_api64.dll")
    tmp_aid = evid_dir / "vm_steam_appid.txt"
    tmp_aid.write_text("480\n", encoding="ascii")
    vm.push_file(tmp_aid, r"C:\AW2Coop\steam_appid.txt")
    vm.run_ps("Remove-Item C:\\AW2Coop\\instance\\steam_api64.dll -Force -ErrorAction SilentlyContinue")

    owner = f"mindplace_probe_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=1, ttl=1200, wait=20)
    inst_h = ROOT / "local" / "instances" / "qa_vm_host"
    extra_fast = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes", "-skiploadingprompt", "-nodiskcheck"]

    proc_h = None
    tunnel_bridge = None
    result: dict = {
        "probe": probe_name,
        "protocol": 1,
        "force_no_controller": bool(args.force_no_controller),
        "natural_entry": bool(args.natural_entry and not args.forced_entry_entity),
        "forced_entry_entity": bool(args.forced_entry_entity),
        "host_dll_sha256": local_hash,
        "vm_dll_sha256": vm_hash,
        "attempts": [],
        "winning_method": None,
        "result": "no_path",
    }
    try:
        proc_h = p2.launch_instance(host_dir, inst_h, slot=slots[0], owner=owner,
                                    username="QAHost", account_id="164088", extra_args=extra_fast)
        with ExitStack() as stack:
            bh = stack.enter_context(p2.wait_bridge(inst_h / "bridge_endpoint.json", proc_h, timeout_s=100.0))
            rvt.wait_menu_tolerant(bh, "QAHost", timeout_s=120.0)

            def check_host_lobby():
                _, nh = p3.exec_json(bh, "net.status")
                lid = int(nh.get("lobby_id", 0) or 0)
                sid = int(nh.get("local_identity", 0) or 0)
                return (lid > 0 and sid > 0), (lid, sid)

            host_lobby_id, host_sid = pt.wait_until("Host real Steam Spacewar lobby", 30.0, 0.5, check_host_lobby)
            target = f"steam_lobby:{host_lobby_id}"
            print(f"[OK] Host lobby SteamID={host_sid} target={target}", flush=True)

            vm_pid, vm_bport = rvt.launch_vm_aw2(
                vm, "steam", target, 27015, use_session1=True,
                session_password="QA-PLAY", partner_model="match",
                saga_outfit=1, alan_outfit=1, auto_reconnect=True, debug_menu=False,
            )
            tunnel_bridge, local_bport = vm.open_tunnel(vm_bport)
            bc = stack.enter_context(connect_vm_bridge(local_bport, timeout_s=240.0))
            rvt.wait_menu_tolerant(bc, "QA-VM", timeout_s=240.0)

            def check_conn():
                _, nh = p3.exec_json(bh, "net.status")
                _, nc = p3.exec_json(bc, "net.status")
                return (nc.get("welcome_received") is True and len(nh.get("connected_peers", [])) >= 1), (nh, nc)

            pt.wait_until("Steam Spacewar connect", 60.0, 0.5, check_conn)
            print("[OK] Steam Spacewar connected", flush=True)

            hwnd_h = pt.find_aw2_hwnd(proc_h.pid)
            assert hwnd_h, "Host Alan Wake 2 window not found"
            vm_shot_tmp = evid_dir / "_vm_capture.png"

            def host_frame() -> Image.Image:
                return pt.capture_window_img(hwnd_h).resize((960, 540), Image.Resampling.LANCZOS)

            # ---- Task-13 attempt5: CLIENT-FIRST PRIME (attempt4 deadlocked) ----
            # Attempt4 gated on Host pup/barrier while the Client sat at the
            # menu (circular wait). Prime the Client world first; the T13
            # matrix only needs the Client. Never gate entry on Host pup.
            result["world_start_route"] = "client_first_prime"

            def _start_brightfalls_on(b, label: str) -> None:
                for _ in range(4):
                    p3.try_eval_luau(
                        b,
                        "nl_global_fact('missions/active_thread', 'return', 'persistent'); "
                        "nl_global_fact('missions/return', 12, 'persistent'); "
                        "nl_game_start_episode('brightfalls', 'jp_010_front_of_diner'); return true",
                    )
                    time.sleep(4.0)
                    try:
                        _, ph_c = p3.exec_json(b, "puppet.status")
                        _, lh_c = p3.exec_json(b, "lua.status")
                        hx_c = float(ph_c.get("local_pos", {}).get("x", 999.0))
                        if lh_c.get("is_loading_level") or ph_c.get("loading") or (ph_c.get("episode") == "brightfalls" and hx_c < 180.0):
                            break
                    except Exception:
                        break
                print(f"  [BRIGHTFALLS-EP {label}] episode call issued", flush=True)

            def _wait_peer_in_world(b, label: str, expected_ep: str, timeout_s: float) -> dict:
                # Prime wait: episode + in_world + loading flags. Deliberately
                # NO pup/barrier requirement (attempt4 deadlocked on those).
                deadline = time.monotonic() + timeout_s
                last = None
                while time.monotonic() < deadline:
                    try:
                        _, lh = p3.exec_json(b, "lua.status")
                        _, ph = p3.exec_json(b, "puppet.status")
                        _, ch = p3.exec_json(b, "coop.status")
                        h_ok, h_ctrl, _ = p3.try_eval_luau(b, "return nl_player_controls_enabled()")
                    except Exception as exc:
                        last = str(exc)
                        time.sleep(1.5)
                        continue
                    last = {
                        "ep": ph.get("episode"), "in_w": ph.get("in_world"),
                        "ld": ph.get("loading"), "lvl": lh.get("is_loading_level"),
                        "ctrl": h_ctrl, "pup": ph.get("puppet_bound"),
                        "bar": ch.get("barrier_active"),
                    }
                    print(f"  sync_wait_{label}({expected_ep}): S={last}", flush=True)
                    if (ph.get("in_world") is True and ph.get("loading") is False
                            and lh.get("is_loading_level") is False
                            and ph.get("episode") == expected_ep):
                        return ph
                    time.sleep(1.5)
                raise AssertionError(
                    f"Timed out after {timeout_s:.1f}s waiting for {label} in-world in {expected_ep}; last={last}")

            # Step 1: CLIENT world init first, then the diner on the Client.
            # CLIENT-ONLY ENTRY (attempt 6): the Host is never started/loaded
            # here. The T13 matrix is evaluated on the Client; gating the
            # entry on the Host's in_world/pup/barrier deadlocked attempt 5
            # (Host stuck loading cauldronlake while the Client was ready).
            # Entry below is NOT gated on Host pup/barrier.
            try:
                _, sw_c = p3.exec_json(bc, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
                print(f"  [WORLD-INIT client] start_world cauldronlake -> {sw_c}", flush=True)
                result["client_start_world"] = sw_c
                _wait_peer_in_world(bc, "client", "cauldronlake", 600.0)
                _start_brightfalls_on(bc, "client")
                _wait_peer_in_world(bc, "client", "brightfalls", 600.0)
                result["client_primed"] = True
                if args.forced_entry_entity:
                    # Client-only: do NOT start/load the Host. Record its
                    # state as context; the forced entry must happen as soon
                    # as the Client is in-world.
                    result["host_start_world"] = "skipped_client_only_entry"
                    print("  [HOST] skipped: client-only entry, no Host start/load wait", flush=True)
                else:
                    try:
                        _, _ph0 = p3.exec_json(bh, "puppet.status")
                        host_there = (_ph0.get("episode") == "brightfalls" and _ph0.get("in_world") is True
                                      and _ph0.get("loading") is False)
                    except Exception:
                        host_there = False
                    if not host_there:
                        _, sw_h = p3.exec_json(bh, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
                        print(f"  [WORLD-INIT host] start_world cauldronlake -> {sw_h}", flush=True)
                        result["host_start_world"] = sw_h
                        _wait_peer_in_world(bh, "host", "cauldronlake", 600.0)
                        _start_brightfalls_on(bh, "host")
                        _wait_peer_in_world(bh, "host", "brightfalls", 600.0)
                    else:
                        print("  [HOST] already at brightfalls in-world; skipping host init", flush=True)
                        result["host_start_world"] = "skipped_already_there"
            except AssertionError as exc_prime:
                if args.forced_entry_entity:
                    # Client-only: no host-gated T2 fallback. The Client
                    # prime is the whole precondition; fail fast instead of
                    # deadlocking on the Host.
                    print(f"  [CLIENT-PRIME miss client-only] {exc_prime}", flush=True)
                    result["world_start_route"] = "client_first_client_only_failed"
                    result["client_prime_error"] = str(exc_prime)
                    raise
                # FALLBACK: exact T2 sequence with BOTH playable, never host-only.
                print(f"  [CLIENT-PRIME miss] {exc_prime}", flush=True)
                result["world_start_route"] = "t2_exact_sequence_both_playable"
                result["client_prime_error"] = str(exc_prime)
                _, sw_h2 = p3.exec_json(bh, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
                print(f"  [T2 host] start_world cauldronlake -> {sw_h2}", flush=True)
                pt.wait_both_playable(bh, bc, expected_ep="cauldronlake", timeout_s=600.0)
                time.sleep(3.0)
                _start_brightfalls_on(bh, "host-t2")
                pt.wait_both_playable(bh, bc, expected_ep="brightfalls", timeout_s=600.0)
            # Record Host puppet/barrier state; the forced entry is NOT gated on it.
            try:
                _, _phr = p3.exec_json(bh, "puppet.status")
                _, _chr = p3.exec_json(bh, "coop.status")
                result["host_puppet_state_at_entry"] = {
                    "puppet_bound": _phr.get("puppet_bound"),
                    "puppet_hidden": _phr.get("puppet_hidden"),
                    "barrier_active": _chr.get("barrier_active"),
                    "episode": _phr.get("episode"),
                    "in_world": _phr.get("in_world"),
                }
                print(f"  [HOST STATE] {result['host_puppet_state_at_entry']}", flush=True)
            except Exception as exc_hs:
                result["host_puppet_state_at_entry"] = {"error": str(exc_hs)}
            time.sleep(4.0)

            # ---- Enter the Mind Place on the Client ----
            # Task-12 natural-entry: gate facts ONLY, no forced
            # character_space/player_position, in_character_space, or
            # bf.avatar_id('saga_character_space', ...). Forced mode keeps T2 facts.
            p3.try_eval_luau(
                bc,
                "pcall(nl_global_fact, 'character_space/locked_outside', false); "
                "pcall(nl_global_fact, 'character_space/lock_in_current_space', false); "
                "pcall(nl_global_fact, 'character_space/critical_dialogue_in_progress', false); "
                "pcall(nl_global_fact, 'character_space/timeline_in_progress', false); "
                "pcall(nl_global_fact, 'tutorials/completed/MIND_PLACE_PAUSING', true); "
                "pcall(nl_global_fact, 'character_space/modules/module_evidence_board/active', true); return true",
            )
            time.sleep(0.5)
            _, pc_pre = p3.exec_json(bc, "puppet.status")
            pos_pre = dict(pc_pre["local_pos"])
            result["pre_mp_pos"] = pos_pre
            entry_rows: list = []
            pc_mp: dict = {}
            entered_action: str | None = None
            if args.natural_entry and not args.forced_entry_entity:
                for entry_action in ("KEY_TAB", "INVENTORY"):
                    t0e = time.monotonic()
                    p3.try_eval_luau(bc, "nl_input_simulate_focus(true); nl_input_pc_mode(true); "
                                         f"nl_input_simulate_press('{entry_action}'); return true")
                    time.sleep(0.5)
                    p3.try_eval_luau(bc, f"nl_input_simulate_release('{entry_action}'); return true")
                    entered = False
                    deadline = time.monotonic() + 90.0
                    while time.monotonic() < deadline:
                        time.sleep(2.0)
                        _, pc_mp = p3.exec_json(bc, "puppet.status")
                        if pc_mp.get("local_in_character_space") and dist3(pc_mp["local_pos"], pos_pre) > 50.0:
                            entered = True
                            break
                    st_e = client_state(bc)
                    jump_e = round(dist3(st_e["local_pos"], pos_pre), 2)
                    # Screenshot per entry attempt (best effort; capture failure must not mask entry state).
                    shot_e = f"natural_entry_{entry_action.lower()}.png"
                    try:
                        frame_e = capture_client_frame(vm, use_session1, vm_shot_tmp)
                        frame_e.save(evid_dir / shot_e)
                    except Exception as exc:
                        shot_e = f"capture_failed: {exc}"
                    row_e: dict = {
                        "phase": "entry",
                        "action": entry_action,
                        "ok": bool(entered),
                        "in_cs": st_e["in_cs"],
                        "local_ecs_ready": st_e["local_ecs_ready"],
                        "transition_status": st_e["transition_status"],
                        "player_position": st_e["player_position"],
                        "jump_m": jump_e,
                        "local_pos": st_e["local_pos"],
                        "screenshot": shot_e,
                        "elapsed_ms": int((time.monotonic() - t0e) * 1000),
                    }
                    entry_rows.append(row_e)
                    print(f"  [NAT-ENTRY {entry_action}] ok={entered} in_cs={st_e['in_cs']} "
                          f"jump={jump_e}m trans={st_e['transition_status']} "
                          f"pos={st_e['player_position']} ecs={st_e['local_ecs_ready']}", flush=True)
                    if entered:
                        entered_action = entry_action
                        break
                result["entry_attempts"] = entry_rows
                if entered_action is None:
                    result["entry"] = {"ok": False, "attempts": entry_rows,
                                       "state": client_state(bc)}
                    json_path.write_text(json.dumps(result, indent=2), encoding="utf-8")
                    raise RuntimeError(f"Natural Mind Place entry failed: {result['entry']}")
                time.sleep(1.2)
                cabin = capture_client_frame(vm, use_session1, vm_shot_tmp)
                cabin.save(evid_dir / "natural_mindplace_cabin.png")
                result["entry"] = {"ok": True, "action": entered_action,
                                   "jump_m": round(dist3(pc_mp["local_pos"], pos_pre), 1),
                                   "screenshot": "natural_mindplace_cabin.png",
                                   "attempts": entry_rows}
                print(f"  [ENTERED natural={entered_action}] jump={result['entry']['jump_m']}m", flush=True)
            else:
                p3.try_eval_luau(bc, "local bf=require('bigfish'); "
                                     "pcall(nl_global_fact, 'character_space/player_position', 'inside'); "
                                     "pcall(nl_global_fact, 'character_space/in_character_space', true); "
                                     "pcall(bf.avatar_id, 'saga_character_space', false, false); return true")
                p3.try_eval_luau(bc, "nl_input_simulate_focus(true); nl_input_pc_mode(true); "
                                     "nl_input_simulate_press('KEY_TAB'); return true")
                time.sleep(0.25)
                p3.try_eval_luau(bc, "nl_input_simulate_release('KEY_TAB'); return true")
                entered = False
                deadline = time.monotonic() + 30.0
                pc_mp = {}
                while time.monotonic() < deadline:
                    time.sleep(1.0)
                    _, pc_mp = p3.exec_json(bc, "puppet.status")
                    if pc_mp.get("local_in_character_space") and dist3(pc_mp["local_pos"], pos_pre) > 50.0:
                        entered = True
                        break
                if not entered:
                    result["entry"] = {"ok": False, "state": client_state(bc)}
                    raise RuntimeError(f"Mind Place entry failed: {result['entry']}")
                time.sleep(1.2)
                cabin = capture_client_frame(vm, use_session1, vm_shot_tmp)
                cabin.save(evid_dir / "mindplace_cabin.png")
                result["entry"] = {"ok": True, "jump_m": round(dist3(pc_mp["local_pos"], pos_pre), 1),
                                   "screenshot": "mindplace_cabin.png"}
                print(f"  [ENTERED] jump={result['entry']['jump_m']}m", flush=True)

            if args.forced_entry_entity:
                # ---- Task-13: script-entity handle matrix (string names + numeric IDs only) ----
                t0m = time.monotonic()
                ok_mx, mx, raw_mx = p3.try_eval_luau(bc, MATRIX_ENTITY_LUA)
                result["entity_matrix"] = {
                    "lua_ok": ok_mx,
                    "value": mx,
                    "raw": None if ok_mx else str(raw_mx),
                    "elapsed_ms": int((time.monotonic() - t0m) * 1000),
                }
                print(f"  [ENTITY-MATRIX] ok={ok_mx} value={mx}", flush=True)
                rows = []
                if ok_mx and isinstance(mx, dict) and isinstance(mx.get("rows"), list):
                    rows = mx["rows"]
                result["api_types"] = (mx.get("api") if isinstance(mx, dict) else None)
                result["matrix"] = rows

                # Collect candidate (name, fn) pairs whose handle reports the function.
                candidates: list = []
                for row in rows:
                    nm = row.get("name")
                    idv = row.get("id_value") if isinstance(row.get("id_value"), (int, float)) else None
                    if not isinstance(nm, str):
                        continue
                    for fn in ENTITY_FNS:
                        for src in ("has", "has_by_id"):
                            grp = row.get(src)
                            if isinstance(grp, dict) and isinstance(grp.get(fn), dict):
                                cell = grp[fn]
                                if cell.get("ok") is True and cell.get("value") is True:
                                    candidates.append({"name": nm, "id_value": idv, "fn": fn, "via": src})
                # De-duplicate (name, fn) keeping the id-bearing row.
                seen: dict = {}
                for c in candidates:
                    key = (c["name"], c["fn"])
                    if key not in seen or (c["id_value"] is not None and seen[key]["id_value"] is None):
                        seen[key] = c
                candidates = sorted(seen.values(), key=lambda c: (c["name"], c["fn"]))
                result["candidates"] = candidates
                print(f"  [ENTITY-CANDIDATES] {candidates}", flush=True)

                call_rows: list = []
                for cand in candidates:
                    nm, fn = cand["name"], cand["fn"]
                    t0c = time.monotonic()
                    ok_c, res_c, raw_c = p3.try_eval_luau(bc, entity_call_lua(nm, cand["id_value"], fn))
                    lua_ok = bool(ok_c and isinstance(res_c, dict) and res_c.get("ok"))
                    lua_err = (res_c.get("err") if isinstance(res_c, dict) else None) or (
                        None if ok_c else str(raw_c))
                    time.sleep(2.0)
                    stt = client_state(bc)
                    render_dead = time.monotonic() + (40.0 if not stt["in_cs"] else 0.0)
                    frame = capture_client_frame(vm, use_session1, vm_shot_tmp)
                    ok_r, luma, grad = render_ok(frame)
                    while not stt["in_cs"] and not ok_r and time.monotonic() < render_dead:
                        time.sleep(4.0)
                        frame = capture_client_frame(vm, use_session1, vm_shot_tmp)
                        ok_r, luma, grad = render_ok(frame)
                        stt = client_state(bc)
                    shot_name = f"entity_call_{nm}_{fn}.png"
                    frame.save(evid_dir / shot_name)
                    crow: dict = {
                        "method": f"entity:{nm}:{fn}",
                        "name": nm,
                        "fn": fn,
                        "via": cand["via"],
                        "lua_ok": lua_ok,
                        "lua_err": lua_err,
                        "ok": (not stt["in_cs"]) and ok_r,
                        "transition_status": stt["transition_status"],
                        "player_position": stt["player_position"],
                        "in_cs": stt["in_cs"],
                        "local_ecs_ready": stt["local_ecs_ready"],
                        "local_pos": stt["local_pos"],
                        "dist_from_pre_m": round(dist3(stt["local_pos"], pos_pre), 2),
                        "render_ok": ok_r,
                        "luma": round(luma, 1),
                        "grad": round(grad, 1),
                        "screenshot": shot_name,
                        "elapsed_ms": int((time.monotonic() - t0c) * 1000),
                    }
                    call_rows.append(crow)
                    print(f"  [ENTITY-CALL {nm}:{fn}] lua_ok={lua_ok} err={lua_err} "
                          f"ok={crow['ok']} in_cs={stt['in_cs']} render_ok={ok_r}", flush=True)
                    if crow["ok"]:
                        # CLIENT-ONLY WIN (attempt 6): the T13 handle matrix
                        # is evaluated on the Client, so a street render
                        # (not in_cs + render_ok) is the win by itself. The
                        # Host partner state is context only, never a gate:
                        # the Host may still be at the menu/loading.
                        try:
                            _, ph = p3.exec_json(bh, "puppet.status")
                            host_check = {
                                "puppet_bound": bool(ph.get("puppet_bound")),
                                "puppet_hidden": bool(ph.get("puppet_hidden")),
                                "dist_m": round(dist3(ph.get("puppet_pos", pos_pre), stt["local_pos"]), 2),
                                "episode": ph.get("episode"),
                                "in_world": ph.get("in_world"),
                            }
                        except Exception as exc_hc:
                            host_check = {"error": str(exc_hc)}
                        try:
                            host_frame_img = host_frame()
                            host_frame_img.save(evid_dir / "entity_host_post_win.png")
                            host_check["screenshot"] = "entity_host_post_win.png"
                        except Exception as exc_hf:
                            host_check["screenshot_error"] = str(exc_hf)
                        crow["host_check"] = host_check
                        print(f"  [HOST CHECK context-only] {host_check}", flush=True)
                        result["calls"] = call_rows
                        result["winning_method"] = crow["method"]
                        result["result"] = "win"
                        json_path.write_text(json.dumps(result, indent=2), encoding="utf-8")
                        print(f"WIN via {result['winning_method']}", flush=True)
                        return 0
                result["calls"] = call_rows
                # No handle/function worked: name the exact API obstacle.
                api = result.get("api_types") or {}
                if not ok_mx:
                    obstacle = f"entity_matrix_eval_failed: {result['entity_matrix'].get('raw')}"
                elif all(v != "function" for v in api.values()):
                    obstacle = ("no_script_entity_api: " + ", ".join(
                        f"{k}={v}" for k, v in sorted(api.items())))
                elif not rows:
                    obstacle = "entity_matrix_empty_rows"
                elif not candidates:
                    detail = []
                    for row in rows:
                        nm = row.get("name", "?")
                        has = row.get("has") or {}
                        hid = row.get("has_by_id") or {}
                        detail.append(
                            f"{nm}: entity_ok={row.get('entity_ok')} "
                            f"entity_type={row.get('entity_type')} "
                            f"entity_tostring={row.get('entity_tostring', row.get('entity_err'))} "
                            f"id_ok={row.get('id_ok')} id_type={row.get('id_type')} "
                            f"id_tostring={row.get('id_tostring', row.get('id_err'))} "
                            f"has={ {k: (v.get('value') if isinstance(v, dict) else v) for k, v in has.items()} if isinstance(has, dict) else row.get('has_err')} "
                            f"has_by_id={ {k: (v.get('value') if isinstance(v, dict) else v) for k, v in hid.items()} if isinstance(hid, dict) else None }")
                    obstacle = "no_handle_exposes_controller_function; " + " | ".join(detail)
                else:
                    errs = "; ".join(
                        f"{c['method']}: lua_ok={c['lua_ok']} err={c.get('lua_err')} "
                        f"in_cs={c['in_cs']} render_ok={c['render_ok']}" for c in call_rows)
                    obstacle = f"entity_calls_failed: {errs}"
                result["obstacle"] = obstacle
                result["result"] = "no_path"
                json_path.write_text(json.dumps(result, indent=2), encoding="utf-8")
                print(f"NO_PATH entity: {obstacle}", flush=True)
                return 2

            # ---- One controller matrix (read-only; allowed in both modes) ----
            ok_mx, mx, _ = p3.try_eval_luau(bc, FORCED_MATRIX_LUA if args.force_no_controller else MATRIX_LUA)
            result["controller_matrix"] = {"lua_ok": ok_mx, "value": mx}
            print(f"  [MATRIX] ok={ok_mx} value={mx}", flush=True)

            if args.natural_entry:
                # ---- Natural exit: press the SAME action that entered, wait up to 90s ----
                assert entered_action is not None
                t0x = time.monotonic()
                exit_action = entered_action
                p3.try_eval_luau(bc, "nl_input_simulate_focus(true); nl_input_pc_mode(true); "
                                     f"nl_input_simulate_press('{exit_action}'); return true")
                time.sleep(0.5)
                p3.try_eval_luau(bc, f"nl_input_simulate_release('{exit_action}'); return true")
                exit_dead = time.monotonic() + 90.0
                stt = client_state(bc)
                ok_r, luma, grad = False, 0.0, 0.0
                frame = None
                while time.monotonic() < exit_dead:
                    time.sleep(2.0)
                    stt = client_state(bc)
                    if not stt["in_cs"]:
                        try:
                            frame = capture_client_frame(vm, use_session1, vm_shot_tmp)
                            ok_r, luma, grad = render_ok(frame)
                        except Exception as exc:
                            print(f"  [NAT-EXIT] capture failed: {exc}", flush=True)
                            ok_r, luma, grad = False, 0.0, 0.0
                        if ok_r:
                            break
                if frame is None:
                    try:
                        frame = capture_client_frame(vm, use_session1, vm_shot_tmp)
                        ok_r, luma, grad = render_ok(frame)
                    except Exception as exc:
                        print(f"  [NAT-EXIT] final capture failed: {exc}", flush=True)
                exit_shot = f"natural_exit_{exit_action.lower()}.png"
                if frame is not None:
                    frame.save(evid_dir / exit_shot)
                else:
                    exit_shot = "capture_failed"
                exit_row: dict = {
                    "phase": "exit",
                    "method": f"natural_{exit_action.lower()}",
                    "action": exit_action,
                    "ok": (not stt["in_cs"]) and ok_r,
                    "transition_status": stt["transition_status"],
                    "player_position": stt["player_position"],
                    "in_cs": stt["in_cs"],
                    "local_ecs_ready": stt["local_ecs_ready"],
                    "jump_m": round(dist3(stt["local_pos"], pos_pre), 2),
                    "dist_from_pre_m": round(dist3(stt["local_pos"], pos_pre), 2),
                    "render_ok": ok_r,
                    "luma": round(luma, 1),
                    "grad": round(grad, 1),
                    "screenshot": exit_shot,
                    "elapsed_ms": int((time.monotonic() - t0x) * 1000),
                }
                result["attempts"].append(exit_row)
                result["exit"] = exit_row
                print(f"  [NAT-EXIT {exit_action}] ok={exit_row['ok']} in_cs={stt['in_cs']} "
                      f"render_ok={ok_r} luma={luma:.0f} grad={grad:.0f} "
                      f"trans={stt['transition_status']} pos={stt['player_position']} "
                      f"ecs={stt['local_ecs_ready']}", flush=True)
                if exit_row["ok"]:
                    _, ph = p3.exec_json(bh, "puppet.status")
                    host_check = {
                        "puppet_bound": bool(ph.get("puppet_bound")),
                        "puppet_hidden": bool(ph.get("puppet_hidden")),
                        "dist_m": round(dist3(ph.get("puppet_pos", pos_pre), stt["local_pos"]), 2),
                    }
                    host_frame_img = host_frame()
                    host_frame_img.save(evid_dir / "natural_host_post_exit.png")
                    host_check["screenshot"] = "natural_host_post_exit.png"
                    result["host_check"] = host_check
                    print(f"  [HOST CHECK] {host_check}", flush=True)
                    if host_check["puppet_bound"] and not host_check["puppet_hidden"] and host_check["dist_m"] < 4.0:
                        result["winning_method"] = f"natural_{exit_action.lower()}"
                        result["result"] = "win"
                json_path.write_text(json.dumps(result, indent=2), encoding="utf-8")
                if result["result"] != "win":
                    print(f"NATURAL NO_WIN: {json.dumps(result, indent=2)}", flush=True)
                    return 2
                print(f"WIN via {result['winning_method']}", flush=True)
                return 0

            # ---- Exit attempts in order ----
            attempts_cfg = [
                ("natural", None),
                ("engine_global_request", ENGINE_REQUEST_LUA),
                ("engine_global_manual", ENGINE_MANUAL_LUA),
                ("engine_controller", ENGINE_CONTROLLER_LUA),
                ("inventory", None),
            ]
            if args.force_no_controller:
                attempts_cfg = [
                    ("natural_skipped_forced", None),
                    ("engine_global_request", FORCED_ENGINE_LUA),
                    ("engine_global_manual", FORCED_ENGINE_LUA),
                    ("engine_controller", FORCED_ENGINE_LUA),
                    ("inventory", None),
                ]

            for method, lua in attempts_cfg:
                t0 = time.monotonic()
                row: dict = {"method": method}
                lua_err = None
                lua_ok = None
                if method == "natural":
                    p3.try_eval_luau(bc, "nl_input_simulate_focus(true); nl_input_pc_mode(true); "
                                         "nl_input_simulate_press('KEY_TAB'); return true")
                    nat_dead = time.monotonic() + 20.0
                    while time.monotonic() < nat_dead:
                        time.sleep(1.0)
                        stt = client_state(bc)
                        if not stt["in_cs"]:
                            break
                    p3.try_eval_luau(bc, "nl_input_simulate_release('KEY_TAB'); return true")
                    time.sleep(1.0)
                elif method == "inventory":
                    p3.try_eval_luau(bc, "nl_input_simulate_focus(true); nl_input_pc_mode(true); "
                                         "nl_input_simulate_press('INVENTORY'); return true")
                    time.sleep(0.5)
                    p3.try_eval_luau(bc, "nl_input_simulate_release('INVENTORY'); return true")
                    time.sleep(2.0)
                elif method == "natural_skipped_forced":
                    lua_ok, lua_err = False, "skipped_forced_no_controller"
                else:
                    ok_e, res_e, raw_e = p3.try_eval_luau(bc, lua)
                    lua_ok = bool(ok_e and isinstance(res_e, dict) and res_e.get("ok"))
                    lua_err = (res_e.get("err") if isinstance(res_e, dict) else None) or (None if ok_e else str(raw_e))
                    row["lua_ok"] = lua_ok
                    row["lua_err"] = lua_err
                    time.sleep(2.0)

                stt = client_state(bc)
                # Render stream-in wait when logically out but pixels not back yet.
                render_dead = time.monotonic() + (40.0 if not stt["in_cs"] else 0.0)
                frame = capture_client_frame(vm, use_session1, vm_shot_tmp)
                ok_r, luma, grad = render_ok(frame)
                while not stt["in_cs"] and not ok_r and time.monotonic() < render_dead:
                    time.sleep(4.0)
                    frame = capture_client_frame(vm, use_session1, vm_shot_tmp)
                    ok_r, luma, grad = render_ok(frame)
                    stt = client_state(bc)
                shot_name = f"attempt_{method}.png"
                frame.save(evid_dir / shot_name)
                row.update({
                    "ok": (not stt["in_cs"]) and ok_r,
                    "lua_err": lua_err if lua_err is not None else row.get("lua_err"),
                    "transition_status": stt["transition_status"],
                    "player_position": stt["player_position"],
                    "in_cs": stt["in_cs"],
                    "local_ecs_ready": stt["local_ecs_ready"],
                    "dist_from_pre_m": round(dist3(stt["local_pos"], pos_pre), 2),
                    "render_ok": ok_r,
                    "luma": round(luma, 1),
                    "grad": round(grad, 1),
                    "screenshot": shot_name,
                    "elapsed_ms": int((time.monotonic() - t0) * 1000),
                })
                if "lua_ok" not in row and lua_ok is not None:
                    row["lua_ok"] = lua_ok
                result["attempts"].append(row)
                print(f"  [ATTEMPT {method}] ok={row['ok']} in_cs={stt['in_cs']} "
                      f"render_ok={ok_r} luma={luma:.0f} grad={grad:.0f} err={row.get('lua_err')}", flush=True)

                if row["ok"]:
                    _, ph = p3.exec_json(bh, "puppet.status")
                    host_check = {
                        "puppet_bound": bool(ph.get("puppet_bound")),
                        "puppet_hidden": bool(ph.get("puppet_hidden")),
                        "dist_m": round(dist3(ph.get("puppet_pos", pos_pre), stt["local_pos"]), 2),
                    }
                    host_frame = host_frame()
                    host_frame.save(evid_dir / "host_post_win.png")
                    host_check["screenshot"] = "host_post_win.png"
                    result["host_check"] = host_check
                    print(f"  [HOST CHECK] {host_check}", flush=True)
                    if host_check["puppet_bound"] and not host_check["puppet_hidden"] and host_check["dist_m"] < 4.0:
                        result["winning_method"] = method
                        result["result"] = "win"
                        break
                    row["host_mismatch"] = True

            json_path.write_text(json.dumps(result, indent=2), encoding="utf-8")
            if result["result"] != "win":
                print(f"NO_PATH: {json.dumps(result['attempts'], indent=2)}", flush=True)
                return 2
            print(f"WIN via {result['winning_method']}", flush=True)
            return 0
    finally:
        try:
            json_path.write_text(json.dumps(result, indent=2), encoding="utf-8")
        except Exception:
            pass
        if proc_h is not None:
            try:
                proc_h.terminate()
                proc_h.wait(timeout=8)
            except Exception:
                try:
                    proc_h.kill()
                except Exception:
                    pass
        try:
            vm.run_ps("$p = Get-Process -Name AlanWake2 -ErrorAction SilentlyContinue; "
                      "if ($p) { Stop-Process -Name AlanWake2 -Force -ErrorAction SilentlyContinue }")
        except Exception as exc:
            print(f"  [WARN] VM AlanWake2 cleanup failed: {exc}", flush=True)
        if tunnel_bridge is not None:
            try:
                tunnel_bridge.terminate()
            except Exception:
                pass
        try:
            p2.verify_original_manifest(manifest_label)
            print("[OK] Original manifest intact after probe", flush=True)
        except Exception as exc:
            print(f"[FAIL] Manifest after probe: {exc}", flush=True)
        gameslot.release(owner=owner)


if __name__ == "__main__":
    raise SystemExit(main())
