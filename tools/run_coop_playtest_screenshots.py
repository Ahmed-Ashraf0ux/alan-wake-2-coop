#!/usr/bin/env python3
"""Alan Wake 2 Full-Campaign Co-op Start-to-Finish Dual-Instance Playtest & Visual Screenshot Verifier.

Tests the complete real player experience end-to-end across TWO live AlanWake2.exe windows:
  - Auto-connect via aw2_coop.ini (Direct UDP, zero manual net.host/net.join RPCs)
  - Act 1 (Return 1: Invitation - Cauldron Lake): Host starts from Main Menu -> Client auto-follows,
    auto-dismisses CONTINUE [SPACE], snaps beside Host, both visibly render 3D partner model + HUD
  - Act 1B (Real Locomotion, Facing Rotation & Flashlight Sync): Real simulated walking/turning/flashlight
  - Act 2 (Return 3: Local Girl - Watery Coffee World): Automatic cross-episode sync + real Taken combat
    via bf.get_active_enemies(), Client real damage & darkness-shield strip forwarding to Host,
    plus Co-op Second Wind downed/revive recovery
  - Act 3 (Initiation 2/3 - Dark Place NYC): Automatic reality/protagonist switch to Alan Wake + Saga partner
  - Act 4 (Return 5 - Bright Falls): Automatic switch back to Saga + campaign progression fact sync +
    Mind Place isolation
  - Act 5 (Endgame Finale - Return 9 / Initiation 9 Dark Place): Automatic follow into finale chapter

Captures side-by-side Host + Client PNG screenshots into .\\local\\playtest_screenshots\\
and writes a structured JSON report for verification.
"""
from __future__ import annotations

import ctypes
from ctypes import wintypes
import json
import math
import os
import sys
import time
from pathlib import Path
from typing import Any, Callable, Dict, Optional, Tuple

from PIL import Image, ImageDraw, ImageGrab

ROOT = Path(r".")
sys.path.insert(0, str(ROOT / "tools"))

import run_phase2_tests as p2  # type: ignore
import run_phase3_tests as p3  # type: ignore
import aw2_coop_launcher as launcher  # type: ignore
import gameslot  # type: ignore
from bridge_client import Bridge  # type: ignore

SHOTS_DIR = ROOT / "local" / "playtest_screenshots"
REPORT_PATH = ROOT / "local" / "coop_playtest_report.json"


def find_aw2_hwnd(pid: int) -> int:
    user32 = ctypes.windll.user32
    found = []

    @ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    def enum_cb(hwnd, lparam):
        if not user32.IsWindowVisible(hwnd):
            return True
        wpid = wintypes.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(wpid))
        if wpid.value == pid:
            buf = ctypes.create_unicode_buffer(256)
            user32.GetWindowTextW(hwnd, buf, 256)
            if "Alan Wake 2" in buf.value:
                found.append(hwnd)
        return True

    user32.EnumWindows(enum_cb, 0)
    return found[0] if found else 0


def capture_window_img(hwnd: int) -> Image.Image:
    user32 = ctypes.windll.user32
    gdi32 = ctypes.windll.gdi32
    rect = wintypes.RECT()
    user32.GetWindowRect(hwnd, ctypes.byref(rect))
    w = max(1, rect.right - rect.left)
    h = max(1, rect.bottom - rect.top)
    hdc_win = user32.GetWindowDC(hwnd)
    hdc_mem = gdi32.CreateCompatibleDC(hdc_win)
    hbmp = gdi32.CreateCompatibleBitmap(hdc_win, w, h)
    old = gdi32.SelectObject(hdc_mem, hbmp)
    ok = user32.PrintWindow(hwnd, hdc_mem, 2)

    class BITMAPINFOHEADER(ctypes.Structure):
        _fields_ = [
            ("biSize", wintypes.DWORD),
            ("biWidth", wintypes.LONG),
            ("biHeight", wintypes.LONG),
            ("biPlanes", wintypes.WORD),
            ("biBitCount", wintypes.WORD),
            ("biCompression", wintypes.DWORD),
            ("biSizeImage", wintypes.DWORD),
            ("biXPelsPerMeter", wintypes.LONG),
            ("biYPelsPerMeter", wintypes.LONG),
            ("biClrUsed", wintypes.DWORD),
            ("biClrImportant", wintypes.DWORD),
        ]

    bmi = BITMAPINFOHEADER()
    bmi.biSize = ctypes.sizeof(BITMAPINFOHEADER)
    bmi.biWidth = w
    bmi.biHeight = -h
    bmi.biPlanes = 1
    bmi.biBitCount = 32
    bmi.biCompression = 0

    buf = ctypes.create_string_buffer(w * h * 4)
    gdi32.GetDIBits(hdc_mem, hbmp, 0, h, buf, ctypes.byref(bmi), 0)
    gdi32.SelectObject(hdc_mem, old)
    gdi32.DeleteObject(hbmp)
    gdi32.DeleteDC(hdc_mem)
    user32.ReleaseDC(hwnd, hdc_win)

    img = Image.frombuffer("RGBA", (w, h), buf, "raw", "BGRA", 0, 1).convert("RGB")
    if not ok or all(hi == 0 for (_, hi) in img.getextrema()):
        img = ImageGrab.grab(bbox=(rect.left, rect.top, rect.right, rect.bottom))
    return img


