#!/usr/bin/env python3
r"""Two-Machine Live Co-op Verification: Host PC <-> Hyper-V GPU-P VM (AW2Coop-Client).

Verifies real cross-OS, cross-firewall, cross-NIC networking between:
  - Host PC (<HOST_GW_IP>) running AlanWake2.exe in .\test_game_host
  - Hyper-V VM (AW2Coop-Client, e.g. <VM_IP>) running AlanWake2.exe in C:\AW2Coop
    on partitioned AMD Radeon RX 9060 XT (GPU-PV) with read-only SMB asset symlinks.

Usage:
  python -u tools/run_vm_coop_test.py --check
  python -u tools/run_vm_coop_test.py --transport udp --port 27015
  python -u tools/run_vm_coop_test.py --transport steam --lobby-id 0x1097752435547001
"""
from __future__ import annotations

import argparse
import base64
import json
import math
import os
import socket
import subprocess
import sys
import time
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parents[1]
VM_ROOT = Path(os.environ.get("AW2_VM_ROOT", "local/vm"))
VM_STATUS_PATH = VM_ROOT / "vm_status.json"
REPORT_PATH = ROOT / "local" / "vm_coop_test_report.json"
SHOTS_DIR = ROOT / "local" / "playtest_screenshots"

sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "refs" / "coop-anything" / "tools" / "gameslot"))
sys.path.insert(0, str(ROOT / "refs" / "coop-anything" / "tools" / "bridge"))

import gameslot
from bridge_client import Bridge
import run_phase2_tests as p2
import run_phase3_tests as p3
import run_coop_playtest_screenshots as pt
import aw2_coop_launcher as launcher


