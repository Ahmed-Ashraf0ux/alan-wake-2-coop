#!/usr/bin/env python3
"""Alan Wake 2 Full-Campaign Co-op Mod — Friend Installer & Host/Join Launcher.

Supports non-interactive CLI subcommands (for automation and power users) and an
interactive menu when launched without arguments (or via aw2_coop_launcher.bat):

  python tools/aw2_coop_launcher.py verify    --game-dir <path>
  python tools/aw2_coop_launcher.py install   --game-dir <path> [--transport udp|steam]
  python tools/aw2_coop_launcher.py status    --game-dir <path> [--bridge-port 39010]
  python tools/aw2_coop_launcher.py host      --game-dir <path> [--transport udp|steam] [--port 27015]
  python tools/aw2_coop_launcher.py join      --game-dir <path> --target <ip:port|lobby_id> [--transport udp|steam]
  python tools/aw2_coop_launcher.py uninstall --game-dir <path>
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

REPO_ROOT = Path(__file__).resolve().parents[1]
BUILD_DIR = REPO_ROOT / "build" / "bin"

EXPECTED_EXE_NAME = "AlanWake2.exe"
EXPECTED_EXE_SIZE = 62304768
EXPECTED_EXE_SHA256 = "0E7A7B5FE05ADA30AC043D96EEB658E934DB96B4783479ADE64495ED428B5904"
EXPECTED_PRODUCT_VERSION = "2026.2.3.0"
EXPECTED_FILE_VERSION = "0.559.302.8"

PROTECTED_THIRD_PARTY_DLLS = ("dxgi.dll", "d3d12.dll")
MANIFEST_NAME = "aw2_coop_installed.json"
CONFIG_INI_NAME = "aw2_coop.ini"

MOD_RUNTIME_ARTIFACTS = (
    "XInput1_4.dll",
    "aw2_coop_core.dll",
    "aw2_coop_core_v2.dll",
    "known_global_facts.txt",
    CONFIG_INI_NAME,
    MANIFEST_NAME,
    "aw2_coop_loader.log",
    "aw2_coop_core.log",
    "aw2_coop_flight.cofr",
    "coop_host_save.json",
)

# Verified in-game outfit presets (matching ResolveOutfitPreset in src/core/network_session.cpp)
SAGA_OUTFIT_PRESETS: Tuple[Tuple[int, str], ...] = (
    (0, "FBI Jacket (Default)"),
    (1, "Crimson Windbreaker (Deluxe DLC)"),
    (2, "Rain Parka (Olive Coat)"),
    (3, "FBI Jacket + Oh Deer Diner Sweater (Pre-Order)"),
    (4, "Crimson Windbreaker + Oh Deer Diner Sweater"),
    (5, "Rain Parka + Oh Deer Diner Sweater"),
    (6, "Mind Place Knit Sweater (No Jacket)"),
    (7, "Oh Deer Diner Sweater (No Jacket)"),
)

ALAN_OUTFIT_PRESETS: Tuple[Tuple[int, str], ...] = (
    (0, "Dark Place Tweed Suit (Default)"),
    (1, "Celebrity Suit (Deluxe Edition DLC)"),
    (2, "Alan Wake 1 Classic Jacket & Hoodie (Classic DLC)"),
    (3, "Clean Suit (No Satchel)"),
    (4, "Celebrity Suit — No Satchel (Deluxe DLC)"),
    (5, "AW1 Classic Jacket — No Satchel (Classic DLC)"),
)

PARTNER_MODEL_MODES: Tuple[Tuple[str, str], ...] = (
    ("match", "Same Protagonist (Saga + Saga / Alan + Alan)"),
    ("crossover", "Crossover (Saga + Alan)"),
)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest().upper()


def verify_game_dir(game_dir: Path) -> Dict[str, Any]:
    """Verify AlanWake2.exe matches build 2026.2.3.0 and inspect protected proxy DLLs."""
    exe_path = game_dir / EXPECTED_EXE_NAME
    if not game_dir.exists() or not game_dir.is_dir():
        return {"ok": False, "error": f"Game directory does not exist: {game_dir}"}
    if not exe_path.exists():
        return {"ok": False, "error": f"{EXPECTED_EXE_NAME} not found in {game_dir}"}

    actual_size = exe_path.stat().st_size
    if actual_size != EXPECTED_EXE_SIZE:
        return {
            "ok": False,
            "error": (
                f"{EXPECTED_EXE_NAME} size mismatch: got {actual_size:,} bytes, "
                f"expected {EXPECTED_EXE_SIZE:,} bytes (Build {EXPECTED_PRODUCT_VERSION})"
            ),
            "exe_path": str(exe_path),
            "actual_size": actual_size,
            "expected_size": EXPECTED_EXE_SIZE,
        }

    actual_sha256 = sha256_file(exe_path)
    if actual_sha256 != EXPECTED_EXE_SHA256:
        return {
            "ok": False,
            "error": (
                f"{EXPECTED_EXE_NAME} SHA-256 mismatch: got {actual_sha256}, "
                f"expected {EXPECTED_EXE_SHA256} (Build {EXPECTED_PRODUCT_VERSION})"
            ),
            "exe_path": str(exe_path),
            "actual_sha256": actual_sha256,
            "expected_sha256": EXPECTED_EXE_SHA256,
        }

    protected: Dict[str, Any] = {}
    for dll in PROTECTED_THIRD_PARTY_DLLS:
        p = game_dir / dll
        if p.exists():
            protected[dll] = {"present": True, "size": p.stat().st_size, "sha256": sha256_file(p)}
        else:
            protected[dll] = {"present": False}

    return {
        "ok": True,
        "game_dir": str(game_dir),
        "exe_path": str(exe_path),
        "product_version": EXPECTED_PRODUCT_VERSION,
        "file_version": EXPECTED_FILE_VERSION,
        "size": actual_size,
        "sha256": actual_sha256,
        "protected_dlls": protected,
    }


def write_coop_ini(
    game_dir: Path,
    transport: str = "udp",
    role: str = "none",
    port: int = 27015,
    target: str = "127.0.0.1:27015",
    bridge_port: int = 39010,
    session_password: str = "",
    partner_model: str = "match",
    saga_outfit: int = 0,
    alan_outfit: int = 0,
    auto_reconnect: bool = True,
    auto_dismiss_loading: bool = True,
    hud_overlay: bool = True,
    debug_menu: bool = False,
) -> Path:
    ini_path = game_dir / CONFIG_INI_NAME
    lines = [
        "[coop]",
        f"product_version = {EXPECTED_PRODUCT_VERSION}",
        f"transport = {transport}",
        f"role = {role}",
        f"port = {port}",
        f"target = {target}",
        f"bridge_port = {bridge_port}",
        f"session_password = {session_password}",
        f"partner_model = {partner_model}",
        f"saga_outfit = {int(saga_outfit)}",
        f"alan_outfit = {int(alan_outfit)}",
        f"auto_reconnect = {'true' if auto_reconnect else 'false'}",
        "tick_hz = 25",
        f"auto_dismiss_loading = {'true' if auto_dismiss_loading else 'false'}",
        f"hud_overlay = {'true' if hud_overlay else 'false'}",
        f"debug_menu = {'true' if debug_menu else 'false'}",
        "",
    ]
    ini_path.write_text("\n".join(lines), encoding="utf-8")
    return ini_path


def install_mod(
    game_dir: Path,
    build_dir: Path = BUILD_DIR,
    transport: str = "udp",
    role: str = "none",
    port: int = 27015,
    target: str = "127.0.0.1:27015",
    bridge_port: int = 39010,
    session_password: str = "",
    partner_model: str = "match",
    saga_outfit: int = 0,
    alan_outfit: int = 0,
    auto_reconnect: bool = True,
    auto_dismiss_loading: bool = True,
    hud_overlay: bool = True,
    debug_menu: bool = False,
) -> Dict[str, Any]:
    ver = verify_game_dir(game_dir)
    if not ver["ok"]:
        return ver

    loader_src = build_dir / "XInput1_4.dll"
    core_src = build_dir / "aw2_coop_core.dll"
    if not loader_src.exists() or not core_src.exists():
        return {
            "ok": False,
            "error": f"Compiled mod DLLs not found in {build_dir} (expected XInput1_4.dll and aw2_coop_core.dll)",
        }

    manifest_path = game_dir / MANIFEST_NAME
    existing_manifest: Dict[str, Any] = {}
    if manifest_path.exists():
        try:
            existing_manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        except Exception:
            existing_manifest = {}

    loader_dst = game_dir / "XInput1_4.dll"
    if loader_dst.exists() and not existing_manifest:
        # Check if it's already our loader by SHA-256
        if sha256_file(loader_dst) != sha256_file(loader_src):
            return {
                "ok": False,
                "error": f"Refusing to overwrite unknown existing {loader_dst} not tracked by {MANIFEST_NAME}",
            }

    deployed_files: Dict[str, str] = {}
    shutil.copy2(loader_src, loader_dst)
    deployed_files["XInput1_4.dll"] = sha256_file(loader_dst)

    core_dst = game_dir / "aw2_coop_core.dll"
    shutil.copy2(core_src, core_dst)
    deployed_files["aw2_coop_core.dll"] = sha256_file(core_dst)

    core_v2_src = build_dir / "aw2_coop_core_v2.dll"
    if core_v2_src.exists():
        core_v2_dst = game_dir / "aw2_coop_core_v2.dll"
        shutil.copy2(core_v2_src, core_v2_dst)
        deployed_files["aw2_coop_core_v2.dll"] = sha256_file(core_v2_dst)

    facts_src = REPO_ROOT / "local" / "known_global_facts.txt"
    if facts_src.exists():
        facts_dst = game_dir / "known_global_facts.txt"
        shutil.copy2(facts_src, facts_dst)
        deployed_files["known_global_facts.txt"] = sha256_file(facts_dst)

    ini_path = write_coop_ini(
        game_dir,
        transport=transport,
        role=role,
        port=port,
        target=target,
        bridge_port=bridge_port,
        session_password=session_password,
        partner_model=partner_model,
        saga_outfit=saga_outfit,
        alan_outfit=alan_outfit,
        auto_reconnect=auto_reconnect,
        auto_dismiss_loading=auto_dismiss_loading,
        hud_overlay=hud_overlay,
        debug_menu=debug_menu,
    )
    deployed_files[CONFIG_INI_NAME] = sha256_file(ini_path)

    created_steam_appid = bool(existing_manifest.get("created_steam_appid", False))
    steam_appid_path = game_dir / "steam_appid.txt"
    if transport == "steam":
        if not steam_appid_path.exists():
            steam_appid_path.write_text("480\n", encoding="utf-8")
            created_steam_appid = True
        if created_steam_appid:
            deployed_files["steam_appid.txt"] = sha256_file(steam_appid_path)
        steam_dll_src = REPO_ROOT / "local" / "steam_redist" / "steam_api64.dll"
        steam_dll_dst = game_dir / "steam_api64.dll"
        if steam_dll_src.exists():
            shutil.copy2(steam_dll_src, steam_dll_dst)
            deployed_files["steam_api64.dll"] = sha256_file(steam_dll_dst)

    manifest = {
        "mod": "alan-wake-2-coop",
        "target_product_version": EXPECTED_PRODUCT_VERSION,
        "target_exe_sha256": EXPECTED_EXE_SHA256,
        "installed_at_unix": int(time.time()),
        "transport": transport,
        "role": role,
        "port": port,
        "target": target,
        "bridge_port": bridge_port,
        "created_steam_appid": created_steam_appid,
        "deployed_files": deployed_files,
        "protected_dlls_before": ver["protected_dlls"],
    }
    manifest_path.write_text(json.dumps(manifest, indent=2), encoding="utf-8")

    # Verify protected third-party DLLs were not touched
    ver_after = verify_game_dir(game_dir)
    if ver_after["protected_dlls"] != ver["protected_dlls"]:
        return {
            "ok": False,
            "error": "Protected third-party DLL state changed unexpectedly during install!",
        }

    return {
        "ok": True,
        "game_dir": str(game_dir),
        "manifest_path": str(manifest_path),
        "deployed_files": deployed_files,
        "protected_dlls": ver_after["protected_dlls"],
    }


def uninstall_mod(game_dir: Path) -> Dict[str, Any]:
    if not game_dir.exists():
        return {"ok": False, "error": f"Game directory does not exist: {game_dir}"}

    manifest_path = game_dir / MANIFEST_NAME
    manifest: Dict[str, Any] = {}
    if manifest_path.exists():
        try:
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        except Exception:
            manifest = {}

    removed: List[str] = []
    for rel in MOD_RUNTIME_ARTIFACTS:
        p = game_dir / rel
        if p.exists() or p.is_symlink():
            p.unlink()
            removed.append(rel)

    for hot_file in game_dir.glob("aw2_coop_core_hot_*.dll"):
        hot_file.unlink()
        removed.append(hot_file.name)

    if manifest.get("created_steam_appid"):
        appid_file = game_dir / "steam_appid.txt"
        if appid_file.exists():
            appid_file.unlink()
            removed.append("steam_appid.txt")

    ver_after = verify_game_dir(game_dir)
    if not ver_after["ok"]:
        return ver_after

    before_prot = manifest.get("protected_dlls_before")
    if before_prot and ver_after["protected_dlls"] != before_prot:
        return {
            "ok": False,
            "error": "Protected third-party DLL hashes differ from pre-install manifest!",
            "before": before_prot,
            "after": ver_after["protected_dlls"],
        }

    return {
        "ok": True,
        "game_dir": str(game_dir),
        "removed_files": removed,
        "protected_dlls": ver_after["protected_dlls"],
        "exe_verified": True,
    }


def rpc_call(bridge_port: int, method: str, params: Optional[dict] = None, timeout_s: float = 3.0) -> Dict[str, Any]:
    req = {"jsonrpc": "2.0", "id": 1, "method": method, "params": params or {}}
    payload = (json.dumps(req) + "\n").encode("utf-8")
    with socket.create_connection(("127.0.0.1", bridge_port), timeout=timeout_s) as sock:
        sock.sendall(payload)
        buf = b""
        while b"\n" not in buf:
            chunk = sock.recv(65536)
            if not chunk:
                break
            buf += chunk
    line = buf.split(b"\n", 1)[0].decode("utf-8", errors="replace").strip()
    if not line:
        raise RuntimeError("Empty reply from bridge")
    return json.loads(line)


def rpc_exec_json(bridge_port: int, cmd: str, timeout_s: float = 3.0) -> Dict[str, Any]:
    """Run a core diag command through coopbridge (`exec`) and parse its JSON stdout."""
    resp = rpc_call(bridge_port, "exec", {"cmd": cmd, "timeout_ms": int(timeout_s * 1000)}, timeout_s=timeout_s + 1.0)
    if "error" in resp:
        raise RuntimeError(str(resp["error"]))
    res = resp.get("result") or {}
    out = res.get("out") if isinstance(res, dict) else None
    if isinstance(out, str) and out.strip():
        try:
            return json.loads(out)
        except Exception:
            return {"raw": out}
    return res if isinstance(res, dict) else {}


def status_mod(game_dir: Path, bridge_port: int = 39010) -> Dict[str, Any]:
    ver = verify_game_dir(game_dir)
    manifest_path = game_dir / MANIFEST_NAME
    installed = (game_dir / "XInput1_4.dll").exists() and (game_dir / "aw2_coop_core.dll").exists()
    manifest = None
    if manifest_path.exists():
        try:
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        except Exception:
            manifest = None

    bridge_status = None
    try:
        r1 = rpc_call(bridge_port, "status", timeout_s=1.0)
        r2 = rpc_call(bridge_port, "net.status", timeout_s=1.0)
        bridge_status = {
            "connected": True,
            "core": r1.get("result"),
            "net": r2.get("result"),
        }
    except Exception as e:
        bridge_status = {"connected": False, "reason": str(e)}

    return {
        "ok": ver["ok"],
        "verification": ver,
        "installed": installed,
        "manifest": manifest,
        "bridge": bridge_status,
    }


def _configure_and_connect_session(
    game_dir: Path,
    role: str,
    transport: str,
    port: int,
    target: str,
    bridge_port: int,
    no_launch: bool,
    session_password: str = "",
    partner_model: str = "match",
    saga_outfit: int = 0,
    alan_outfit: int = 0,
    auto_reconnect: bool = True,
    debug_menu: bool = False,
) -> Dict[str, Any]:
    inst = install_mod(
        game_dir=game_dir,
        transport=transport,
        role=role,
        port=port,
        target=target,
        bridge_port=bridge_port,
        session_password=session_password,
        partner_model=partner_model,
        saga_outfit=saga_outfit,
        alan_outfit=alan_outfit,
        auto_reconnect=auto_reconnect,
        debug_menu=debug_menu,
    )
    if not inst["ok"]:
        return inst

    bridge_online = False
    try:
        rpc_call(bridge_port, "ping", timeout_s=1.0)
        bridge_online = True
    except Exception:
        bridge_online = False

    launched_pid = None
    if not bridge_online and not no_launch:
        exe_path = game_dir / EXPECTED_EXE_NAME
        env = os.environ.copy()
        env["AW2_COOP_BRIDGE_PORT"] = str(bridge_port)
        proc = subprocess.Popen(
            [str(exe_path), "-window", "-res", "1280", "720"],
            cwd=str(game_dir),
            env=env,
        )
        launched_pid = proc.pid
        deadline = time.time() + 45.0
        while time.time() < deadline:
            try:
                rpc_call(bridge_port, "ping", timeout_s=1.0)
                bridge_online = True
                break
            except Exception:
                time.sleep(0.5)

    rpc_res = None
    if bridge_online:
        if role == "host":
            if transport == "steam":
                rpc_res = rpc_call(bridge_port, "net.host", {"transport": "steam", "lobby_id": target})
            else:
                rpc_res = rpc_call(bridge_port, "net.host", {"transport": "udp", "port": port})
        elif role == "client":
            if transport == "steam":
                rpc_res = rpc_call(bridge_port, "net.join", {"transport": "steam", "lobby_id": target})
            else:
                host_ip, _, host_port = target.rpartition(":")
                rpc_res = rpc_call(
                    bridge_port,
                    "net.join",
                    {"transport": "udp", "host": host_ip or "127.0.0.1", "port": int(host_port or port)},
                )

    return {
        "ok": True,
        "role": role,
        "transport": transport,
        "port": port,
        "target": target,
        "bridge_port": bridge_port,
        "bridge_online": bridge_online,
        "launched_pid": launched_pid,
        "rpc_result": rpc_res,
    }


def interactive_menu() -> int:
    print("=" * 72)
    print("  Alan Wake 2 Full-Campaign Online Co-op Launcher (Build 2026.2.3.0)")
    print("=" * 72)
    default_dir = str(REPO_ROOT / "test_game")
    game_dir_str = input(f"Game directory [{default_dir}]: ").strip() or default_dir
    game_dir = Path(game_dir_str)

    print("\nActions:")
    print("  1) Verify game executable & install co-op mod")
    print("  2) Host a Co-op Session (Direct UDP / LAN / Tailscale / Radmin)")
    print("  3) Join a Co-op Session (Direct UDP / LAN / Tailscale / Radmin)")
    print("  4) Host a Co-op Session (Steam Spacewar AppID 480 Relay)")
    print("  5) Join a Co-op Session (Steam Spacewar AppID 480 Relay)")
    print("  6) Check Status")
    print("  7) Uninstall Co-op Mod")
    choice = input("\nSelect option [1-7]: ").strip()

    if choice == "1":
        res = install_mod(game_dir)
    elif choice == "2":
        port = int(input("UDP Listen Port [27015]: ").strip() or "27015")
        res = _configure_and_connect_session(game_dir, "host", "udp", port, f"0.0.0.0:{port}", 39010, False)
    elif choice == "3":
        target = input("Host IP:Port [127.0.0.1:27015]: ").strip() or "127.0.0.1:27015"
        res = _configure_and_connect_session(game_dir, "client", "udp", 27015, target, 39011, False)
    elif choice == "4":
        lobby = input("Steam Lobby Hex ID [0x1097752435547001]: ").strip() or "0x1097752435547001"
        res = _configure_and_connect_session(game_dir, "host", "steam", 27015, lobby, 39010, False)
    elif choice == "5":
        lobby = input("Host Steam Lobby Hex ID [0x1097752435547001]: ").strip() or "0x1097752435547001"
        res = _configure_and_connect_session(game_dir, "client", "steam", 27015, lobby, 39011, False)
    elif choice == "6":
        res = status_mod(game_dir)
    elif choice == "7":
        res = uninstall_mod(game_dir)
    else:
        print("Invalid selection.")
        return 2

    print(json.dumps(res, indent=2))
    return 0 if res.get("ok") else 1


def main(argv: Optional[List[str]] = None) -> int:
    if argv is None and len(sys.argv) == 1:
        return interactive_menu()

    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_ver = sub.add_parser("verify", help="Verify AlanWake2.exe SHA-256 and third-party DLL compatibility")
    p_ver.add_argument("--game-dir", required=True)

    p_inst = sub.add_parser("install", help="Install XInput1_4.dll loader and aw2_coop_core.dll into game directory")
    p_inst.add_argument("--game-dir", required=True)
    p_inst.add_argument("--transport", choices=("udp", "steam"), default="udp")
    p_inst.add_argument("--role", choices=("none", "host", "client"), default="none")
    p_inst.add_argument("--port", type=int, default=27015)
    p_inst.add_argument("--target", default="127.0.0.1:27015")
    p_inst.add_argument("--bridge-port", type=int, default=39010)

    p_stat = sub.add_parser("status", help="Check mod installation and live in-game RPC bridge status")
    p_stat.add_argument("--game-dir", required=True)
    p_stat.add_argument("--bridge-port", type=int, default=39010)

    p_host = sub.add_parser("host", help="Configure and start hosting an Alan Wake 2 co-op session")
    p_host.add_argument("--game-dir", required=True)
    p_host.add_argument("--transport", choices=("udp", "steam"), default="udp")
    p_host.add_argument("--port", type=int, default=27015)
    p_host.add_argument("--lobby-id", default="0x1097752435547001")
    p_host.add_argument("--password", default="", help="Optional session password required for clients to join")
    p_host.add_argument("--partner-model", choices=("match", "crossover"), default="match")
    p_host.add_argument("--saga-outfit", type=int, default=0)
    p_host.add_argument("--alan-outfit", type=int, default=0)
    p_host.add_argument("--debug-menu", action="store_true")
    p_host.add_argument("--bridge-port", type=int, default=39010)
    p_host.add_argument("--no-launch", action="store_true", help="Do not auto-launch AlanWake2.exe if bridge is offline")

    p_join = sub.add_parser("join", help="Configure and join an Alan Wake 2 co-op session")
    p_join.add_argument("--game-dir", required=True)
    p_join.add_argument("--transport", choices=("udp", "steam"), default="udp")
    p_join.add_argument("--target", required=True, help="Host IP:Port (for udp) or Steam Lobby ID (for steam)")
    p_join.add_argument("--port", type=int, default=27015)
    p_join.add_argument("--password", default="", help="Session password matching the host")
    p_join.add_argument("--partner-model", choices=("match", "crossover"), default="match")
    p_join.add_argument("--saga-outfit", type=int, default=1)
    p_join.add_argument("--alan-outfit", type=int, default=1)
    p_join.add_argument("--no-auto-reconnect", action="store_true")
    p_join.add_argument("--debug-menu", action="store_true")
    p_join.add_argument("--bridge-port", type=int, default=39011)
    p_join.add_argument("--no-launch", action="store_true", help="Do not auto-launch AlanWake2.exe if bridge is offline")

    p_un = sub.add_parser("uninstall", help="Cleanly remove all co-op mod files and verify pre-install directory state")
    p_un.add_argument("--game-dir", required=True)

    args = ap.parse_args(argv)
    gdir = Path(args.game_dir)

    if args.cmd == "verify":
        res = verify_game_dir(gdir)
    elif args.cmd == "install":
        res = install_mod(
            gdir,
            transport=args.transport,
            role=args.role,
            port=args.port,
            target=args.target,
            bridge_port=args.bridge_port,
        )
    elif args.cmd == "status":
        res = status_mod(gdir, bridge_port=args.bridge_port)
    elif args.cmd == "host":
        target = args.lobby_id if args.transport == "steam" else f"0.0.0.0:{args.port}"
        res = _configure_and_connect_session(
            gdir,
            role="host",
            transport=args.transport,
            port=args.port,
            target=target,
            bridge_port=args.bridge_port,
            no_launch=args.no_launch,
            session_password=args.password,
            partner_model=args.partner_model,
            saga_outfit=args.saga_outfit,
            alan_outfit=args.alan_outfit,
            debug_menu=args.debug_menu,
        )
    elif args.cmd == "join":
        res = _configure_and_connect_session(
            gdir,
            role="client",
            transport=args.transport,
            port=args.port,
            target=args.target,
            bridge_port=args.bridge_port,
            no_launch=args.no_launch,
            session_password=args.password,
            partner_model=args.partner_model,
            saga_outfit=args.saga_outfit,
            alan_outfit=args.alan_outfit,
            auto_reconnect=not args.no_auto_reconnect,
            debug_menu=args.debug_menu,
        )
    elif args.cmd == "uninstall":
        res = uninstall_mod(gdir)
    else:
        return 2

    print(json.dumps(res, indent=2))
    return 0 if res.get("ok") else 1


if __name__ == "__main__":
    raise SystemExit(main())