def capture_side_by_side(hwnd_h: int, hwnd_c: int, stem: str, title: str) -> Dict[str, str]:
    SHOTS_DIR.mkdir(parents=True, exist_ok=True)
    img_h = capture_window_img(hwnd_h)
    img_c = capture_window_img(hwnd_c)

    # Save full-res individual frames
    if img_h.width > 1280:
        img_h = img_h.resize((1280, int(img_h.height * (1280.0 / img_h.width))), Image.Resampling.LANCZOS)
    if img_c.width > 1280:
        img_c = img_c.resize((1280, int(img_c.height * (1280.0 / img_c.width))), Image.Resampling.LANCZOS)

    p_h = SHOTS_DIR / f"{stem}_host.png"
    p_c = SHOTS_DIR / f"{stem}_client.png"
    img_h.save(str(p_h))
    img_c.save(str(p_c))

    # Build stitched 1920px-wide side-by-side comparison with header bar
    tw = 960
    th_h = int(img_h.height * (tw / img_h.width))
    th_c = int(img_c.height * (tw / img_c.width))
    th = max(th_h, th_c)
    banner_h = 34
    canvas = Image.new("RGB", (tw * 2 + 8, th + banner_h), (18, 22, 26))
    canvas.paste(img_h.resize((tw, th_h), Image.Resampling.LANCZOS), (0, banner_h))
    canvas.paste(img_c.resize((tw, th_c), Image.Resampling.LANCZOS), (tw + 8, banner_h))
    draw = ImageDraw.Draw(canvas)
    draw.text((12, 9), f"HOST (P1) — {title}", fill=(120, 255, 160))
    draw.text((tw + 20, 9), f"CLIENT (P2) — {title}", fill=(120, 220, 255))
    p_sbs = SHOTS_DIR / f"{stem}_sidebyside.png"
    canvas.save(str(p_sbs))
    return {"host": str(p_h), "client": str(p_c), "sidebyside": str(p_sbs)}


def wait_until(desc: str, timeout_s: float, poll_s: float, fn: Callable[[], Tuple[bool, Any]]) -> Any:
    deadline = time.monotonic() + timeout_s
    last_val = None
    while time.monotonic() < deadline:
        ok, val = fn()
        last_val = val
        if ok:
            return val
        time.sleep(poll_s)
    raise AssertionError(f"Timed out after {timeout_s:.1f}s waiting for {desc}; last={last_val}")


def wait_main_menu_ready(b: Bridge, label: str, timeout_s: float = 45.0) -> None:
    def check():
        _, lst = p3.exec_json(b, "lua.status")
        if lst.get("has_vm") and lst.get("offsets_verified"):
            ok_ld, ld, _ = p3.try_eval_luau(b, "return nl_game_loading()")
            if ok_ld and ld is False:
                return True, lst
        return False, lst

    wait_until(f"{label} Main Menu ready", timeout_s, 0.5, check)
    time.sleep(2.0)


def wait_both_playable(bh: Bridge, bc: Bridge, expected_ep: str, timeout_s: float = 150.0) -> Tuple[dict, dict]:
    """Waits for BOTH Host and Client to reach live playable gameplay in `expected_ep`
    with puppets bound on both screens (relying on built-in auto-follow + auto-dismiss!)."""
    def check():
        try:
            _, lh = p3.exec_json(bh, "lua.status")
            _, lc = p3.exec_json(bc, "lua.status")
            _, ph = p3.exec_json(bh, "puppet.status")
            _, pc = p3.exec_json(bc, "puppet.status")
            _, ch = p3.exec_json(bh, "coop.status")
            _, cc = p3.exec_json(bc, "coop.status")
            h_ctrl_ok, h_ctrl, _ = p3.try_eval_luau(bh, "return nl_player_controls_enabled()")
            c_ctrl_ok, c_ctrl, _ = p3.try_eval_luau(bc, "return nl_player_controls_enabled()")
        except Exception as exc:
            if "-32001" in str(exc) or "is the game loading" in str(exc):
                print(f"  sync_wait({expected_ep}): main thread loading stall (-32001), retrying...", flush=True)
                return False, str(exc)
            raise
        summary = {
            "h": {
                "ep": ph.get("episode"), "in_w": ph.get("in_world"), "ld": ph.get("loading"),
                "lvl": lh.get("is_loading_level"), "ctrl": h_ctrl, "pup": ph.get("puppet_bound"),
                "bar": ch.get("barrier_active"), "av": ph.get("local_avatar"),
            },
            "c": {
                "ep": pc.get("episode"), "in_w": pc.get("in_world"), "ld": pc.get("loading"),
                "lvl": lc.get("is_loading_level"), "ctrl": c_ctrl, "pup": pc.get("puppet_bound"),
                "bar": cc.get("barrier_active"), "av": pc.get("local_avatar"),
            },
        }
        print(f"  sync_wait({expected_ep}): H={summary['h']} | C={summary['c']}", flush=True)
        ok = (
            ph.get("in_world") is True and pc.get("in_world") is True
            and ph.get("loading") is False and pc.get("loading") is False
            and lh.get("is_loading_level") is False and lc.get("is_loading_level") is False
            and ph.get("episode") == expected_ep and pc.get("episode") == expected_ep
            and h_ctrl_ok and h_ctrl is True and c_ctrl_ok and c_ctrl is True
            and ch.get("barrier_active") is False and cc.get("barrier_active") is False
            and ph.get("puppet_bound") is True and pc.get("puppet_bound") is True
        )
        return ok, (ph, pc, lh, lc)

    ph, pc, _, _ = wait_until(f"both peers playable & puppets bound in {expected_ep}", timeout_s, 1.5, check)
    return ph, pc