class VmSsh:
    def __init__(self, vm_ip: str, user: str, key_path: str) -> None:
        self.vm_ip = vm_ip
        self.user = user
        self.key_path = key_path
        self.base_cmd = [
            "ssh.exe",
            "-i", key_path,
            "-o", "StrictHostKeyChecking=no",
            "-o", "UserKnownHostsFile=NUL",
            "-o", "LogLevel=ERROR",
            "-o", "BatchMode=yes",
            "-o", "ConnectTimeout=10",
            f"{user}@{vm_ip}",
        ]

    def run_ps(self, script: str, timeout_s: float = 90.0) -> subprocess.CompletedProcess:
        b64 = base64.b64encode(script.encode("utf-16-le")).decode("ascii")
        return subprocess.run(
            self.base_cmd + [f"powershell -NoProfile -EncodedCommand {b64}"],
            capture_output=True,
            text=True,
            timeout=timeout_s,
        )

    def run_py(self, py_code: str, stdin_bytes: Optional[bytes] = None, timeout_s: float = 90.0) -> subprocess.CompletedProcess:
        b64 = base64.b64encode(py_code.encode("utf-8")).decode("ascii")
        # Execute via python reading base64 from env/arg (no spaces or quotes that cmd splits)
        remote_cmd = f"python -c \"import base64;exec(base64.b64decode('{b64}'))\""
        # Avoid spaces inside cmd quoting by feeding script on stdin when stdin_bytes is None
        if stdin_bytes is None:
            return subprocess.run(
                self.base_cmd + ["python -"],
                input=py_code.encode("utf-8"),
                capture_output=True,
                timeout=timeout_s,
            )
        return subprocess.run(
            self.base_cmd + [remote_cmd],
            input=stdin_bytes,
            capture_output=True,
            timeout=timeout_s,
        )

    def push_file(self, local_src: Path, remote_dst: str) -> None:
        data = local_src.read_bytes()
        # Write via PowerShell receiving base64 over stdin (chunk-safe, zero cmd quoting issues)
        b64_data = base64.b64encode(data).decode("ascii")
        py_recv = (
            "import sys, base64, pathlib\n"
            f"p = pathlib.Path(r'{remote_dst}')\n"
            "p.parent.mkdir(parents=True, exist_ok=True)\n"
            "raw = base64.b64decode(sys.stdin.read().strip())\n"
            "p.write_bytes(raw)\n"
            "print('PUSH_OK', p, len(raw))\n"
        )
        # Feed script + payload together via a single python stdin call!
        combined = (
            "import base64, pathlib\n"
            f"p = pathlib.Path(r'{remote_dst}')\n"
            "p.parent.mkdir(parents=True, exist_ok=True)\n"
            f"raw = base64.b64decode('{b64_data}')\n"
            "p.write_bytes(raw)\n"
            "print('PUSH_OK', p, len(raw))\n"
        )
        r = subprocess.run(
            self.base_cmd + ["python -"],
            input=combined.encode("utf-8"),
            capture_output=True,
            timeout=60.0,
        )
        assert r.returncode == 0, f"push_file({local_src} -> {remote_dst}) failed: {r.stdout.decode(errors='ignore')} {r.stderr.decode(errors='ignore')}"
        print(" ", r.stdout.decode(errors="ignore").strip(), flush=True)

    def pull_file(self, remote_src: str, local_dst: Path) -> bool:
        py_send = (
            "import base64, pathlib, sys\n"
            f"p = pathlib.Path(r'{remote_src}')\n"
            "if not p.exists(): sys.exit(2)\n"
            "sys.stdout.write(base64.b64encode(p.read_bytes()).decode('ascii'))\n"
        )
        r = subprocess.run(
            self.base_cmd + ["python -"],
            input=py_send.encode("utf-8"),
            capture_output=True,
            timeout=60.0,
        )
        if r.returncode != 0:
            return False
        local_dst.parent.mkdir(parents=True, exist_ok=True)
        local_dst.write_bytes(base64.b64decode(r.stdout.strip()))
        return True

    def open_tunnel(self, remote_port: int) -> Tuple[subprocess.Popen, int]:
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            s.bind(("127.0.0.1", 0))
            local_port = s.getsockname()[1]
        proc = subprocess.Popen(
            [
                "ssh.exe",
                "-i", self.key_path,
                "-o", "StrictHostKeyChecking=no",
                "-o", "UserKnownHostsFile=NUL",
                "-o", "LogLevel=ERROR",
                "-o", "BatchMode=yes",
                "-o", "ExitOnForwardFailure=yes",
                "-N",
                "-L", f"127.0.0.1:{local_port}:127.0.0.1:{remote_port}",
                f"{self.user}@{self.vm_ip}",
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        # Wait until local forwarded TCP port accepts connections
        deadline = time.monotonic() + 15.0
        while time.monotonic() < deadline:
            if proc.poll() is not None:
                raise RuntimeError(f"SSH tunnel exited early with code {proc.returncode}")
            try:
                with socket.create_connection(("127.0.0.1", local_port), timeout=0.5):
                    return proc, local_port
            except OSError:
                time.sleep(0.2)
        proc.terminate()
        raise RuntimeError(f"SSH tunnel to {self.vm_ip}:{remote_port} did not open within 15s")


VM_CAPTURE_SCRIPT = r"""
import ctypes, ctypes.wintypes as w, sys
from pathlib import Path
from PIL import Image

out_path = Path(sys.argv[1])
user32 = ctypes.windll.user32
gdi32 = ctypes.windll.gdi32
user32.SetProcessDPIAware()

target_hwnd = None
def cb(hwnd, _):
    global target_hwnd
    if not user32.IsWindowVisible(hwnd):
        return True
    ln = user32.GetWindowTextLengthW(hwnd)
    if ln <= 0:
        return True
    buf = ctypes.create_unicode_buffer(ln + 1)
    user32.GetWindowTextW(hwnd, buf, ln + 1)
    if "alan wake 2" in buf.value.lower():
        r = w.RECT()
        user32.GetWindowRect(hwnd, ctypes.byref(r))
        if (r.right - r.left) >= 320 and (r.bottom - r.top) >= 200:
            target_hwnd = hwnd
            return False
    return True

WNDENUMPROC = ctypes.WINFUNCTYPE(ctypes.c_bool, w.HWND, w.LPARAM)
user32.EnumWindows(WNDENUMPROC(cb), 0)
if not target_hwnd:
    print("NO_AW2_WINDOW")
    sys.exit(2)

r = w.RECT()
user32.GetWindowRect(target_hwnd, ctypes.byref(r))
width, height = r.right - r.left, r.bottom - r.top

hdc_win = user32.GetWindowDC(target_hwnd)
hdc_mem = gdi32.CreateCompatibleDC(hdc_win)
hbmp = gdi32.CreateCompatibleBitmap(hdc_win, width, height)
gdi32.SelectObject(hdc_mem, hbmp)
# PW_RENDERFULLCONTENT = 2 captures DX12 swapchain windows cleanly!
ok = user32.PrintWindow(target_hwnd, hdc_mem, 2)
if not ok:
    gdi32.BitBlt(hdc_mem, 0, 0, width, height, hdc_win, 0, 0, 0x00CC0020)

class BITMAPINFOHEADER(ctypes.Structure):
    _fields_ = [
        ("biSize", w.DWORD), ("biWidth", w.LONG), ("biHeight", w.LONG),
        ("biPlanes", w.WORD), ("biBitCount", w.WORD), ("biCompression", w.DWORD),
        ("biSizeImage", w.DWORD), ("biXPelsPerMeter", w.LONG), ("biYPelsPerMeter", w.LONG),
        ("biClrUsed", w.DWORD), ("biClrImportant", w.DWORD),
    ]

bmi = BITMAPINFOHEADER()
bmi.biSize = ctypes.sizeof(BITMAPINFOHEADER)
bmi.biWidth = width
bmi.biHeight = -height
bmi.biPlanes = 1
bmi.biBitCount = 32
bmi.biCompression = 0

buf = ctypes.create_string_buffer(width * height * 4)
gdi32.GetDIBits(hdc_mem, hbmp, 0, height, buf, ctypes.byref(bmi), 0)
img = Image.frombuffer("RGB", (width, height), buf, "raw", "BGRX", 0, 1)
out_path.parent.mkdir(parents=True, exist_ok=True)
img.save(out_path)
gdi32.DeleteObject(hbmp)
gdi32.DeleteDC(hdc_mem)
user32.ReleaseDC(target_hwnd, hdc_win)
print(f"CAPTURED {width}x{height} -> {out_path}")
"""


def load_vm_status() -> Dict[str, Any]:
    assert VM_STATUS_PATH.exists(), f"Missing {VM_STATUS_PATH} — run <VM_ROOT>\\setup_aw2_vm.ps1 first!"
    return json.loads(VM_STATUS_PATH.read_text(encoding="utf-8-sig"))


def deploy_to_vm(vm: VmSsh) -> Dict[str, Any]:
    print("[vm] Deploying latest mod DLLs, known_global_facts.txt, and helpers to VM...", flush=True)
    vm.run_ps(r"""
$p = Get-Process -Name AlanWake2 -ErrorAction SilentlyContinue
if ($p) {
    Stop-Process -Name AlanWake2 -Force -ErrorAction SilentlyContinue
    for ($i = 0; $i -lt 20; $i++) {
        if (-not (Get-Process -Name AlanWake2 -ErrorAction SilentlyContinue)) { break }
        Start-Sleep -Milliseconds 300
    }
    Start-Sleep -Milliseconds 500
}
""")
    vm.push_file(ROOT / "build" / "bin" / "XInput1_4.dll", r"C:\AW2Coop\XInput1_4.dll")
    vm.push_file(ROOT / "build" / "bin" / "aw2_coop_core.dll", r"C:\AW2Coop\aw2_coop_core.dll")
    vm.push_file(ROOT / "local" / "known_global_facts.txt", r"C:\AW2Coop\known_global_facts.txt")
    vm.push_file(ROOT / "tools" / "aw2_coop_launcher.py", r"C:\AW2Coop\tools\aw2_coop_launcher.py")

    tmp_cap = VM_ROOT / "logs" / "vm_capture_tmp.py"
    tmp_cap.write_text(VM_CAPTURE_SCRIPT, encoding="utf-8")
    vm.push_file(tmp_cap, r"C:\AW2Coop\tools\vm_capture.py")

    chk = vm.run_ps(r"""
$q = (quser 2>&1) -join "`n"
$exp = (Get-Process explorer -ErrorAction SilentlyContinue | Select-Object -ExpandProperty SessionId) -join ","
$gpus = (Get-PnpDevice -Class Display -ErrorAction SilentlyContinue | ForEach-Object { "$($_.FriendlyName)=$($_.Status)" }) -join "; "
$ip = (Get-NetIPAddress -AddressFamily IPv4 | Where-Object { $_.IPAddress -notlike '127.*' -and $_.IPAddress -notlike '169.254.*' } | Select-Object -First 1).IPAddress
$gw = (Get-NetRoute -DestinationPrefix '0.0.0.0/0' -AddressFamily IPv4 | Sort-Object RouteMetric | Select-Object -First 1).NextHop
Write-Output ("VM_IP=" + $ip)
Write-Output ("HOST_GW=" + $gw)
Write-Output ("GPUS=" + $gpus)
Write-Output ("EXPLORER_SESSIONS=" + $exp)
Write-Output ("QUSER=" + ($q -replace "\r?\n", " | "))
""")
    info: Dict[str, str] = {}
    for line in chk.stdout.splitlines():
        if "=" in line and not line.startswith("<"):
            k, v = line.split("=", 1)
            info[k.strip()] = v.strip()
    print("  VM Check:", info, flush=True)
    return info


def launch_vm_aw2(
    vm: VmSsh,
    transport: str,
    target: str,
    port: int,
    use_session1: bool,
    session_password: str = "",
    partner_model: str = "match",
    saga_outfit: int = 1,
    alan_outfit: int = 1,
    auto_reconnect: bool = True,
    debug_menu: bool = False,
) -> Tuple[int, int]:
    """Write aw2_coop.ini inside VM and launch AlanWake2.exe; returns (pid, remote_bridge_port)."""
    ini_lines = [
        "[coop]",
        "product_version = 2026.2.3.0",
        f"transport = {transport}",
        "role = client",
        f"port = {port}",
        f"target = {target}",
        "bridge_port = 39011",
        f"session_password = {session_password}",
        f"partner_model = {partner_model}",
        f"saga_outfit = {int(saga_outfit)}",
        f"alan_outfit = {int(alan_outfit)}",
        f"auto_reconnect = {'true' if auto_reconnect else 'false'}",
        "tick_hz = 25",
        "auto_dismiss_loading = true",
        "hud_overlay = true",
        f"debug_menu = {'true' if debug_menu else 'false'}",
        "",
    ]
    tmp_ini = VM_ROOT / "logs" / "vm_aw2_coop.ini"
    tmp_ini.write_text("\n".join(ini_lines), encoding="utf-8")
    vm.push_file(tmp_ini, r"C:\AW2Coop\aw2_coop.ini")

    run_cmd = (
        "@echo off\r\n"
        "powershell.exe -NoProfile -ExecutionPolicy Bypass -File C:\\AW2Coop\\remount_share.ps1 > C:\\AW2Coop\\instance\\mount.log 2>&1\r\n"
        "set AW2_COOP_SLOT=1\r\n"
        "set AW2_COOP_INSTANCE_DIR=C:\\AW2Coop\\instance\r\n"
        "set LOCALAPPDATA=C:\\AW2Coop\\instance\\appdata_local\r\n"
        "set APPDATA=C:\\AW2Coop\\instance\\appdata_roaming\r\n"
        "cd /d C:\\AW2Coop\r\n"
        'start "" "C:\\AW2Coop\\AlanWake2.exe" '
        "-AUTH_LOGIN=unused -AUTH_PASSWORD=0c8814fca1c71b3738a02b639f3b2509 -AUTH_TYPE=exchangecode "
        "-epicapp=AlanWake2 -epicenv=Prod -EpicPortal -epicusername=HyperVClient -epicuserid=164099 -epiclocale=en "
        "-nomemcheck -window -res 960 540 -skipsplashscreen -skipvideos -skipcutscenes -skiploadingprompt -nodiskcheck\r\n"
    )
    tmp_cmd = VM_ROOT / "logs" / "vm_run_task.cmd"
    tmp_cmd.write_text(run_cmd, encoding="ascii")
    vm.push_file(tmp_cmd, r"C:\AW2Coop\run_task.cmd")

    launch_mode = "Start-ScheduledTask -TaskName AW2Coop-RunInDesktop" if use_session1 else "Start-Process cmd.exe -ArgumentList '/c','C:\\AW2Coop\\run_task.cmd' -WindowStyle Normal"
    ps = f"""
New-Item -ItemType Directory -Force -Path 'C:\\AW2Coop\\instance\\appdata_local','C:\\AW2Coop\\instance\\appdata_roaming' | Out-Null
Remove-Item 'C:\\AW2Coop\\instance\\bridge_endpoint.json','C:\\AW2Coop\\instance\\loader.log' -Force -ErrorAction SilentlyContinue
Stop-Process -Name AlanWake2 -Force -ErrorAction SilentlyContinue
{launch_mode}
$deadline = (Get-Date).AddSeconds(75)
while ((Get-Date) -lt $deadline) {{
    if (Test-Path 'C:\\AW2Coop\\instance\\bridge_endpoint.json') {{ break }}
    Start-Sleep -Seconds 2
}}
if (-not (Test-Path 'C:\\AW2Coop\\instance\\bridge_endpoint.json')) {{
    Write-Output "BRIDGE_MISSING"
    Get-Content 'C:\\AW2Coop\\instance\\mount.log' -ErrorAction SilentlyContinue
    Get-Content 'C:\\AW2Coop\\instance\\loader.log' -ErrorAction SilentlyContinue
    exit 1
}}
Write-Output ("BRIDGE_JSON=" + (Get-Content 'C:\\AW2Coop\\instance\\bridge_endpoint.json' -Raw).Trim())
"""
    r = vm.run_ps(ps, timeout_s=100.0)
    assert r.returncode == 0, f"Failed to launch AlanWake2.exe in VM:\n{r.stdout}\n{r.stderr}"
    for line in r.stdout.splitlines():
        if line.startswith("BRIDGE_JSON="):
            ep = json.loads(line.split("=", 1)[1])
            url = ep["endpoints"][0]
            rport = int(url.rsplit(":", 1)[1])
            print(f"  [VM] AlanWake2.exe booted! pid={ep['pid']} bridge_port={rport} (session1={use_session1})", flush=True)
            return int(ep["pid"]), rport
    raise RuntimeError(f"Could not parse BRIDGE_JSON from VM output:\n{r.stdout}")


def capture_vm_screenshot(vm: VmSsh, local_out: Path, use_session1: bool) -> bool:
    if use_session1:
        cap_cmd = '@echo off\r\npythonw C:\\AW2Coop\\tools\\vm_capture.py C:\\AW2Coop\\instance\\vm_shot.png > C:\\AW2Coop\\instance\\cap.log 2>&1\r\n'
        tmp_c = VM_ROOT / "logs" / "vm_cap_task.cmd"
        tmp_c.write_text(cap_cmd, encoding="ascii")
        vm.push_file(tmp_c, r"C:\AW2Coop\run_task.cmd")
        vm.run_ps(r"""
Remove-Item C:\AW2Coop\instance\vm_shot.png, C:\AW2Coop\instance\cap.log -Force -ErrorAction SilentlyContinue
Start-ScheduledTask -TaskName AW2Coop-RunInDesktop
for ($i=0; $i -lt 15; $i++) { if (Test-Path C:\AW2Coop\instance\vm_shot.png) { break }; Start-Sleep -Seconds 1 }
Get-Content C:\AW2Coop\instance\cap.log -ErrorAction SilentlyContinue
""")
    else:
        vm.run_ps(r"python C:\AW2Coop\tools\vm_capture.py C:\AW2Coop\instance\vm_shot.png")
    return vm.pull_file(r"C:\AW2Coop\instance\vm_shot.png", local_out)


def wait_menu_tolerant(bridge: Bridge, label: str, timeout_s: float = 240.0) -> dict:
    """Wait for Lua VM + Main Menu ready, tolerating -32001 main-thread stalls during cold SMB/GPU-PV startup."""
    deadline = time.monotonic() + timeout_s
    last_info = ""
    while time.monotonic() < deadline:
        try:
            _, lst = p3.exec_json(bridge, "lua.status", timeout_ms=8000)
            if lst.get("has_vm") and lst.get("offsets_verified"):
                ok_ld, ld, _ = p3.try_eval_luau(bridge, "return nl_game_loading()")
                if ok_ld and ld is False:
                    time.sleep(2.0)
                    return lst
                last_info = f"loading={ld}"
            else:
                last_info = f"has_vm={lst.get('has_vm')} offsets={lst.get('offsets_verified')}"
        except Exception as exc:
            msg = str(exc)
            if "-32001" in msg or "is the game loading" in msg or "timed out" in msg.lower() or "no reply" in msg.lower():
                last_info = "main-thread loading stall (-32001)"
                print(f"  [{label}] waiting for startup/Main Menu ({last_info})...", flush=True)
            else:
                raise
        time.sleep(2.0)
    raise AssertionError(f"Timed out after {timeout_s:.0f}s waiting for {label} Main Menu ({last_info})")


def stitch_side_by_side(host_png: Path, vm_png: Path, out_png: Path, label_h: str, label_c: str) -> None:
    ih = Image.open(host_png).convert("RGB")
    ic = Image.open(vm_png).convert("RGB")
    h = max(ih.height, ic.height)
    if ih.height != h:
        ih = ih.resize((int(ih.width * h / ih.height), h))
    if ic.height != h:
        ic = ic.resize((int(ic.width * h / ic.height), h))
    bar = 34
    canvas = Image.new("RGB", (ih.width + ic.width + 6, h + bar), (18, 18, 22))
    draw = ImageDraw.Draw(canvas)
    draw.text((12, 9), label_h, fill=(130, 235, 160))
    draw.text((ih.width + 18, 9), label_c, fill=(130, 200, 255))
    canvas.paste(ih, (0, bar))
    canvas.paste(ic, (ih.width + 6, bar))
    out_png.parent.mkdir(parents=True, exist_ok=True)
    canvas.save(out_png)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true", help="Only deploy latest files and verify VM SSH/Session 1/GPU")
    ap.add_argument("--transport", default="udp", choices=("udp", "steam"))
    ap.add_argument("--port", type=int, default=27015)
    ap.add_argument("--lobby-id", default="")
    args = ap.parse_args()

    st = load_vm_status()
    vm = VmSsh(st["vm_ip"], st["ssh_user"], st["ssh_key"])
    vm_info = deploy_to_vm(vm)

    # Refresh vm_status.json with verified SSH status
    st["ssh_verified"] = True
    st["ok"] = True
    st["vm_ip"] = vm_info.get("VM_IP") or st["vm_ip"]
    st["host_ip"] = vm_info.get("HOST_GW") or st["host_ip"]
    VM_STATUS_PATH.write_text(json.dumps(st, indent=2), encoding="utf-8")

    use_session1 = bool(vm_info.get("EXPLORER_SESSIONS", "").strip())
    print(f"[vm] Live Host={st['host_ip']} <-> VM={st['vm_ip']} | Session1 Desktop Active={use_session1}", flush=True)
    if args.check:
        return 0

    host_ip = st["host_ip"]
    vm_ip = st["vm_ip"]
    host_dir = ROOT / "test_game_host"
    p2.deploy_mod_to(host_dir)
    # Also ensure known_global_facts.txt is in test_game_host
    shutil_dst = host_dir / "known_global_facts.txt"
    shutil_dst.write_bytes((ROOT / "local" / "known_global_facts.txt").read_bytes())

    real_steam_dll = ROOT / "local" / "steam_redist" / "steam_api64.dll"
    if args.transport == "steam":
        assert real_steam_dll.exists(), f"Missing real Valve steam_api64.dll at {real_steam_dll}"
        # Deploy real official Valve steam_api64.dll + steam_appid.txt (480) to BOTH Host and VM
        (host_dir / "steam_api64.dll").write_bytes(real_steam_dll.read_bytes())
        (host_dir / "steam_appid.txt").write_text("480\n", encoding="ascii")
        vm.push_file(real_steam_dll, r"C:\AW2Coop\steam_api64.dll")
        tmp_appid = VM_ROOT / "logs" / "steam_appid_tmp.txt"
        tmp_appid.write_text("480\n", encoding="ascii")
        vm.push_file(tmp_appid, r"C:\AW2Coop\steam_appid.txt")
        # Remove any stale mock steam_api64.dll from instance dirs so the real Valve DLL next to AlanWake2.exe is loaded!
        stale_h = ROOT / "local" / "instances" / "vm_test_host" / "steam_api64.dll"
        if stale_h.exists():
            stale_h.unlink()
        vm.run_ps("Remove-Item C:\\AW2Coop\\instance\\steam_api64.dll -Force -ErrorAction SilentlyContinue")

    p2.verify_original_manifest("vm_coop_pre")
    owner = f"aw2_vm_coop_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=1, ttl=900, wait=20)
    inst_h = ROOT / "local" / "instances" / "vm_test_host"

    target = f"{host_ip}:{args.port}" if args.transport == "udp" else args.lobby_id
    launcher.write_coop_ini(host_dir, transport=args.transport, role="host", port=args.port, target=target)

    extra_fast = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes", "-skiploadingprompt", "-nodiskcheck"]
    proc_h = None
    tunnel_proc = None
    report: Dict[str, Any] = {"ok": False, "host_ip": host_ip, "vm_ip": vm_ip, "transport": args.transport, "checks": {}}
    report_out = ROOT / "local" / ("vm_steam_spacewar_report.json" if args.transport == "steam" else "vm_coop_test_report.json")

    try:
        print(f"\n[1/5] Launching Host AlanWake2.exe on Host PC ({args.transport.upper()})...", flush=True)
        proc_h = p2.launch_instance(host_dir, inst_h, slot=slots[0], owner=owner, username="HostPC", account_id="164088", extra_args=extra_fast)

        with p2.wait_bridge(inst_h / "bridge_endpoint.json", proc_h, timeout_s=100.0) as bh:
            lh0 = wait_menu_tolerant(bh, "HostPC", timeout_s=120.0)
            host_lobby_id = 0
            host_steam_id = 0
            if args.transport == "steam":
                print("  Waiting for Host PC to create real Valve Steam Spacewar (AppID 480) lobby...", flush=True)
                def check_host_lobby():
                    _, nh = p3.exec_json(bh, "net.status")
                    lid = int(nh.get("lobby_id", 0) or 0)
                    sid = int(nh.get("local_identity", 0) or 0)
                    return (lid > 0 and sid > 0), (lid, sid, nh)
                host_lobby_id, host_steam_id, nh_lob = pt.wait_until("Host real Steam Spacewar lobby creation", 30.0, 0.5, check_host_lobby)
                target = f"steam_lobby:{host_lobby_id}"
                print(f"  [OK] Host created REAL Steam Spacewar lobby! host_steam_id={host_steam_id} lobby={target}", flush=True)

            print(f"  Launching Client inside Hyper-V VM ({vm_ip}, target={target})...", flush=True)
            vm_pid, vm_bport = launch_vm_aw2(vm, args.transport, target, args.port, use_session1)
            tunnel_proc, local_fwd_port = vm.open_tunnel(vm_bport)

            with Bridge.connect(f"tcp://127.0.0.1:{local_fwd_port}", wait_s=30.0) as bc:
                lc0 = wait_menu_tolerant(bc, "HyperV-VM", timeout_s=240.0)
                print(f"  Both Main Menus ready! seeded_fact_keys: Host={lh0['seeded_fact_keys']} VM={lc0['seeded_fact_keys']}", flush=True)
                assert lh0["seeded_fact_keys"] >= 6000, f"Host seeded_fact_keys too low: {lh0['seeded_fact_keys']}"
                assert lc0["seeded_fact_keys"] >= 6000, f"VM seeded_fact_keys too low (portable facts check!): {lc0['seeded_fact_keys']}"
                report["checks"]["boot_and_portable_facts"] = {
                    "host_seeded_facts": lh0["seeded_fact_keys"],
                    "vm_seeded_facts": lc0["seeded_fact_keys"],
                    "vm_pid": vm_pid,
                    "vm_session1": use_session1,
                }

                print(f"\n[2/5] Waiting for real cross-machine {args.transport.upper()} handshake...", flush=True)
                def check_conn():
                    _, nh = p3.exec_json(bh, "net.status")
                    _, nc = p3.exec_json(bc, "net.status")
                    ok = (nc.get("welcome_received") is True and len(nh.get("connected_peers", [])) >= 1)
                    return ok, (nh, nc)

                nh_c, nc_c = pt.wait_until(f"real two-machine {args.transport.upper()} handshake", 45.0, 0.5, check_conn)
                if args.transport == "steam":
                    h_sid = int(nh_c.get("local_identity", 0) or 0)
                    c_sid = int(nc_c.get("local_identity", 0) or 0)
                    h_lob = int(nh_c.get("lobby_id", 0) or 0)
                    c_lob = int(nc_c.get("lobby_id", 0) or 0)
                    assert h_sid > 0 and c_sid > 0 and h_sid != c_sid, f"Expected two distinct real SteamIDs! host={h_sid} vm={c_sid}"
                    assert h_lob > 0 and h_lob == c_lob, f"Expected matching Steam lobby IDs! host={h_lob} vm={c_lob}"
                    print(
                        f"  [OK] REAL STEAM SPACEWAR RELAY CONNECTED! "
                        f"HostSteamID={h_sid} VMSteamID={c_sid} Lobby={h_lob} "
                        f"HostRX={nh_c['transport_stats']['packets_received']} VMRX={nc_c['transport_stats']['packets_received']}",
                        flush=True,
                    )
                else:
                    print(f"  [OK] Two-machine connected! Host peers={nh_c['connected_peers']} VM welcome={nc_c['welcome_received']}", flush=True)
                report["checks"]["two_machine_connect"] = {
                    "transport": args.transport,
                    "host_peers": nh_c["connected_peers"],
                    "vm_welcome": nc_c["welcome_received"],
                    "host_identity": nh_c.get("local_identity"),
                    "vm_identity": nc_c.get("local_identity"),
                    "host_lobby_id": nh_c.get("lobby_id"),
                    "vm_lobby_id": nc_c.get("lobby_id"),
                    "host_rx_pkts": nh_c["transport_stats"]["packets_received"],
                    "vm_rx_pkts": nc_c["transport_stats"]["packets_received"],
                    "host_session_accepts": nh_c["transport_stats"].get("session_requests_accepted", 0),
                }

                print("\n[3/5] Starting Cauldron Lake -> Bright Falls Daylight on Host; verifying VM Client AUTO-FOLLOWS across machines...", flush=True)
                _, sw = p3.exec_json(bh, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
                assert sw.get("ok"), f"start_world failed: {sw}"
                pt.wait_both_playable(bh, bc, expected_ep="cauldronlake", timeout_s=360.0)
                print("  [OK] Both Host PC & Hyper-V VM playable in Cauldron Lake!", flush=True)

                # Transition Host to Bright Falls Daylight
                for attempt in range(3):
                    ok_t, _, err_t = p3.try_eval_luau(
                        bh,
                        "nl_global_fact('missions/active_thread', 'return', 'persistent'); "
                        "nl_global_fact('missions/return', 12, 'persistent'); "
                        "nl_game_start_episode('brightfalls', 'jp_010_front_of_diner'); return true",
                    )
                    print(f"  [transition->brightfalls] attempt={attempt+1} ok={ok_t} err={err_t}", flush=True)
                    time.sleep(4.0)
                    try:
                        _, lh_chk = p3.exec_json(bh, "lua.status")
                        _, ph_chk = p3.exec_json(bh, "puppet.status")
                        if lh_chk.get("is_loading_level") or ph_chk.get("loading") or ph_chk.get("episode") == "brightfalls":
                            break
                    except Exception:
                        break
                ph, pc = pt.wait_both_playable(bh, bc, expected_ep="brightfalls", timeout_s=360.0)
                time.sleep(4.0)
                err_h = pt.dist3(ph["puppet_pos"], pc["local_pos"])
                err_c = pt.dist3(pc["puppet_pos"], ph["local_pos"])
                print(f"  [OK] Bright Falls synced across machines! puppets=({ph['puppet_label']},{pc['puppet_label']}) err=({err_h:.3f}m, {err_c:.3f}m)", flush=True)
                assert ph["puppet_bound"] and pc["puppet_bound"]
                assert not ph["puppet_hidden"] and not pc["puppet_hidden"]
                assert err_h < 1.5 and err_c < 1.5
                report["checks"]["brightfalls_auto_follow"] = {
                    "host_puppet": ph["puppet_label"],
                    "vm_puppet": pc["puppet_label"],
                    "err_host_m": round(err_h, 3),
                    "err_vm_m": round(err_c, 3),
                }

                print("\n[4/5] Verifying live cross-machine Smooth Locomotion, GlobalFact, and EntityFact sync...", flush=True)
                p3.try_eval_luau(
                    bh,
                    "local p=nl_player(); "
                    "nl_global_fact('coop_vm/two_machine_marker', 1337, 'persistent'); "
                    "nl_entity_fact(p, 'container_unlocked', true, 'persistent'); return true",
                )
                def check_facts():
                    okg, gval, _ = p3.try_eval_luau(bc, "return nl_global_fact('coop_vm/two_machine_marker')")
                    oke, eval_, _ = p3.try_eval_luau(bc, "local p=nl_player(); return p and nl_entity_fact(p, 'container_unlocked') or nil")
                    return (okg and gval == 1337.0 and oke and eval_ is True), (gval, eval_)

                gval, eval_ = pt.wait_until("VM native GlobalFact + EntityFact sync", 20.0, 0.5, check_facts)
                print(f"  [OK] Cross-machine native facts verified in VM! global={gval} entity_container_unlocked={eval_}", flush=True)

                # Real simulated walking on Host -> verify smooth locomotion on VM!
                _, pc0 = p3.exec_json(bc, "puppet.status")
                _, ph0 = p3.exec_json(bh, "puppet.status")
                sm0 = pc0.get("smooth_moves_applied", 0)
                tp0 = pc0.get("teleport_snaps_applied", 0)
                pt.sim_walk(bh, "KEY_W", 2.0)
                time.sleep(1.0)
                _, ph1 = p3.exec_json(bh, "puppet.status")
                _, pc1 = p3.exec_json(bc, "puppet.status")
                moved = pt.dist3(ph0["local_pos"], ph1["local_pos"])
                if moved < 0.5:
                    pt.sim_walk(bh, "KEY_S", 2.0)
                    time.sleep(1.0)
                    _, ph1 = p3.exec_json(bh, "puppet.status")
                    _, pc1 = p3.exec_json(bc, "puppet.status")
                    moved = pt.dist3(ph0["local_pos"], ph1["local_pos"])
                # Allow slower GPU-PV VM smooth locomotion up to 4.5s to finish converging
                for _ in range(10):
                    end_err = pt.dist3(pc1["puppet_pos"], ph1["local_pos"])
                    if end_err < 0.5:
                        break
                    time.sleep(0.45)
                    _, ph1 = p3.exec_json(bh, "puppet.status")
                    _, pc1 = p3.exec_json(bc, "puppet.status")
                sm_delta = pc1.get("smooth_moves_applied", 0) - sm0
                tp_delta = pc1.get("teleport_snaps_applied", 0) - tp0
                end_err = pt.dist3(pc1["puppet_pos"], ph1["local_pos"])
                print(f"  [OK] Cross-machine walking synced! host_moved={moved:.2f}m vm_smooth_moves={sm_delta} vm_tp_snaps={tp_delta} end_err={end_err:.3f}m", flush=True)
                assert moved > 0.4, f"Host barely moved: {moved}"
                assert sm_delta >= 5, f"VM smooth_moves too low: {sm_delta}"
                assert end_err < 0.5, f"VM puppet end error too high: {end_err}"

                _, nh_end = p3.exec_json(bh, "net.status")
                _, nc_end = p3.exec_json(bc, "net.status")
                report["checks"]["live_sync_and_locomotion"] = {
                    "vm_global_fact": gval,
                    "vm_entity_fact": eval_,
                    "host_walked_m": round(moved, 3),
                    "vm_smooth_moves_delta": sm_delta,
                    "vm_tp_snaps_delta": tp_delta,
                    "vm_end_err_m": round(end_err, 3),
                    "host_peer_timeouts": nh_end["transport_stats"]["peer_timeouts"],
                    "vm_peer_timeouts": nc_end["transport_stats"]["peer_timeouts"],
                    "host_total_rx_pkts": nh_end["transport_stats"]["packets_received"],
                    "vm_total_rx_pkts": nc_end["transport_stats"]["packets_received"],
                }

                print("\n[5/5] Capturing real side-by-side screenshots from Host PC & Hyper-V VM...", flush=True)
                # Frame Host & VM on the sunlit Bright Falls Deerfest crosswalk face-to-face!
                import math
                for _ in range(12):
                    _, p_a = p3.exec_json(bh, "puppet.status")
                    pt.sim_walk(bh, "KEY_W", 0.25)
                    _, p_b = p3.exec_json(bh, "puppet.status")
                    hfx = float(p_b["local_pos"]["x"]) - float(p_a["local_pos"]["x"])
                    hfz = float(p_b["local_pos"]["z"]) - float(p_a["local_pos"]["z"])
                    hlen = math.hypot(hfx, hfz)
                    if hlen > 0.04:
                        hfx /= hlen
                        hfz /= hlen
                        dot = hfx * 0.37 + hfz * (-0.93)
                        if dot > 0.85:
                            break
                        cross = hfx * (-0.93) - hfz * 0.37
                        amt = 110.0 if dot < 0.0 else 50.0
                        sign = 1.0 if cross > 0.0 else -1.0
                        p3.try_eval_luau(
                            bh,
                            f"nl_input_simulate_focus(true); nl_input_pc_mode(true); "
                            f"for i=1,4 do pcall(nl_input_simulate_press, 'MOUSE_DELTA_X', {sign * amt:.1f}); end; return true",
                        )
                        time.sleep(0.06)
                    else:
                        p3.try_eval_luau(
                            bh,
                            "nl_input_simulate_focus(true); nl_input_pc_mode(true); "
                            "for i=1,4 do pcall(nl_input_simulate_press, 'MOUSE_DELTA_X', 110.0); end; return true",
                        )
                        time.sleep(0.06)
                _, ph_w0 = p3.exec_json(bh, "puppet.status")
                pt.sim_walk(bh, "KEY_W", 0.75)
                time.sleep(0.3)
                _, ph_w1 = p3.exec_json(bh, "puppet.status")
                cfx = float(ph_w1["local_pos"]["x"]) - float(ph_w0["local_pos"]["x"])
                cfz = float(ph_w1["local_pos"]["z"]) - float(ph_w0["local_pos"]["z"])
                cflen = math.hypot(cfx, cfz) or 1.0
                cfx /= cflen
                cfz /= cflen
                crx, crz = cfz, -cfx
                p2pos = ph_w1["local_pos"]
                tx = float(p2pos["x"]) + cfx * 2.7 + crx * 0.75
                ty = float(p2pos["y"]) + 0.06
                tz = float(p2pos["z"]) + cfz * 2.7 + crz * 0.75
                p3.exec_json(bc, f"puppet.teleport_local {tx:.3f} {ty:.3f} {tz:.3f}")
                for _ in range(10):
                    _, pc_a = p3.exec_json(bc, "puppet.status")
                    pt.sim_walk(bc, "KEY_W", 0.15)
                    _, pc_b = p3.exec_json(bc, "puppet.status")
                    dfx = float(pc_b["local_pos"]["x"]) - float(pc_a["local_pos"]["x"])
                    dfz = float(pc_b["local_pos"]["z"]) - float(pc_a["local_pos"]["z"])
                    dlen = math.hypot(dfx, dfz)
                    p3.exec_json(bc, f"puppet.teleport_local {tx:.3f} {ty:.3f} {tz:.3f}")
                    if dlen > 0.02:
                        dfx /= dlen
                        dfz /= dlen
                        dot = dfx * (-cfx) + dfz * (-cfz)
                        if dot > 0.80:
                            break
                        cross = dfx * (-cfz) - dfz * (-cfx)
                        amt = 110.0 if dot < 0.0 else 50.0
                        sign = 1.0 if cross > 0.0 else -1.0
                        p3.try_eval_luau(
                            bc,
                            f"nl_input_simulate_focus(true); nl_input_pc_mode(true); "
                            f"for i=1,4 do pcall(nl_input_simulate_press, 'MOUSE_DELTA_X', {sign * amt:.1f}); end; return true",
                        )
                        time.sleep(0.06)
                time.sleep(1.5)

                stem = "vm_steam_spacewar" if args.transport == "steam" else "vm_two_machine"
                host_shot = SHOTS_DIR / f"{stem}_host.png"
                vm_shot = SHOTS_DIR / f"{stem}_client.png"
                sbs_shot = SHOTS_DIR / f"{stem}_sidebyside.png"
                hwnd_h = pt.find_aw2_hwnd(proc_h.pid)
                if hwnd_h:
                    pt.capture_window_img(hwnd_h).save(host_shot)
                vm_cap_ok = capture_vm_screenshot(vm, vm_shot, use_session1)
                if host_shot.exists() and vm_cap_ok and vm_shot.exists():
                    if args.transport == "steam":
                        lbl_h = f"HOST PC (Steam Spacewar 480) — Bright Falls Co-op"
                        lbl_c = f"HYPER-V VM (Steam Spacewar 480, RX 9060 XT) — Co-op Client"
                    else:
                        lbl_h = f"HOST PC ({host_ip}) — Bright Falls Co-op"
                        lbl_c = f"HYPER-V GPU-P VM ({vm_ip}, RX 9060 XT) — Co-op Client"
                    stitch_side_by_side(host_shot, vm_shot, sbs_shot, lbl_h, lbl_c)
                    report["screenshots"] = {
                        "host": str(host_shot),
                        "vm": str(vm_shot),
                        "sidebyside": str(sbs_shot),
                    }
                    print(f"  [OK] Side-by-side two-machine screenshot saved: {sbs_shot}", flush=True)
                else:
                    print(f"  [WARN] Screenshot partial: host={host_shot.exists()} vm={vm_cap_ok}", flush=True)

                report["ok"] = True
                report_out.write_text(json.dumps(report, indent=2), encoding="utf-8")
                print(f"\n=== TWO-MACHINE HOST <-> HYPER-V VM ({args.transport.upper()}) CO-OP TEST: PASSED! ===", flush=True)
                print(f"Report: {report_out}", flush=True)
                return 0
    finally:
        if tunnel_proc and tunnel_proc.poll() is None:
            tunnel_proc.terminate()
        p2.stop_proc(proc_h)
        try:
            vm.run_ps("Stop-Process -Name AlanWake2 -Force -ErrorAction SilentlyContinue; Remove-Item C:\\AW2Coop\\aw2_coop.ini -Force -ErrorAction SilentlyContinue")
        except Exception:
            pass
        for fname in ("aw2_coop.ini", "steam_api64.dll", "steam_appid.txt"):
            fp = host_dir / fname
            if fp.exists():
                fp.unlink()
        gameslot.release(owner=owner)
        p2.verify_original_manifest("vm_coop_post")


if __name__ == "__main__":
    raise SystemExit(main())
