#!/usr/bin/env python3
"""Task-14 focused proof: forced Mind Place entry, then the C++ engine hook.

Flow (Host cloaked via p2.launch_instance, VM via rvt.launch_vm_aw2 Session 1):
  1. Both peers to Bright Falls diner (T2 both-playable route).
  2. Forced entry on the Client (facts + bf.avatar_id saga_character_space + TAB).
  3. One-shot `mindplace.clean_exit` bridge call (C++ TryMindPlaceCleanExit).
  4. Poll up to 60s for in_cs=false + render_ok (street gradient); record
     Client in_cs/local_ecs_ready + Host puppet bound/visible/dist<4m.
  5. JSON + PNG evidence under .omo/evidence/phase9/task-14-cpp-hook/.

No vmconnect, no Steam start, no commit. Cleans up processes, frees slots.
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

EVID_DIR = ROOT / ".omo" / "evidence" / "phase9" / "task-14-cpp-hook"
EVID_DIR.mkdir(parents=True, exist_ok=True)


def _net_counters(vm) -> dict:
    """Total bytes per adapter, so every run reports what it moved (internet and LAN)."""
    out: dict = {"host": {}, "vm": {}}
    try:
        ps = ("Get-NetAdapterStatistics | ForEach-Object { "
              "'{0}|{1}|{2}' -f $_.Name, $_.ReceivedBytes, $_.SentBytes }")
        r = p2.subprocess.run(["powershell", "-NoProfile", "-Command", ps],
                              capture_output=True, text=True, timeout=30)
        for line in (r.stdout or "").splitlines():
            parts = line.strip().split("|")
            if len(parts) == 3 and parts[1].isdigit():
                out["host"][parts[0]] = {"recv": int(parts[1]), "sent": int(parts[2])}
    except Exception as exc:
        out["host_error"] = str(exc)
    try:
        rv = vm.run_ps(ps)
        for line in (rv.stdout or "").splitlines():
            parts = line.strip().split("|")
            if len(parts) == 3 and parts[1].isdigit():
                out["vm"][parts[0]] = {"recv": int(parts[1]), "sent": int(parts[2])}
    except Exception as exc:
        out["vm_error"] = str(exc)
    return out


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
        "cs_exit_method": pc.get("cs_exit_method", ""),
        "cs_exit_result": pc.get("cs_exit_result", ""),
        "cs_exit_age_ms": pc.get("cs_exit_age_ms", 0),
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


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true", help="Offline classifier check, no VM.")
    ap.add_argument("--natural-diag", action="store_true",
                    help="Reach Bright Falls, log every gate the Mind Place toggle checks, press INVENTORY, log again. No forcing, no hook.")
    args = ap.parse_args()

    if args.self_test:
        flat = Image.new("RGB", (960, 540), (127, 127, 127))
        ok, _, _ = render_ok(flat)
        print(f"  [self-test] void render_ok={ok} (want False)", flush=True)
        return 0 if not ok else 1

    json_path = EVID_DIR / "task14_hook_proof.json"
    result: dict = {
        "probe": "mindplace_cpp_hook",
        "protocol_expected": 2,
        "attempts": [],
        "hook": None,
        "result": "no_path",
    }

    host_dir = ROOT / "test_game_host"
    p2.deploy_mod_to(host_dir)
    p2.verify_original_manifest("pre_t14_hook")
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
    result["net_start"] = _net_counters(vm)
    use_session1 = bool(vm_info.get("EXPLORER_SESSIONS", "").strip())
    assert use_session1, "VM Session 1 desktop must be active!"

    local_hash = sha256_file(ROOT / "build" / "bin" / "aw2_coop_core.dll")
    r = vm.run_ps("(Get-FileHash 'C:\\AW2Coop\\aw2_coop_core.dll' -Algorithm SHA256).Hash")
    vm_hash = (r.stdout or "").strip().upper()
    print(f"  [DLL] local={local_hash} vm={vm_hash}", flush=True)
    assert vm_hash == local_hash, f"VM DLL hash mismatch: {vm_hash} != {local_hash}"
    result["host_dll_sha256"] = local_hash
    result["vm_dll_sha256"] = vm_hash

    vm.push_file(real_steam_dll, r"C:\AW2Coop\steam_api64.dll")
    tmp_aid = EVID_DIR / "vm_steam_appid.txt"
    tmp_aid.write_text("480\n", encoding="ascii")
    vm.push_file(tmp_aid, r"C:\AW2Coop\steam_appid.txt")
    vm.run_ps("Remove-Item C:\\AW2Coop\\instance\\steam_api64.dll -Force -ErrorAction SilentlyContinue")

    owner = f"task14_hook_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=1, ttl=2400, wait=20)
    inst_h = ROOT / "local" / "instances" / "qa_vm_host"
    extra_fast = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes", "-skiploadingprompt", "-nodiskcheck"]

    proc_h = None
    tunnel_bridge = None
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
            rvt.wait_menu_tolerant(bc, "QA-VM", timeout_s=600.0)

            def check_conn():
                _, nh = p3.exec_json(bh, "net.status")
                _, nc = p3.exec_json(bc, "net.status")
                return (nc.get("welcome_received") is True and len(nh.get("connected_peers", [])) >= 1), (nh, nc)

            pt.wait_until("Steam Spacewar connect", 60.0, 0.5, check_conn)
            print("[OK] Steam Spacewar connected", flush=True)
            _, nh0 = p3.exec_json(bh, "net.status")
            _, nc0 = p3.exec_json(bc, "net.status")
            result["host_protocol_version"] = nh0.get("protocol_version")
            result["client_protocol_version"] = nc0.get("protocol_version")

            hwnd_h = pt.find_aw2_hwnd(proc_h.pid)
            assert hwnd_h, "Host Alan Wake 2 window not found"
            vm_shot_tmp = EVID_DIR / "_vm_capture.png"

            def host_frame() -> Image.Image:
                return pt.capture_window_img(hwnd_h).resize((960, 540), Image.Resampling.LANCZOS)

            # ---- Client-first route (T13): never gate the client on the host.
            # T2's both-playable wait deadlocks: each peer gates on the other's
            # in_world/puppet flags while both are still loading cauldronlake.
            def wait_one_in_world(b, label: str, expected_ep: str, timeout_s: float) -> dict:
                deadline = time.monotonic() + timeout_s
                last = None
                while time.monotonic() < deadline:
                    try:
                        _, lh = p3.exec_json(b, "lua.status")
                        _, ph = p3.exec_json(b, "puppet.status")
                    except Exception as exc:
                        last = str(exc)
                        time.sleep(1.5)
                        continue
                    last = {"ep": ph.get("episode"), "in_w": ph.get("in_world"),
                            "ld": ph.get("loading"), "lvl": lh.get("is_loading_level")}
                    print(f"  sync_wait_{label}({expected_ep}): {last}", flush=True)
                    if (ph.get("in_world") is True and ph.get("loading") is False
                            and lh.get("is_loading_level") is False
                            and ph.get("episode") == expected_ep):
                        return ph
                    time.sleep(1.5)
                raise AssertionError(f"{label} not in-world in {expected_ep} after {timeout_s:.0f}s; last={last}")

            def start_bf(b, label: str) -> None:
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

            # Client first: world, then the diner; the host follows after.
            _, sw_c = p3.exec_json(bc, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
            print(f"  [WORLD-INIT client] start_world cauldronlake", flush=True)
            wait_one_in_world(bc, "client", "cauldronlake", 600.0)
            start_bf(bc, "client")
            wait_one_in_world(bc, "client", "brightfalls", 600.0)
            print("[OK] Client in Bright Falls", flush=True)
            if args.natural_diag:
                gate_lua = (
                    "local out={facts={}}; "
                    "for _,f in ipairs({'ui/hud/inspect_unlocks/shortcut','tutorials/board/clues',"
                    "'tutorials/board/clues_started','tutorials/step',"
                    "'character_space/player_position','character_space/transition_status',"
                    "'character_space/in_character_space','character_space/locked_outside',"
                    "'character_space/lock_in_current_space','character_space/critical_dialogue_in_progress',"
                    "'character_space/timeline_in_progress'}) do "
                    "local ok,v=pcall(nl_global_fact,f); out.facts[f]= ok and tostring(v) or 'ERR' end; "
                    "local okc,vc=pcall(nl_player_controls_enabled); out.controls = okc and tostring(vc) or 'ERR'; "
                    "local okt,vt=pcall(nl_input_triggered,'INVENTORY'); out.triggered_inventory = okt and tostring(vt) or 'ERR'; "
                    "out.have_character_space = type(character_space); "
                    "out.have_request_transition = type(request_transition); "
                    "return out"
                )
                def dump_gates(label: str) -> dict:
                    ok, val, _gerr = p3.try_eval_luau(bc, gate_lua)
                    print(f"  [GATES {label}] ok={ok} value={json.dumps(val)[:1200]}", flush=True)
                    return {"ok": ok, "value": val}
                result["num_vms"] = None
                result["gates_before"] = dump_gates("before")
                # Use the game's own autotest module (ships loose in data/lualibs) so the
                # press goes through the same API the engine's own tests use.
                press_lua = (
                    "local ok, at = pcall(require, 'autotest'); "
                    "if not ok or type(at) ~= 'table' then return {ok=false, err=tostring(at)} end; "
                    "at.enable_pc_input_mode(); "
                    "at.input_press('KEY_TAB'); "
                    "nl_add_timed_event(0.25, function() at.input_release('KEY_TAB') end); "
                    "return {ok=true}"
                )
                ok_p, val_p, err_p = p3.try_eval_luau(bc, press_lua)
                print(f"  [AUTOTEST-PRESS] ok={ok_p} value={val_p} err={err_p}", flush=True)
                result["autotest_press"] = {"ok": ok_p, "value": val_p, "err": err_p}
                time.sleep(10.0)
                result["gates_after_inventory"] = dump_gates("after_inventory")
                _, pc_d = p3.exec_json(bc, "puppet.status")
                result["after"] = {"in_cs": pc_d.get("local_in_character_space"),
                                   "episode": pc_d.get("episode"),
                                   "pos": pc_d.get("local_pos")}
                json_path.write_text(json.dumps(result, indent=2), encoding="utf-8")
                print("[NAT-DIAG] written", flush=True)
                return 0

            # Host stays at the menu during the client's episode load: the 8 GB VM
            # has no headroom for a second streaming world (the guest game exited
            # during the brightfalls load when the host was streaming too).

            # ---- Forced entry on the Client (T2 facts + avatar + TAB) ----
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
            result["pre_hook_pos"] = pos_pre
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
            pc_mp: dict = {}
            while time.monotonic() < deadline:
                time.sleep(1.0)
                _, pc_mp = p3.exec_json(bc, "puppet.status")
                if pc_mp.get("local_in_character_space") and dist3(pc_mp["local_pos"], pos_pre) > 50.0:
                    entered = True
                    break
            if not entered:
                result["entry"] = {"ok": False, "state": client_state(bc)}
                json_path.write_text(json.dumps(result, indent=2), encoding="utf-8")
                raise RuntimeError(f"Mind Place entry failed: {result['entry']}")
            time.sleep(1.2)
            cabin = capture_client_frame(vm, use_session1, vm_shot_tmp)
            cabin.save(EVID_DIR / "task14_cabin.png")
            result["entry"] = {"ok": True, "jump_m": round(dist3(pc_mp["local_pos"], pos_pre), 1),
                               "screenshot": "task14_cabin.png"}
            print(f"  [ENTERED] jump={result['entry']['jump_m']}m", flush=True)

            # ---- Controller surface scan (report-only) + the C++ hook ----
            scan_ok, scan_val = p3.exec_json(bc, "mindplace.scan_controllers")
            result["controller_scan"] = {"bridge_ok": scan_ok, "value": scan_val}
            print(f"  [SCAN] bridge_ok={scan_ok} "
                  f"value={json.dumps(scan_val)[:1500]}", flush=True)
            t0 = time.monotonic()
            hook_ok, hook_val = p3.exec_json(bc, "mindplace.clean_exit")
            hook_ms = int((time.monotonic() - t0) * 1000)
            result["hook"] = {"bridge_ok": hook_ok, "value": hook_val, "elapsed_ms": hook_ms}
            print(f"  [HOOK] bridge_ok={hook_ok} value={hook_val}", flush=True)

            # ---- Poll for the clean exit: in_cs=false + render_ok ----
            stt = client_state(bc)
            frame = capture_client_frame(vm, use_session1, vm_shot_tmp)
            ok_r, luma, grad = render_ok(frame)
            render_dead = time.monotonic() + 60.0
            while (stt["in_cs"] or not ok_r) and time.monotonic() < render_dead:
                time.sleep(4.0)
                frame = capture_client_frame(vm, use_session1, vm_shot_tmp)
                ok_r, luma, grad = render_ok(frame)
                stt = client_state(bc)
            frame.save(EVID_DIR / "task14_post_hook_client.png")
            hook_row: dict = {
                "method": (hook_val or {}).get("method", ""),
                "hook_ok": bool(hook_ok and (hook_val or {}).get("ok")),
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
                "screenshot": "task14_post_hook_client.png",
                "cs_exit_method": stt["cs_exit_method"],
                "cs_exit_result": (stt["cs_exit_result"] or "")[:300],
                "cs_exit_age_ms": stt["cs_exit_age_ms"],
                "elapsed_ms": hook_ms,
            }
            result["attempts"].append(hook_row)
            print(f"  [POST-HOOK] ok={hook_row['ok']} in_cs={stt['in_cs']} "
                  f"render_ok={ok_r} luma={luma:.0f} grad={grad:.0f} "
                  f"ecs={stt['local_ecs_ready']} dist={hook_row['dist_from_pre_m']}m", flush=True)
            result["hook"]["post_state"] = {k: hook_row[k] for k in (
                "in_cs", "local_ecs_ready", "transition_status", "player_position",
                "dist_from_pre_m", "render_ok", "cs_exit_method")}

            if hook_row["ok"]:
                # Phase B: bring the host in only after the client's render is good.
                try:
                    _, sw_h = p3.exec_json(bh, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
                    print("  [WORLD-INIT host] start_world cauldronlake (post-hook)", flush=True)
                    wait_one_in_world(bh, "host", "cauldronlake", 600.0)
                    start_bf(bh, "host")
                    wait_one_in_world(bh, "host", "brightfalls", 600.0)
                    print("[OK] Host in Bright Falls (post-hook)", flush=True)
                except Exception as exc:
                    print(f"  [WARN] host world start after hook failed: {exc}", flush=True)
                _, ph = p3.exec_json(bh, "puppet.status")
                host_check = {
                    "puppet_bound": bool(ph.get("puppet_bound")),
                    "puppet_hidden": bool(ph.get("puppet_hidden")),
                    "dist_m": round(dist3(ph.get("puppet_pos", pos_pre), stt["local_pos"]), 2),
                }
                hf = host_frame()
                hf.save(EVID_DIR / "task14_post_hook_host.png")
                host_check["screenshot"] = "task14_post_hook_host.png"
                result["host_check"] = host_check
                print(f"  [HOST CHECK] {host_check}", flush=True)
                if host_check["puppet_bound"] and not host_check["puppet_hidden"] and host_check["dist_m"] < 4.0:
                    result["result"] = "win"

            json_path.write_text(json.dumps(result, indent=2), encoding="utf-8")
            if result["result"] != "win":
                print(f"T14 NO_WIN: {json.dumps(result, indent=2)}", flush=True)
                return 2
            print(f"T14 WIN via {hook_row['method']}", flush=True)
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
            result["net_end"] = _net_counters(vm)
        except Exception:
            pass
        try:
            p2.verify_original_manifest("post_t14_hook")
            print("[OK] Original manifest intact after probe", flush=True)
        except Exception as exc:
            print(f"[FAIL] Manifest after probe: {exc}", flush=True)
        gameslot.release(owner=owner)


if __name__ == "__main__":
    raise SystemExit(main())