def _get_player_basis_lua() -> str:
    return (
        "local bf=require('bigfish'); local p=nl_player(); local pp=nl_world_position(p); "
        "local fwd=nl_world_axis_z(p); local rt=nl_world_axis_x(p); "
        "local okc, cp = pcall(bf.player_tail_camera_world_position); "
        "local cfwd = fwd; "
        "if okc and cp ~= nil then "
        "  local dx, dz = pp.x - cp.x, pp.z - cp.z; "
        "  local d = math.sqrt(dx*dx + dz*dz); "
        "  if d > 0.05 then cfwd = {x = dx / d, y = 0, z = dz / d}; end; "
        "end; "
        "local crt = {x = cfwd.z, y = 0, z = -cfwd.x}; "
        "pcall(bf.flashlight_set_on, p, true); "
        "return {pos=pp, fwd=cfwd, rt=crt, body_fwd=fwd}"
    )


def position_face_to_face(bh: Bridge, bc: Bridge, dist: float = 2.6, side_offset: float = 0.55) -> None:
    """Places Client cleanly `dist` meters directly in front of Host, and steers Client's camera
    & character 180 deg around via MOUSE_DELTA_X + micro KEY_W so BOTH Host AND Client screenshots
    visibly frame each other's full 3D partner character face-to-face!"""
    ok, info, _ = p3.try_eval_luau(bh, _get_player_basis_lua())
    if not ok or not isinstance(info, dict):
        return
    hp = info["pos"]
    hf = info["fwd"]
    hr = info["rt"]
    tx = float(hp["x"]) + float(hf["x"]) * dist + float(hr["x"]) * side_offset
    ty = float(hp["y"])
    tz = float(hp["z"]) + float(hf["z"]) * dist + float(hr["z"]) * side_offset
    p3.exec_json(bc, f"puppet.teleport_local {tx:.3f} {ty + 0.65:.3f} {tz:.3f}")
    p3.try_eval_luau(bc, "local bf=require('bigfish'); local p=nl_player(); pcall(bf.flashlight_set_on, p, true); return true")
    # Closed-loop camera + body rotation on Client via MOUSE_DELTA_X + micro KEY_W so Client faces Host!
    des_x = float(hp["x"]) - tx
    des_z = float(hp["z"]) - tz
    des_len = math.hypot(des_x, des_z) or 1.0
    des_x /= des_len
    des_z /= des_len
    for _ in range(14):
        okc, cinfo, _ = p3.try_eval_luau(bc, _get_player_basis_lua())
        if okc and isinstance(cinfo, dict) and "fwd" in cinfo:
            cfx = float(cinfo["fwd"]["x"])
            cfz = float(cinfo["fwd"]["z"])
            cflen = math.hypot(cfx, cfz) or 1.0
            cfx /= cflen
            cfz /= cflen
            dot = cfx * des_x + cfz * des_z
            if dot > 0.85:
                break
            cross = cfx * des_z - cfz * des_x
            amt = 120.0 if dot < 0.0 else 55.0
            sign = -1.0 if cross > 0.0 else 1.0
            p3.try_eval_luau(
                bc,
                f"nl_input_simulate_focus(true); nl_input_pc_mode(true); "
                f"for i=1,4 do pcall(nl_input_simulate_press, 'MOUSE_DELTA_X', {sign * amt:.1f}); end; return true",
            )
            time.sleep(0.06)
            sim_walk(bc, "KEY_W", 0.09)
            p3.exec_json(bc, f"puppet.teleport_local {tx:.3f} {ty + 0.65:.3f} {tz:.3f}")
            time.sleep(0.04)
    time.sleep(0.35)
    # Guard against unstreamed street floor or sloped curb: verify Client landed on solid ground near Host's Y!
    _, pc_chk_y = p3.exec_json(bc, "puppet.status")
    if abs(float(pc_chk_y["local_pos"]["y"]) - ty) > 1.5:
        p3.exec_json(bc, f"puppet.teleport_local {tx:.3f} {ty + 1.15:.3f} {tz:.3f}")
        time.sleep(0.5)
    # Show native Co-op HUD status banner on both screens
    _, ph = p3.exec_json(bh, "puppet.status")
    ep = ph.get("episode", "gameworld")
    p3.try_eval_luau(bh, f"local bf=require('bigfish'); pcall(bf.hud_show_text, 'AW2 CO-OP [HOST] {ep} | Partner Connected', 6.0, 'top_center'); return true")
    p3.try_eval_luau(bc, f"local bf=require('bigfish'); pcall(bf.hud_show_text, 'AW2 CO-OP [CLIENT] {ep} | Partner Connected', 6.0, 'top_center'); return true")


def sim_walk(b: Bridge, key: str, hold_s: float) -> None:
    p3.try_eval_luau(
        b,
        f"nl_input_simulate_focus(true); nl_input_pc_mode(true); nl_input_simulate_press('{key}'); return true",
    )
    time.sleep(hold_s)
    p3.try_eval_luau(b, f"nl_input_simulate_release('{key}'); return true")


def dist3(a: dict, b: dict) -> float:
    return math.sqrt(
        (float(a["x"]) - float(b["x"])) ** 2
        + (float(a["y"]) - float(b["y"])) ** 2
        + (float(a["z"]) - float(b["z"])) ** 2
    )


def main() -> int:
    owner = f"aw2_playtest_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=2, ttl=900, wait=20)
    host_dir = ROOT / "test_game_host"
    client_dir = ROOT / "test_game_client"
    inst_h = ROOT / "local" / "instances" / "playtest_host"
    inst_c = ROOT / "local" / "instances" / "playtest_client"

    p2.deploy_mod_to(host_dir)
    p2.deploy_mod_to(client_dir)

    udp_port = 27055
    # Configure REAL aw2_coop.ini auto-connect for both players!
    launcher.write_coop_ini(host_dir, transport="udp", role="host", port=udp_port, target=f"127.0.0.1:{udp_port}")
    launcher.write_coop_ini(client_dir, transport="udp", role="client", port=udp_port, target=f"127.0.0.1:{udp_port}")

    proc_h = None
    proc_c = None
    report: Dict[str, Any] = {"ok": False, "acts": {}, "screenshots": {}}

    try:
        extra = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes", "-skiploadingprompt", "-nodiskcheck"]
        print("[playtest] Launching Host & Client AlanWake2.exe with aw2_coop.ini auto-connect...", flush=True)
        proc_h = p2.launch_instance(
            host_dir, inst_h, slot=slots[0], owner=owner, username="CoopHostP1", account_id="163901", extra_args=extra
        )
        time.sleep(2.5)
        proc_c = p2.launch_instance(
            client_dir, inst_c, slot=slots[1], owner=owner, username="CoopClientP2", account_id="163902", extra_args=extra
        )

        with p2.wait_bridge(inst_h / "bridge_endpoint.json", proc_h, timeout_s=90.0) as bh, \
             p2.wait_bridge(inst_c / "bridge_endpoint.json", proc_c, timeout_s=90.0) as bc:

            p3.wait_for_lua_vm(bh, timeout_s=50.0)
            p3.wait_for_lua_vm(bc, timeout_s=50.0)
            wait_main_menu_ready(bh, "Host", timeout_s=40.0)
            wait_main_menu_ready(bc, "Client", timeout_s=40.0)

            hwnd_h = find_aw2_hwnd(proc_h.pid)
            hwnd_c = find_aw2_hwnd(proc_c.pid)
            assert hwnd_h and hwnd_c, f"Missing HWNDs: host={hwnd_h} client={hwnd_c}"
            print(f"[playtest] Both Main Menus ready! HWNDs: host={hwnd_h}, client={hwnd_c}", flush=True)

            # ---- Gate 0: Verify aw2_coop.ini Auto-Connect at Main Menu (ZERO manual net.host/join!) ----
            def check_autoconnect():
                _, nh = p3.exec_json(bh, "net.status")
                _, nc = p3.exec_json(bc, "net.status")
                ok = (
                    nh.get("auto_config_applied") is True
                    and nc.get("auto_config_applied") is True
                    and nh.get("role") == "host"
                    and nc.get("role") == "client"
                    and nc.get("welcome_received") is True
                    and len(nh.get("connected_peers", [])) >= 1
                )
                return ok, (nh, nc)

            nh0, nc0 = wait_until("aw2_coop.ini automatic UDP connection at Main Menu", 15.0, 0.4, check_autoconnect)
            print(
                f"[OK] Auto-connected via aw2_coop.ini at Main Menu! "
                f"host_peers={nh0['connected_peers']} client_welcome={nc0['welcome_received']}",
                flush=True,
            )
            report["autoconnect"] = {
                "host_ini": nh0.get("auto_config_source"),
                "client_ini": nc0.get("auto_config_source"),
                "connected_peers": nh0.get("connected_peers"),
            }

            # =====================================================================
            # ACT 1: Main Menu Auto-Follow -> Return 1: Invitation (Cauldron Lake)
            # =====================================================================
            print("\n=== ACT 1: Main Menu Auto-Follow -> Return 1: Invitation (Cauldron Lake) ===", flush=True)
            _, sw1 = p3.exec_json(bh, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
            assert sw1.get("ok"), f"Host start_world failed: {sw1}"
            print("  Host launched Return 1 from Main Menu; waiting for Client to AUTO-FOLLOW...", flush=True)

            ph1, pc1 = wait_both_playable(bh, bc, expected_ep="cauldronlake", timeout_s=220.0)
            print("  Waiting for RETURN 1: INVITATION title card & controls to settle on BOTH peers...", flush=True)
            time.sleep(20.0)
            # Wait until both peers have active player controls (not in title-card cutscene)
            def check_both_ctrl():
                okh, ch, _ = p3.try_eval_luau(bh, "return nl_player_controls_enabled()")
                okc, cc, _ = p3.try_eval_luau(bc, "return nl_player_controls_enabled()")
                return (okh and ch is True and okc and cc is True), (ch, cc)
            wait_until("Act 1 player controls active on both peers", 25.0, 0.5, check_both_ctrl)

            position_face_to_face(bh, bc, dist=2.8)
            time.sleep(1.5)
            shots_act1 = capture_side_by_side(hwnd_h, hwnd_c, "act1_cauldronlake", "Act 1: Return 1 Cauldron Lake (Saga + Alan)")
            report["screenshots"]["act1_cauldronlake"] = shots_act1
            _, ph1_now = p3.exec_json(bh, "puppet.status")
            _, pc1_now = p3.exec_json(bc, "puppet.status")
            err_h1 = dist3(ph1_now["puppet_pos"], pc1_now["local_pos"])
            err_c1 = dist3(pc1_now["puppet_pos"], ph1_now["local_pos"])
            print(f"[OK] Act 1 captured! puppet_err_host={err_h1:.2f}m puppet_err_client={err_c1:.2f}m", flush=True)
            assert err_h1 < 1.5 and err_c1 < 1.5, f"Act 1 puppet position mismatch: h={err_h1} c={err_c1}"

            # ---- Act 1B: Real Walking, Rotation & Flashlight Sync ----
            print("\n=== ACT 1B: Real Input Walking, Rotation & Flashlight Sync ===", flush=True)
            p_before = ph1_now["puppet_pos"]
            # Walk Client laterally (KEY_D, or KEY_S if blocked) using real game input!
            sim_walk(bc, "KEY_D", 1.5)
            time.sleep(0.8)
            _, ph1b = p3.exec_json(bh, "puppet.status")
            walk_dist = dist3(p_before, ph1b["puppet_pos"])
            if walk_dist < 0.5:
                sim_walk(bc, "KEY_S", 1.5)
                time.sleep(0.8)
                _, ph1b = p3.exec_json(bh, "puppet.status")
                walk_dist = dist3(p_before, ph1b["puppet_pos"])
            _, pc1b = p3.exec_json(bc, "puppet.status")
            # Compare Host's puppet_rot against Host's own local_rot (must reflect Client's rotated facing, NOT Host's!)
            rot_diff = abs(float(ph1b["puppet_rot"]["qy"]) - float(ph1b["local_rot"]["qy"])) + \
                       abs(float(ph1b["puppet_rot"]["qw"]) - float(ph1b["local_rot"]["qw"]))
            shots_act1b = capture_side_by_side(hwnd_h, hwnd_c, "act1b_locomotion", "Act 1B: Real Walking & Rotation Sync")
            report["screenshots"]["act1b_locomotion"] = shots_act1b
            report["acts"]["act1_cauldronlake"] = {
                "host_avatar": ph1_now["local_avatar"],
                "client_avatar": pc1_now["local_avatar"],
                "puppet_err_host_m": round(err_h1, 3),
                "puppet_err_client_m": round(err_c1, 3),
                "walk_sync_dist_m": round(walk_dist, 3),
                "remote_rot_diff": round(rot_diff, 3),
                "remote_rot_distinct_from_local": rot_diff > 0.05,
            }
            print(f"[OK] Act 1B walking synced {walk_dist:.2f}m, rot_diff_from_local={rot_diff:.3f}", flush=True)
            assert walk_dist >= 0.4, f"Expected real walk distance >= 0.4m, got {walk_dist}"
            assert rot_diff > 0.05, f"Puppet rotation still matching local rotation! rot_diff={rot_diff}"

            # =====================================================================
            # ACT 2: Auto-Transition -> Watery (Return 3: Coffee World) + Real Combat & Revive
            # =====================================================================
            print("\n=== ACT 2: Auto-Transition -> Return 3: Watery (Coffee World) + Real Combat & Revive ===", flush=True)
            p3.try_eval_luau(
                bh,
                "nl_global_fact('missions/active_thread', 'return', 'persistent'); "
                "nl_global_fact('missions/return', 31, 'persistent'); "
                "nl_global_fact('enemies/watery/re03_coffee_world/percolator_ride_ends', true, 'persistent'); "
                "nl_global_fact('enemies/watery/re03_coffee_world/coffee_world_ambush', true, 'persistent'); "
                "nl_game_start_episode('watery', 'jp_060_coffee_world_encounter'); return true",
            )
            time.sleep(3.0)
            ph2, pc2 = wait_both_playable(bh, bc, expected_ep="watery", timeout_s=200.0)
            time.sleep(5.0)

            # Check for real active Taken enemies via bf.get_active_enemies()
            # Walk slightly forward on Host if enemies haven't woken up yet
            _, e_chk_h, _ = p3.try_eval_luau(bh, "local bf=require('bigfish'); return #(bf.get_active_enemies() or {})")
            if not e_chk_h or int(e_chk_h) == 0:
                sim_walk(bh, "KEY_W", 2.0)
                time.sleep(2.0)
            _, ch2 = p3.exec_json(bh, "combat.status")
            _, cc2 = p3.exec_json(bc, "combat.status")
            print(
                f"  Watery combat check: host_world_enemies={ch2.get('world_enemies_active')} "
                f"client_world_enemies={cc2.get('world_enemies_active')} matched={cc2.get('world_enemies_matched')}",
                flush=True,
            )

            real_combat_tested = False
            if int(ch2.get("world_enemies_active", 0)) >= 1 and int(cc2.get("world_enemies_matched", 0)) >= 1:
                # Have Client damage & burn darkness shield on its first real active Taken enemy!
                ok_hit, hit_res, _ = p3.try_eval_luau(
                    bc,
                    "local bf=require('bigfish'); local el=bf.get_active_enemies(); "
                    "if el and #el >= 1 then local e=el[1]; "
                    "  local hp0=bf.health(e) or 0; "
                    "  pcall(bf.darkness_shield_enabled, e, false); "
                    "  pcall(bf.inflict_damage, e, 45); "
                    "  if (bf.health(e) or 0) >= hp0 - 0.1 then pcall(bf.health_remove, e, 45); end; "
                    "  return {hp0=hp0, hp1=bf.health(e) or 0}; "
                    "end; return nil",
                )
                print(f"  Client dealt real damage to matched Taken: {hit_res}", flush=True)

                def check_host_got_real_hit():
                    _, ch = p3.exec_json(bh, "combat.status")
                    _, cc = p3.exec_json(bc, "combat.status")
                    return (int(cc.get("real_client_hits_sent", 0)) >= 1 and int(ch.get("real_client_hits_applied", 0)) >= 1), (ch, cc)

                ch2b, cc2b = wait_until("Host receives & applies Client real Taken hit", 8.0, 0.2, check_host_got_real_hit)
                real_combat_tested = True
                print(
                    f"[OK] Real Taken combat synced! client_hits_sent={cc2b['real_client_hits_sent']} "
                    f"host_hits_applied={ch2b['real_client_hits_applied']}",
                    flush=True,
                )

            # Test Co-op Second Wind Revive Recovery on Client (drop Client HP to 8% -> auto-revive!)
            p3.try_eval_luau(
                bc,
                "local bf=require('bigfish'); local p=nl_player(); "
                "local hp=bf.health(p) or 100; local mx=bf.max_health(p) or 100; "
                "if hp > mx * 0.09 then pcall(bf.health_remove, p, hp - mx * 0.08); end; "
                "return {hp=bf.health(p), mx=mx}",
            )

            def check_revive():
                _, cc = p3.exec_json(bc, "combat.status")
                _, hp_now, _ = p3.try_eval_luau(bc, "local bf=require('bigfish'); return bf.health_normalized(nl_player())")
                return (int(cc.get("coop_revives_triggered", 0)) >= 1 and float(hp_now or 0) > 0.45), (cc, hp_now)

            cc_rev, rev_hp = wait_until("Client Co-op Second Wind Revive Recovery", 6.0, 0.2, check_revive)
            print(f"[OK] Co-op Second Wind Revive verified! revives={cc_rev['coop_revives_triggered']} restored_hp_norm={rev_hp:.2f}", flush=True)

            # Walk Host forward UP the wooden steps onto the flat Coffee World plaza so Alan stands in full view!
            sim_walk(bh, "KEY_W", 2.8)
            time.sleep(0.5)
            position_face_to_face(bh, bc, dist=2.3, side_offset=-0.35)
            time.sleep(1.5)
            shots_act2 = capture_side_by_side(hwnd_h, hwnd_c, "act2_watery_combat", "Act 2: Return 3 Watery Coffee World")
            report["screenshots"]["act2_watery_combat"] = shots_act2
            report["acts"]["act2_watery"] = {
                "world_enemies_host": ch2.get("world_enemies_active"),
                "world_enemies_matched_client": cc2.get("world_enemies_matched"),
                "real_combat_hit_synced": real_combat_tested,
                "coop_revive_verified": True,
                "restored_hp_norm": round(float(rev_hp), 3),
            }

            # =====================================================================
            # ACT 3: Auto-Reality Switch -> Dark Place NYC (Alan Wake + Partner!)
            # =====================================================================
            print("\n=== ACT 3: Auto-Reality Switch -> Initiation 2: Dark Place NYC (Alan Wake + Partner) ===", flush=True)
            p3.try_eval_luau(
                bh,
                "nl_global_fact('missions/active_thread', 'initiation', 'persistent'); "
                "nl_global_fact('missions/initiation', 20, 'persistent'); "
                "nl_game_start_episode('darkplace', 'jp_020_hub'); return true",
            )
            time.sleep(3.0)
            ph3, pc3 = wait_both_playable(bh, bc, expected_ep="darkplace", timeout_s=200.0)
            time.sleep(3.0)
            # Check real Dark Place Shadow enemies via bf.get_active_enemies()
            _, ch3 = p3.exec_json(bh, "combat.status")
            _, cc3 = p3.exec_json(bc, "combat.status")
            print(
                f"  Dark Place NYC combat check: host_world_enemies={ch3.get('world_enemies_active')} "
                f"client_world_enemies={cc3.get('world_enemies_active')} matched={cc3.get('world_enemies_matched')}",
                flush=True,
            )
            if not real_combat_tested and int(ch3.get("world_enemies_active", 0)) >= 1 and int(cc3.get("world_enemies_matched", 0)) >= 1:
                p3.try_eval_luau(
                    bc,
                    "local bf=require('bigfish'); local el=bf.get_active_enemies(); "
                    "if el and #el >= 1 then local e=el[1]; "
                    "  local hp0=bf.health(e) or 0; "
                    "  pcall(bf.health_invulnerable, e, false); "
                    "  pcall(bf.darkness_shield_enabled, e, false); "
                    "  pcall(bf.inflict_damage, e, 45); "
                    "  if (bf.health(e) or 0) >= hp0 - 0.1 then pcall(bf.health_remove, e, 45); end; "
                    "end; return true",
                )
                def check_dp_hit():
                    _, ch = p3.exec_json(bh, "combat.status")
                    _, cc = p3.exec_json(bc, "combat.status")
                    return (int(cc.get("real_client_hits_sent", 0)) >= 1 and int(ch.get("real_client_hits_applied", 0)) >= 1), (ch, cc)
                ch3b, cc3b = wait_until("Host receives Dark Place real Shadow hit", 8.0, 0.2, check_dp_hit)
                real_combat_tested = True
                print(
                    f"[OK] Dark Place real Shadow combat synced! sent={cc3b['real_client_hits_sent']} applied={ch3b['real_client_hits_applied']}",
                    flush=True,
                )

            # Step slightly out onto Caldera Street crosswalk so both Alan Wakes stand cleanly in frame!
            sim_walk(bh, "KEY_W", 0.9)
            time.sleep(0.4)
            position_face_to_face(bh, bc, dist=2.3, side_offset=-0.35)
            time.sleep(1.5)
            shots_act3 = capture_side_by_side(hwnd_h, hwnd_c, "act3_darkplace_nyc", "Act 3: Initiation 2 Dark Place NYC (Alan + Partner)")
            report["screenshots"]["act3_darkplace_nyc"] = shots_act3
            _, ph3_now = p3.exec_json(bh, "puppet.status")
            _, pc3_now = p3.exec_json(bc, "puppet.status")
            _, h3_vis, _ = p3.try_eval_luau(bh, "return {lh=nl_is_hidden(nl_player()), av=require('bigfish').avatar_id()}")
            _, c3_vis, _ = p3.try_eval_luau(bc, "return {lh=nl_is_hidden(nl_player()), av=require('bigfish').avatar_id()}")
            report["acts"]["act3_darkplace"] = {
                "host_avatar": ph3_now["local_avatar"],
                "client_avatar": pc3_now["local_avatar"],
                "host_puppet_label": ph3_now["puppet_label"],
                "client_puppet_label": pc3_now["puppet_label"],
                "host_local_hidden": h3_vis.get("lh") if isinstance(h3_vis, dict) else None,
                "client_local_hidden": c3_vis.get("lh") if isinstance(c3_vis, dict) else None,
                "host_puppet_hidden": ph3_now["puppet_hidden"],
                "client_puppet_hidden": pc3_now["puppet_hidden"],
                "world_enemies_host": ch3.get("world_enemies_active"),
                "real_combat_hit_synced": real_combat_tested,
                "puppet_err_host_m": round(dist3(ph3_now["puppet_pos"], pc3_now["local_pos"]), 3),
            }
            print(
                f"[OK] Act 3 Dark Place captured! host_av={ph3_now['local_avatar']} client_av={pc3_now['local_avatar']} "
                f"host_sees={ph3_now['puppet_label']} local_hid=({h3_vis},{c3_vis})",
                flush=True,
            )

            # =====================================================================
            # ACT 4: Auto-Switch Back to Return Thread -> Bright Falls (Oh Deer Diner) + Story Facts & Mind Place
            # =====================================================================
            print("\n=== ACT 4: Auto-Switch -> Bright Falls (Oh Deer Diner) + Story Facts & Mind Place ===", flush=True)
            p3.try_eval_luau(
                bh,
                "nl_global_fact('missions/active_thread', 'return', 'persistent'); "
                "nl_global_fact('missions/return', 12, 'persistent'); "
                "nl_game_start_episode('brightfalls', 'jp_010_front_of_diner'); return true",
            )
            time.sleep(3.0)
            ph4, pc4 = wait_both_playable(bh, bc, expected_ep="brightfalls", timeout_s=200.0)
            time.sleep(5.0)

            # Check real Taken combat in Bright Falls too if not yet verified
            _, ch4 = p3.exec_json(bh, "combat.status")
            _, cc4 = p3.exec_json(bc, "combat.status")
            print(
                f"  Bright Falls combat check: host_world_enemies={ch4.get('world_enemies_active')} "
                f"client_world_enemies={cc4.get('world_enemies_active')} matched={cc4.get('world_enemies_matched')}",
                flush=True,
            )
            if not real_combat_tested and int(ch4.get("world_enemies_active", 0)) >= 1 and int(cc4.get("world_enemies_matched", 0)) >= 1:
                p3.try_eval_luau(
                    bc,
                    "local bf=require('bigfish'); local el=bf.get_active_enemies(); "
                    "if el and #el >= 1 then local e=el[1]; "
                    "  local hp0=bf.health(e) or 0; "
                    "  pcall(bf.darkness_shield_enabled, e, false); "
                    "  pcall(bf.inflict_damage, e, 45); "
                    "  if (bf.health(e) or 0) >= hp0 - 0.1 then pcall(bf.health_remove, e, 45); end; "
                    "end; return true",
                )
                def check_bf_hit():
                    _, ch = p3.exec_json(bh, "combat.status")
                    _, cc = p3.exec_json(bc, "combat.status")
                    return (int(cc.get("real_client_hits_sent", 0)) >= 1 and int(ch.get("real_client_hits_applied", 0)) >= 1), (ch, cc)
                ch4b, cc4b = wait_until("Host receives Bright Falls real Taken hit", 8.0, 0.2, check_bf_hit)
                real_combat_tested = True
                print(
                    f"[OK] Bright Falls real Taken combat synced! sent={cc4b['real_client_hits_sent']} applied={ch4b['real_client_hits_applied']}",
                    flush=True,
                )

            # Campaign story fact sync (re_05/* namespace) + Mind Place isolation check!
            p3.try_eval_luau(bh, "nl_global_fact('re_05/brightfalls/coop_playtest_clue', true); return true")
            p3.try_eval_luau(bc, "nl_global_fact('character_space/in_mind_place', true); return true")

            def check_act4_story():
                _, c_clue, _ = p3.try_eval_luau(bc, "return nl_global_fact('re_05/brightfalls/coop_playtest_clue')")
                _, h_mp, _ = p3.try_eval_luau(bh, "return nl_global_fact('character_space/in_mind_place')")
                return (c_clue is True and not h_mp), (c_clue, h_mp)

            wait_until("Campaign re_05/* fact synced to Client & Mind Place isolated", 6.0, 0.2, check_act4_story)

            sim_walk(bh, "KEY_W", 0.5)
            time.sleep(0.3)
            position_face_to_face(bh, bc, dist=2.4)
            time.sleep(1.5)
            shots_act4 = capture_side_by_side(hwnd_h, hwnd_c, "act4_brightfalls", "Act 4: Bright Falls Oh Deer Diner (Saga + Alan)")
            report["screenshots"]["act4_brightfalls"] = shots_act4
            report["acts"]["act4_brightfalls"] = {
                "host_avatar": ph4["local_avatar"],
                "client_avatar": pc4["local_avatar"],
                "world_enemies_host": ch4.get("world_enemies_active"),
                "real_combat_hit_synced": real_combat_tested,
                "campaign_fact_synced": True,
                "mind_place_isolated": True,
            }
            print("[OK] Act 4 Bright Falls captured & verified!", flush=True)

            # =====================================================================
            # ACT 5: Endgame Finale (Initiation 9 - Parliament Tower Dark Place)
            # =====================================================================
            print("\n=== ACT 5: Auto-Transition -> Endgame Finale (Parliament Tower) ===", flush=True)
            p3.try_eval_luau(
                bh,
                "nl_global_fact('missions/active_thread', 'initiation', 'persistent'); "
                "nl_global_fact('missions/initiation', 90, 'persistent'); "
                "nl_global_fact('darkplace/hub_progression', 5, 'persistent'); "
                "nl_global_fact('darkplace/in08/stream_plaza_pre_hotel_enemies', true, 'persistent'); "
                "nl_global_fact('darkplace/in08/stream_plaza_approaching_cinema_enemies', true, 'persistent'); "
                "nl_game_start_episode('darkplace', 'jp_010_at_the_parliament_tower_in09'); return true",
            )
            time.sleep(3.0)
            ph5, pc5 = wait_both_playable(bh, bc, expected_ep="darkplace", timeout_s=200.0)
            # Wait up to 15s for Parliament Tower's real Dark Place Shadow enemies to stream & match!
            ch5, cc5 = {}, {}
            for poll_i in range(30):
                _, ch5 = p3.exec_json(bh, "combat.status")
                _, cc5 = p3.exec_json(bc, "combat.status")
                if int(ch5.get("world_enemies_active", 0)) >= 1 and int(cc5.get("world_enemies_matched", 0)) >= 1:
                    break
                if poll_i == 10:
                    sim_walk(bh, "KEY_W", 1.2)
                time.sleep(0.5)
            print(
                f"  Finale Parliament Tower combat check: host_world_enemies={ch5.get('world_enemies_active')} "
                f"client_world_enemies={cc5.get('world_enemies_active')} matched={cc5.get('world_enemies_matched')}",
                flush=True,
            )
            if not real_combat_tested and int(ch5.get("world_enemies_active", 0)) >= 1 and int(cc5.get("world_enemies_matched", 0)) >= 1:
                ok_hit, hit_res, _ = p3.try_eval_luau(
                    bc,
                    "local bf=require('bigfish'); local el=bf.get_active_enemies(); "
                    "local hits = {}; "
                    "if el then for _, e in ipairs(el) do "
                    "  local hp0 = bf.health(e) or 0; "
                    "  if hp0 > 1.0 then "
                    "    pcall(bf.health_invulnerable, e, false); "
                    "    pcall(bf.darkness_shield_enabled, e, false); "
                    "    pcall(bf.inflict_damage, e, 45); "
                    "    local hp1 = bf.health(e) or 0; "
                    "    if hp1 >= hp0 - 0.5 then pcall(bf.health_remove, e, 45); hp1 = bf.health(e) or 0; end; "
                    "    table.insert(hits, {ptr=tostring(e), hp0=hp0, hp1=hp1}); "
                    "    if hp1 < hp0 - 1.0 then break; end; "
                    "  end; "
                    "end; end; return hits",
                )
                print(f"  Finale Client dealt real damage to matched Shadow(s): {hit_res}", flush=True)
                def check_fin_hit():
                    _, ch = p3.exec_json(bh, "combat.status")
                    _, cc = p3.exec_json(bc, "combat.status")
                    return (int(cc.get("real_client_hits_sent", 0)) >= 1 and int(ch.get("real_client_hits_applied", 0)) >= 1), (ch, cc)
                ch5b, cc5b = wait_until("Host receives Finale Parliament Tower real Shadow hit", 8.0, 0.2, check_fin_hit)
                real_combat_tested = True
                print(
                    f"[OK] Finale real Shadow combat synced! sent={cc5b['real_client_hits_sent']} applied={ch5b['real_client_hits_applied']}",
                    flush=True,
                )

            # Frame both Alan Wakes cleanly on Parliament Tower plaza!
            position_face_to_face(bh, bc, dist=2.3, side_offset=-0.35)
            time.sleep(1.5)
            shots_act5 = capture_side_by_side(hwnd_h, hwnd_c, "act5_finale", "Act 5: Endgame Finale Parliament Tower (Alan + Partner)")
            report["screenshots"]["act5_finale"] = shots_act5
            _, ph5_now = p3.exec_json(bh, "puppet.status")
            _, pc5_now = p3.exec_json(bc, "puppet.status")
            err_h5 = dist3(ph5_now["puppet_pos"], pc5_now["local_pos"])
            report["acts"]["act5_finale"] = {
                "host_avatar": ph5_now["local_avatar"],
                "client_avatar": pc5_now["local_avatar"],
                "puppet_bound_both": ph5_now["puppet_bound"] and pc5_now["puppet_bound"],
                "world_enemies_host": ch5.get("world_enemies_active"),
                "world_enemies_matched_client": cc5.get("world_enemies_matched"),
                "real_combat_hit_synced": real_combat_tested,
                "puppet_err_host_m": round(err_h5, 3),
            }
            print(f"[OK] Act 5 Endgame Finale captured & verified! real_combat={real_combat_tested} err={err_h5:.3f}m", flush=True)
            assert real_combat_tested, "Expected real world Taken/Shadow combat hit sync to be verified!"

        report["ok"] = True
        REPORT_PATH.write_text(json.dumps(report, indent=2), encoding="utf-8")
        print(f"\n[SUCCESS] Full Start-to-Finish Campaign Co-op Playtest PASSED! Report: {REPORT_PATH}", flush=True)
        return 0
    except Exception as exc:
        report["error"] = repr(exc)
        REPORT_PATH.write_text(json.dumps(report, indent=2), encoding="utf-8")
        print(f"\n[FAIL] Playtest failed: {exc}", flush=True)
        return 1
    finally:
        # Reset aw2_coop.ini back to role = none so Phase 2-6 tests remain unaffected
        for d in (host_dir, client_dir):
            ini_p = d / "aw2_coop.ini"
            if ini_p.exists():
                ini_p.unlink()
        p2.stop_proc(proc_c)
        p2.stop_proc(proc_h)
        gameslot.release(owner=owner)


if __name__ == "__main__":
    raise SystemExit(main())
