#!/usr/bin/env python3
"""Automated Phase 2 Verification Suite (Gates 2A-2E) for Alan Wake 2 Co-op.

Tests:
  2A: Isolated junction disk budget (< 200 MB copied) + original install/save SHA-256 integrity.
  2B: Single-instance boot WITH OptiScaler (dxgi.dll) + scskiller (d3d12.dll) + version.dll,
      isolated AppData/saves, cmdline patch, LooseFileHook, and main-thread RPC bridge checks.
  2C: Live hot-reload DLL swap (v1 -> v2) inside the running AlanWake2.exe process.
  2D: Simultaneous dual-instance boot via gameslot (host + client) with RAM/VRAM telemetry.
  2E: Mutation checks verifying our main-thread and state-preservation assertions fail when broken.
"""

from __future__ import annotations

import argparse
import ctypes
from ctypes import wintypes
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GAMESLOT_DIR = ROOT / "local" / "gameslot"
GAMESLOT_CFG = GAMESLOT_DIR / "gameslot_config.json"
GAMESLOT_DIR.mkdir(parents=True, exist_ok=True)
GAMESLOT_CFG.write_text(
    json.dumps({"slots": 2, "min_free_gb": 3.0, "process_name": "AlanWake2.exe"}),
    encoding="utf-8",
)
os.environ["GAMESLOT_DIR"] = str(GAMESLOT_DIR)

COOP_TOOLS = ROOT / "refs" / "coop-anything" / "tools"
sys.path.insert(0, str(COOP_TOOLS / "bridge"))
sys.path.insert(0, str(COOP_TOOLS / "gameslot"))
sys.path.insert(0, str(ROOT / "tools"))

from bridge_client import Bridge  # type: ignore
import gameslot  # type: ignore
import setup_test_game  # type: ignore

ORIG_GAME_DIR = Path(os.environ.get("AW2_GAME_DIR", r"C:\Program Files\Epic Games\AlanWake2"))
ORIG_SAVE_DIR = Path(os.environ["LOCALAPPDATA"]) / "Remedy" / "AlanWake2"
MANIFEST_PATH = ROOT / "local" / "original_manifest.json"

BUILD_V1_BIN = ROOT / "build" / "bin"
BUILD_V2_CORE = ROOT / "build_v2" / "bin" / "aw2_coop_core.dll"
HOTRELOAD_PY = COOP_TOOLS / "hotreload" / "hotreload.py"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(1024 * 1024):
            h.update(chunk)
    return h.hexdigest().upper()


def verify_original_manifest(label: str) -> None:
    manifest = json.loads(MANIFEST_PATH.read_text(encoding="utf-8"))
    # Check game root files exact match
    cur_root = sorted(e.name for e in os.scandir(ORIG_GAME_DIR) if e.is_file())
    exp_root = sorted(manifest["game_root"].keys())
    if cur_root != exp_root:
        raise AssertionError(f"[{label}] Original game root file set changed: diff={set(cur_root)^set(exp_root)}")
    for name, info in manifest["game_root"].items():
        p = ORIG_GAME_DIR / name
        st = p.stat()
        if st.st_size != info["size"] or st.st_mtime_ns != info["mtime_ns"]:
            # Double check sha256 if mtime differed
            digest = sha256_file(p)
            if digest != info["sha256"]:
                raise AssertionError(f"[{label}] Original file modified: {p}")

    # Check %LOCALAPPDATA%\Remedy\AlanWake2 saves/configs
    cur_saves = {}
    if ORIG_SAVE_DIR.exists():
        for dp, _, fns in os.walk(ORIG_SAVE_DIR):
            for fn in fns:
                fp = Path(dp) / fn
                rel = os.path.relpath(fp, ORIG_SAVE_DIR)
                st = fp.stat()
                cur_saves[rel] = (st.st_size, st.st_mtime_ns)
    exp_saves = manifest["appdata_saves"]
    if set(cur_saves.keys()) != set(exp_saves.keys()):
        raise AssertionError(f"[{label}] Original AppData save files changed: {set(cur_saves)^set(exp_saves)}")
    for rel, (sz, mt) in cur_saves.items():
        info = exp_saves[rel]
        if sz != info["size"] or mt != info["mtime_ns"]:
            digest = sha256_file(ORIG_SAVE_DIR / rel)
            if digest != info["sha256"]:
                raise AssertionError(f"[{label}] Original save modified: {ORIG_SAVE_DIR / rel}")
    print(f"[OK] Original install & save manifest intact ({label})")


def deploy_mod_to(game_dir: Path) -> None:
    stale_ver = game_dir / "version.dll"
    if stale_ver.exists():
        stale_ver.unlink()
    for fname in ("XInput1_4.dll", "aw2_coop_core.dll"):
        src = BUILD_V1_BIN / fname
        if not src.is_file():
            raise FileNotFoundError(f"Missing built binary: {src}")
        shutil.copy2(src, game_dir / fname)


def get_window_rects_for_pid(pid: int) -> list[dict]:
    wins = []
    EnumWindowsProc = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

    def cb(hwnd, _):
        if not ctypes.windll.user32.IsWindowVisible(hwnd):
            return True
        wpid = wintypes.DWORD()
        ctypes.windll.user32.GetWindowThreadProcessId(hwnd, ctypes.byref(wpid))
        if wpid.value == pid:
            r = wintypes.RECT()
            ctypes.windll.user32.GetWindowRect(hwnd, ctypes.byref(r))
            title = ctypes.create_unicode_buffer(256)
            ctypes.windll.user32.GetWindowTextW(hwnd, title, 256)
            wins.append(
                {
                    "title": title.value,
                    "w": r.right - r.left,
                    "h": r.bottom - r.top,
                }
            )
        return True

    ctypes.windll.user32.EnumWindows(EnumWindowsProc(cb), 0)
    return wins


def get_proc_working_set_mb(pid: int) -> float:
    class PROCESS_MEMORY_COUNTERS_EX(ctypes.Structure):
        _fields_ = [
            ("cb", wintypes.DWORD),
            ("PageFaultCount", wintypes.DWORD),
            ("PeakWorkingSetSize", ctypes.c_size_t),
            ("WorkingSetSize", ctypes.c_size_t),
            ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
            ("QuotaPagedPoolUsage", ctypes.c_size_t),
            ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
            ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
            ("PagefileUsage", ctypes.c_size_t),
            ("PeakPagefileUsage", ctypes.c_size_t),
            ("PrivateUsage", ctypes.c_size_t),
        ]

    h = ctypes.windll.kernel32.OpenProcess(0x0400 | 0x0010, False, pid)
    if not h:
        return -1.0
    try:
        pmc = PROCESS_MEMORY_COUNTERS_EX()
        pmc.cb = ctypes.sizeof(pmc)
        if ctypes.windll.psapi.GetProcessMemoryInfo(h, ctypes.byref(pmc), pmc.cb):
            return round(pmc.WorkingSetSize / (1024 * 1024), 1)
    finally:
        ctypes.windll.kernel32.CloseHandle(h)
    return -1.0


def launch_instance(
    game_dir: Path,
    instance_dir: Path,
    slot: int,
    owner: str,
    username: str,
    account_id: str,
    extra_env: dict[str, str] | None = None,
    extra_args: list[str] | None = None,
) -> subprocess.Popen:
    for stale in ("bridge_endpoint.json", "loader.log"):
        p = instance_dir / stale
        if p.exists():
            p.unlink()

    env = dict(os.environ)
    env["AW2_COOP_INSTANCE_DIR"] = str(instance_dir)
    env["AW2_COOP_SLOT"] = str(slot)
    env.setdefault("AW2_COOP_SILENT_WINDOW", "1")
    env["LOCALAPPDATA"] = str(instance_dir / "appdata_local")
    env["APPDATA"] = str(instance_dir / "appdata_roaming")
    if extra_env:
        env.update(extra_env)

    exe = game_dir / "AlanWake2.exe"
    argv = [
        str(exe),
        "-AUTH_LOGIN=unused",
        "-AUTH_PASSWORD=0c8814fca1c71b3738a02b639f3b2509",
        "-AUTH_TYPE=exchangecode",
        "-epicapp=AlanWake2",
        "-epicenv=Prod",
        "-EpicPortal",
        f"-epicusername={username}",
        f"-epicuserid={account_id}",
        "-epiclocale=en",
        "-consolewindow",
        "-window",
        "-res",
        "800",
        "450",
    ]
    if extra_args:
        argv.extend(extra_args)

    si = subprocess.STARTUPINFO()
    si.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    si.wShowWindow = 4  # SW_SHOWNOACTIVATE — never steal foreground focus

    proc = subprocess.Popen(
        argv,
        cwd=str(game_dir),
        env=env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        startupinfo=si,
    )
    gameslot.register_pid(owner=owner, pid=proc.pid)

    if os.environ.get("AW2_COOP_SILENT_WINDOW", "1") != "0":
        import threading

        def _delete_taskbar_tab(hwnd: int) -> None:
            # Removing the taskbar button requires ITaskbarList::DeleteTab;
            # WS_EX_TOOLWINDOW alone does NOT remove a button that already exists.
            # Previous version silently failed (no CoInitialize + wrong GUID marshalling).
            try:
                import uuid as _uuid

                ole32 = ctypes.windll.ole32
                try:
                    ole32.CoInitializeEx(None, 0x2)  # COINIT_APARTMENTTHREADED
                except Exception:
                    pass

                class _GUID(ctypes.Structure):
                    _fields_ = [
                        ("Data1", ctypes.c_uint32),
                        ("Data2", ctypes.c_uint16),
                        ("Data3", ctypes.c_uint16),
                        ("Data4", ctypes.c_ubyte * 8),
                    ]

                def _to_guid(u: "_uuid.UUID") -> "_GUID":
                    b = u.bytes_le
                    return _GUID(
                        int.from_bytes(b[0:4], "little"),
                        int.from_bytes(b[4:6], "little"),
                        int.from_bytes(b[6:8], "little"),
                        (ctypes.c_ubyte * 8).from_buffer_copy(b[8:16]),
                    )

                CLSID_TaskbarList = _to_guid(_uuid.UUID("{56FDF344-FD6D-11d0-958A-006097C9A090}"))
                IID_ITaskbarList = _to_guid(_uuid.UUID("{56FDF342-FD6D-11d0-958A-006097C9A090}"))
                ole32.CoCreateInstance.argtypes = [
                    ctypes.POINTER(_GUID), ctypes.c_void_p, ctypes.c_uint32,
                    ctypes.POINTER(_GUID), ctypes.POINTER(ctypes.c_void_p),
                ]
                ole32.CoCreateInstance.restype = ctypes.c_long
                ppv = ctypes.c_void_p()
                hr = ole32.CoCreateInstance(
                    ctypes.byref(CLSID_TaskbarList), None, 1,
                    ctypes.byref(IID_ITaskbarList), ctypes.byref(ppv),
                )
                if hr != 0 or not ppv.value:
                    return
                # ITaskbarList vtable: 0 QueryInterface, 1 AddRef, 2 Release,
                # 3 HrInit, 4 AddTab, 5 DeleteTab, 6 ActivateTab, 7 SetActiveAlt
                import ctypes as _ct

                class _Vtbl(_ct.Structure):
                    _fields_ = [("fns", _ct.c_void_p * 8)]

                class _Obj(_ct.Structure):
                    _fields_ = [("lpVtbl", _ct.POINTER(_Vtbl))]

                obj = _ct.cast(ppv.value, _ct.POINTER(_Obj))
                FUNCTYPE = _ct.WINFUNCTYPE(_ct.c_long, _ct.c_void_p, wintypes.HWND)
                try:
                    hr_init = FUNCTYPE(obj.contents.lpVtbl.contents.fns[3])
                    hr_init(ppv.value, None)
                except Exception:
                    pass
                try:
                    delete_tab = FUNCTYPE(obj.contents.lpVtbl.contents.fns[5])
                    delete_tab(ppv.value, hwnd)
                except Exception:
                    pass
                try:
                    release = _ct.WINFUNCTYPE(_ct.c_ulong, _ct.c_void_p)(obj.contents.lpVtbl.contents.fns[2])
                    release(ppv.value)
                except Exception:
                    pass
            except Exception:
                pass

        def _cloak_window(target_pid: int) -> None:
            u32 = ctypes.windll.user32
            GWL_EXSTYLE = -20
            WS_EX_TOOLWINDOW = 0x00000080
            WS_EX_NOACTIVATE = 0x08000000
            WS_EX_APPWINDOW = 0x00040000
            HWND_BOTTOM = 1
            SW_HIDE = 0
            SW_SHOWNOACTIVATE = 4
            SWP_NOSIZE = 0x0001
            SWP_NOACTIVATE = 0x0010
            SWP_FRAMECHANGED = 0x0020
            WNDENUMPROC = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
            # Persistent for the whole process lifetime: the game recreates /
            # restyles windows on level loads, which would otherwise re-add a
            # taskbar button or pop back on-monitor. Tight 30ms loop for the
            # first 10s so the button never gets a chance to appear, then 250ms.
            # NOTE: only SW_HIDE / SW_SHOWNOACTIVATE are used here — never
            # SW_RESTORE / SW_SHOW / SetForegroundWindow / BringWindowToTop.
            t0 = time.monotonic()
            while proc.poll() is None:
                found: list[int] = []

                def _cb(hwnd, _lp):
                    pid = wintypes.DWORD(0)
                    u32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
                    if pid.value != target_pid:
                        return True
                    ln = u32.GetWindowTextLengthW(hwnd)
                    if ln <= 0:
                        return True
                    buf = ctypes.create_unicode_buffer(ln + 1)
                    u32.GetWindowTextW(hwnd, buf, ln + 1)
                    title = buf.value or ""
                    if ("Alan Wake" not in title and "AW2Coop" not in title
                            and "Game console" not in title):
                        return True
                    found.append(hwnd)
                    return True

                u32.EnumWindows(WNDENUMPROC(_cb), 0)
                for hwnd in found:
                    try:
                        ex = u32.GetWindowLongW(hwnd, GWL_EXSTYLE)
                        need_style = (ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) != (
                            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE) or (ex & WS_EX_APPWINDOW) != 0
                        if need_style:
                            # Hide -> restyle -> off-monitor -> show-without-activate.
                            # Required: a visible window keeps its taskbar button
                            # even after adding WS_EX_TOOLWINDOW.
                            u32.ShowWindow(hwnd, SW_HIDE)
                            u32.SetWindowLongW(
                                hwnd, GWL_EXSTYLE,
                                (ex | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE) & ~WS_EX_APPWINDOW,
                            )
                            u32.SetWindowPos(
                                hwnd, HWND_BOTTOM, 4800, 2800, 0, 0,
                                SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED,
                            )
                            u32.ShowWindow(hwnd, SW_SHOWNOACTIVATE)
                        else:
                            # Move off-monitor at HWND_BOTTOM so DX12 keeps rendering for PrintWindow
                            # while remaining 100% invisible on the user's desktop and taskbar!
                            u32.SetWindowPos(
                                hwnd, HWND_BOTTOM, 4800, 2800, 0, 0,
                                SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED,
                            )
                        _delete_taskbar_tab(hwnd)
                    except Exception:
                        pass
                time.sleep(0.03 if (time.monotonic() - t0) < 10.0 else 0.25)

        threading.Thread(target=_cloak_window, args=(proc.pid,), daemon=True).start()

        # A cloaked/off-monitor DX12 game can still call ClipCursor() and trap the
        # user's mouse in the off-screen window rect. Keep the shared cursor clip
        # released for the whole lifetime of the invisible test instance. This is a
        # test-launch-only behavior; the normal game/mod is untouched.
        def _keep_cursor_free(target_pid: int) -> None:
            u32 = ctypes.windll.user32
            while proc.poll() is None:
                try:
                    u32.ClipCursor(None)
                except Exception:
                    pass
                time.sleep(0.01)

        threading.Thread(target=_keep_cursor_free, args=(proc.pid,), daemon=True).start()

    return proc


def stop_proc(proc: subprocess.Popen | None) -> None:
    if not proc:
        return
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=8)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=5)


def wait_bridge(endpoint_file: Path, proc: subprocess.Popen, timeout_s: float = 75.0) -> Bridge:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"AlanWake2.exe exited early with code {proc.returncode}")
        if endpoint_file.is_file():
            try:
                data = json.loads(endpoint_file.read_text(encoding="utf-8"))
                eps = data.get("endpoints") or []
                if eps:
                    return Bridge.connect(eps[0], wait_s=15.0)
            except Exception:
                pass
        time.sleep(0.25)
    raise TimeoutError(f"Timed out waiting for bridge endpoint {endpoint_file}")


def wait_frames(bridge: Bridge, min_frames: int, timeout_s: float = 60.0) -> dict:
    deadline = time.monotonic() + timeout_s
    last_state = {}
    while time.monotonic() < deadline:
        last_state = bridge.state()
        fc = last_state.get("core", {}).get("frame_counter", 0)
        if fc >= min_frames:
            return last_state
        time.sleep(0.25)
    raise TimeoutError(f"Timed out waiting for frame_counter >= {min_frames}; last={last_state}")


def acquire_slots(owner: str, slots: int = 1, ttl: int = 600, wait: int = 15) -> list[int]:
    deadline = time.time() + wait
    ticket = time.time()
    while True:
        ok, got, info = gameslot.try_acquire(owner=owner, ttl=ttl, want=slots, ticket=ticket)
        if ok:
            return got
        if time.time() >= deadline:
            raise RuntimeError(f"gameslot busy for owner={owner}: {info}")
        time.sleep(0.25)


def dump_busy_thread_diag(pid: int, tid: int) -> None:
    """Failure-only helper: suspend target thread briefly and log StartAddress + StackWalk64 frames."""
    if not tid:
        return
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    nt = ctypes.WinDLL("ntdll")
    dbg = ctypes.WinDLL("dbghelp", use_last_error=True)
    psapi = ctypes.WinDLL("psapi", use_last_error=True)

    class MODULEINFO(ctypes.Structure):
        _fields_ = [("lpBaseOfDll", ctypes.c_void_p), ("SizeOfImage", wintypes.DWORD), ("EntryPoint", ctypes.c_void_p)]

    class ADDRESS64(ctypes.Structure):
        _fields_ = [("Offset", ctypes.c_uint64), ("Segment", wintypes.WORD), ("Mode", wintypes.DWORD)]

    class KDHELP64(ctypes.Structure):
        _fields_ = [
            ("Thread", ctypes.c_uint64), ("ThCallbackStack", wintypes.DWORD), ("ThCallbackBStore", wintypes.DWORD),
            ("NextCallback", wintypes.DWORD), ("FramePointer", wintypes.DWORD), ("KiCallUserMode", ctypes.c_uint64),
            ("KeUserCallbackDispatcher", wintypes.c_uint64), ("SystemRangeStart", wintypes.DWORD64 if hasattr(wintypes, "DWORD64") else ctypes.c_uint64),
            ("KiUserExceptionDispatcher", ctypes.c_uint64), ("StackBase", ctypes.c_uint64), ("StackLimit", ctypes.c_uint64),
            ("BuildVersion", wintypes.DWORD), ("RetpolineStubFunctionTableSize", wintypes.DWORD),
            ("RetpolineStubFunctionTable", ctypes.c_uint64), ("RetpolineStubOffset", wintypes.DWORD),
            ("RetpolineStubSize", wintypes.DWORD), ("Reserved0", ctypes.c_uint64 * 2),
        ]

    class STACKFRAME64(ctypes.Structure):
        _fields_ = [
            ("AddrPC", ADDRESS64), ("AddrReturn", ADDRESS64), ("AddrFrame", ADDRESS64),
            ("AddrStack", ADDRESS64), ("AddrBStore", ADDRESS64), ("FuncTableEntry", ctypes.c_uint64),
            ("Params", ctypes.c_uint64 * 4), ("Far", wintypes.BOOL), ("Virtual", wintypes.BOOL),
            ("Reserved", ctypes.c_uint64 * 3), ("KdHelp", KDHELP64),
        ]

    h_proc = k32.OpenProcess(0x0400 | 0x0010 | 0x0008, False, pid)
    h_thr = k32.OpenThread(0x0002 | 0x0008 | 0x0040, False, tid)
    if not h_proc or not h_thr:
        print(f"  [diag] OpenProcess/OpenThread failed for pid={pid} tid={tid}")
        if h_proc: k32.CloseHandle(h_proc)
        if h_thr: k32.CloseHandle(h_thr)
        return

    modules: list[tuple[int, int, str]] = []
    mods_arr = (ctypes.c_void_p * 512)()
    needed = wintypes.DWORD()
    if psapi.EnumProcessModulesEx(h_proc, mods_arr, ctypes.sizeof(mods_arr), ctypes.byref(needed), 3):
        cnt = min(512, needed.value // ctypes.sizeof(ctypes.c_void_p))
        for i in range(cnt):
            mi = MODULEINFO()
            name = ctypes.create_unicode_buffer(260)
            if psapi.GetModuleInformation(h_proc, mods_arr[i], ctypes.byref(mi), ctypes.sizeof(mi)):
                psapi.GetModuleBaseNameW(h_proc, mods_arr[i], name, 260)
                base = ctypes.cast(mi.lpBaseOfDll, ctypes.c_void_p).value or 0
                modules.append((base, base + mi.SizeOfImage, name.value))

    def fmt_addr(addr: int) -> str:
        for lo, hi, nm in modules:
            if lo <= addr < hi:
                return f"0x{addr:X} ({nm}+0x{addr - lo:X})"
        return f"0x{addr:X}"

    start_addr = ctypes.c_uint64(0)
    nt.NtQueryInformationThread(h_thr, 9, ctypes.byref(start_addr), ctypes.sizeof(start_addr), None)
    print(f"  [diag] busy tid={tid} Win32StartAddress={fmt_addr(start_addr.value)}")

    suspended = k32.SuspendThread(h_thr) != 0xFFFFFFFF
    try:
        raw = ctypes.create_string_buffer(1280)
        base_ptr = ctypes.addressof(raw)
        aligned_ptr = (base_ptr + 15) & ~15
        ctypes.c_uint32.from_address(aligned_ptr + 48).value = 0x100003  # CONTEXT_AMD64 | CONTROL | INTEGER
        if k32.GetThreadContext(h_thr, ctypes.c_void_p(aligned_ptr)):
            rip = ctypes.c_uint64.from_address(aligned_ptr + 248).value
            rsp = ctypes.c_uint64.from_address(aligned_ptr + 152).value
            rbp = ctypes.c_uint64.from_address(aligned_ptr + 160).value
            print(f"  [diag] RIP={fmt_addr(rip)} RSP=0x{rsp:X} RBP=0x{rbp:X}")
            dbg.SymInitializeW.argtypes = [wintypes.HANDLE, wintypes.LPCWSTR, wintypes.BOOL]
            dbg.SymCleanup.argtypes = [wintypes.HANDLE]
            dbg.SymFunctionTableAccess64.argtypes = [wintypes.HANDLE, ctypes.c_uint64]
            dbg.SymFunctionTableAccess64.restype = ctypes.c_void_p
            dbg.SymGetModuleBase64.argtypes = [wintypes.HANDLE, ctypes.c_uint64]
            dbg.SymGetModuleBase64.restype = ctypes.c_uint64
            dbg.StackWalk64.argtypes = [
                wintypes.DWORD, wintypes.HANDLE, wintypes.HANDLE, ctypes.POINTER(STACKFRAME64),
                ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p,
            ]
            dbg.StackWalk64.restype = wintypes.BOOL
            dbg.SymInitializeW(h_proc, None, True)
            sf = STACKFRAME64()
            sf.AddrPC.Offset, sf.AddrPC.Mode = rip, 3
            sf.AddrFrame.Offset, sf.AddrFrame.Mode = rbp, 3
            sf.AddrStack.Offset, sf.AddrStack.Mode = rsp, 3
            for idx in range(24):
                if not dbg.StackWalk64(
                    0x8664, h_proc, h_thr, ctypes.byref(sf), ctypes.c_void_p(aligned_ptr),
                    None, dbg.SymFunctionTableAccess64, dbg.SymGetModuleBase64, None,
                ):
                    break
                if sf.AddrPC.Offset == 0:
                    break
                print(f"  [diag] frame[{idx:02d}] PC={fmt_addr(sf.AddrPC.Offset)} RET={fmt_addr(sf.AddrReturn.Offset)} SP=0x{sf.AddrStack.Offset:X}")
            dbg.SymCleanup(h_proc)
    finally:
        if suspended:
            k32.ResumeThread(h_thr)
        k32.CloseHandle(h_thr)
        k32.CloseHandle(h_proc)


def gate_2a() -> None:
    print("\n=== Gate 2A: Disk Footprint (< 200 MB) & Original Manifest Integrity ===")
    for name in ("test_game", "test_game_host", "test_game_client"):
        d = ROOT / name
        if not d.is_dir():
            raise RuntimeError(f"Missing test dir: {d}")
        mb = setup_test_game.dir_copied_bytes(d) / (1024 * 1024)
        print(f"  {name}: {mb:.2f} MB copied")
        assert mb < 200.0, f"{name} exceeds 200 MB cap ({mb:.2f} MB)"
    verify_original_manifest("Gate2A-pre")


def gate_2b_and_2c() -> dict:
    print("\n=== Gate 2B & 2C: Single-Instance Boot, Compatibility, Isolation, Bridge & Live Hot-Reload ===")
    game_dir = ROOT / "test_game"
    inst_dir = ROOT / "local" / "instances" / "single"
    deploy_mod_to(game_dir)

    # Confirm OptiScaler and scskiller are BOTH present
    assert (game_dir / "dxgi.dll").is_file(), "OptiScaler dxgi.dll missing"
    assert (game_dir / "d3d12.dll").is_file(), "scskiller d3d12.dll missing"

    owner = "phase2_single"
    slot = acquire_slots(owner=owner, slots=1, ttl=600, wait=15)[0]
    proc = None
    summary = {}
    try:
        proc = launch_instance(game_dir, inst_dir, slot=slot, owner=owner, username="CoopSingle", account_id="163800")
        with wait_bridge(inst_dir / "bridge_endpoint.json", proc) as b:
            ping_res = b.ping()
            print("  ping:", ping_res)
            assert ping_res.get("pid") == proc.pid
            ver_res = b.version()
            print("  version:", ver_res)

            st = wait_frames(b, min_frames=15, timeout_s=75.0)
            print("  state(v1):", json.dumps(st))
            assert st["loader"]["build_verified"] is True
            assert st["loader"]["cmdline_patched"] is True
            assert st["loader"]["appdata_isolated"] is True
            assert st["loader"]["mutex_isolated"] is True
            assert st["loader"]["core_loaded"] is True
            assert st["core"]["build_tag"] == "v1"
            assert st["core"]["hooks_active"] is True
            assert st["core"]["thread_calls_disabled"] is True
            assert st["core"]["frame_counter"] >= 15

            exec_res = b.exec("diag.hooks")
            diag = json.loads(exec_res["output"])
            print("  diag.hooks:", diag)
            assert diag["on_main_thread"] is True
            assert diag["exec_thread_id"] == diag["main_thread_id"]
            assert diag["hooks_active"] is True

            # Verify isolated AppData received Remedy writes
            iso_remedy = inst_dir / "appdata_local" / "Remedy" / "AlanWake2"
            assert iso_remedy.is_dir(), "Isolated Remedy folder not created"
            wins = get_window_rects_for_pid(proc.pid)
            print("  windows:", wins)
            summary["windows"] = wins
            summary["ws_mb"] = get_proc_working_set_mb(proc.pid)

            # ---- Gate 2C: Live Hot-Reload Swap (v1 -> v2) ----
            frame_before = st["core"]["frame_counter"]
            reload_before = st["core"]["reload_count"]
            build_id_before = st["loader"]["core_build_id"]
            pipe_name = f"aw2_coop_reload_{slot}"
            assert BUILD_V2_CORE.is_file(), f"Missing v2 core DLL: {BUILD_V2_CORE}"

            swap = subprocess.run(
                [
                    sys.executable,
                    "-I",
                    str(HOTRELOAD_PY),
                    "swap",
                    "--pipe",
                    pipe_name,
                    "--dll",
                    str(BUILD_V2_CORE),
                    "--root",
                    str(game_dir),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            print("  hotreload swap exit:", swap.returncode)
            print("  hotreload swap stdout:", swap.stdout.strip())
            if swap.stderr.strip():
                print("  hotreload swap stderr:", swap.stderr.strip())
            if swap.returncode != 0:
                import re
                m = re.search(r"thread\s+(\d+)\s+is still inside", swap.stdout + "\n" + swap.stderr)
                if m:
                    dump_busy_thread_diag(proc.pid, int(m.group(1)))
            assert swap.returncode == 0, f"hotreload swap failed: {swap.stdout} {swap.stderr}"
            swap_json = json.loads(swap.stdout)
            assert swap_json.get("ok") is True

            st2 = wait_frames(b, min_frames=frame_before + 5, timeout_s=30.0)
            print("  state(v2):", json.dumps(st2))
            assert st2["core"]["build_tag"] == "v2"
            assert st2["core"]["reload_count"] == reload_before + 1
            assert st2["core"]["frame_counter"] >= frame_before
            assert st2["core"]["hooks_active"] is True
            assert st2["core"]["heartbeat_running"] is True
            assert st2["loader"]["core_build_id"] != build_id_before

            echo_res = b.exec("diag.echo after_swap")
            echo_j = json.loads(echo_res["output"])
            assert echo_j["build_tag"] == "v2"
            assert echo_j["on_main_thread"] is True
            summary["pack2_checks_v2"] = st2["core"]["pack2_checks"]
            summary["loose_files_served"] = st2["core"]["loose_files_served"]
            print("[OK] Gate 2B & 2C PASSED!")
    finally:
        stop_proc(proc)
        gameslot.release(owner=owner)
    return summary


def gate_2d() -> dict:
    print("\n=== Gate 2D: Simultaneous Dual-Instance Launch (Host + Client) ===")
    host_dir = ROOT / "test_game_host"
    client_dir = ROOT / "test_game_client"
    host_inst = ROOT / "local" / "instances" / "host"
    client_inst = ROOT / "local" / "instances" / "client"
    deploy_mod_to(host_dir)
    deploy_mod_to(client_dir)

    owner = "phase2_pair"
    s0, s1 = acquire_slots(owner=owner, slots=2, ttl=600, wait=15)
    p_host = None
    p_client = None
    telemetry = {}
    try:
        p_host = launch_instance(host_dir, host_inst, slot=s0, owner=owner, username="CoopHost", account_id="163801")
        p_client = launch_instance(client_dir, client_inst, slot=s1, owner=owner, username="CoopClient", account_id="163802")

        with wait_bridge(host_inst / "bridge_endpoint.json", p_host, timeout_s=90.0) as bh, \
             wait_bridge(client_inst / "bridge_endpoint.json", p_client, timeout_s=90.0) as bc:
            sh = wait_frames(bh, min_frames=30, timeout_s=90.0)
            sc = wait_frames(bc, min_frames=30, timeout_s=90.0)
            print(f"  Host frame={sh['core']['frame_counter']} tid={sh['loader']['main_thread_id']} | "
                  f"Client frame={sc['core']['frame_counter']} tid={sc['loader']['main_thread_id']}")

            # Hold both running simultaneously for 15 seconds while checking liveness & RAM
            for i in range(5):
                time.sleep(3.0)
                assert p_host.poll() is None, f"Host crashed during hold (rc={p_host.returncode})"
                assert p_client.poll() is None, f"Client crashed during hold (rc={p_client.returncode})"
                ph = bh.ping()
                pc = bc.ping()
                assert ph.get("pong") is True and pc.get("pong") is True
                ws_h = get_proc_working_set_mb(p_host.pid)
                ws_c = get_proc_working_set_mb(p_client.pid)
                print(f"  t+{(i+1)*3}s: host_ws={ws_h}MB client_ws={ws_c}MB host_frames={ph.get('frames')} client_frames={pc.get('frames')}")
                telemetry = {"host_ws_mb": ws_h, "client_ws_mb": ws_c}

            sh_end = bh.state()
            sc_end = bc.state()
            assert sh_end["core"]["frame_counter"] > sh["core"]["frame_counter"]
            assert sc_end["core"]["frame_counter"] > sc["core"]["frame_counter"]
            telemetry["host_frames_end"] = sh_end["core"]["frame_counter"]
            telemetry["client_frames_end"] = sc_end["core"]["frame_counter"]
            print("[OK] Gate 2D PASSED!")
    finally:
        stop_proc(p_host)
        stop_proc(p_client)
        gameslot.release(owner=owner)
    return telemetry


def gate_2e_mutations() -> None:
    print("\n=== Gate 2E: Safe Mutation Twin Checks ===")
    game_dir = ROOT / "test_game"
    inst_dir = ROOT / "local" / "instances" / "single"
    deploy_mod_to(game_dir)

    # Mutation 1: AW2_COOP_MUT_WRONG_THREAD_ID=1 -> diag.hooks must FAIL on_main_thread assertion!
    owner = "phase2_mut1"
    slot = acquire_slots(owner=owner, slots=1, ttl=300, wait=15)[0]
    proc = None
    try:
        proc = launch_instance(game_dir, inst_dir, slot=slot, owner=owner,
                               username="CoopSingle", account_id="163800",
                               extra_env={"AW2_COOP_MUT_WRONG_THREAD_ID": "1"})
        with wait_bridge(inst_dir / "bridge_endpoint.json", proc) as b:
            wait_frames(b, min_frames=10, timeout_s=75.0)
            diag = json.loads(b.exec("diag.hooks")["output"])
            assert diag["on_main_thread"] is False, "Mutation twin 1 (wrong thread id) was NOT caught!"
            print("  [CAUGHT] mut_wrong_thread_id -> on_main_thread=False caught by assertion")
    finally:
        stop_proc(proc)
        gameslot.release(owner=owner)

    # Mutation 2: AW2_COOP_MUT_SKIP_STATE_SAVE=1 -> hot-reload must FAIL frame_counter preservation!
    owner = "phase2_mut2"
    slot = acquire_slots(owner=owner, slots=1, ttl=300, wait=15)[0]
    proc = None
    try:
        proc = launch_instance(game_dir, inst_dir, slot=slot, owner=owner,
                               username="CoopSingle", account_id="163800",
                               extra_env={"AW2_COOP_MUT_SKIP_STATE_SAVE": "1"})
        with wait_bridge(inst_dir / "bridge_endpoint.json", proc) as b:
            st1 = wait_frames(b, min_frames=25, timeout_s=75.0)
            fb = st1["core"]["frame_counter"]
            swap = subprocess.run(
                [
                    sys.executable,
                    "-I",
                    str(HOTRELOAD_PY),
                    "swap",
                    "--pipe",
                    f"aw2_coop_reload_{slot}",
                    "--dll",
                    str(BUILD_V2_CORE),
                    "--root",
                    str(game_dir),
                ],
                capture_output=True,
                text=True,
                check=True,
            )
            st2 = b.state()
            fa = st2["core"]["frame_counter"]
            assert fa < fb, f"Mutation twin 2 (skip state save) was NOT caught! before={fb}, after={fa}"
            print(f"  [CAUGHT] mut_skip_state_save -> frame_counter dropped {fb} -> {fa} on swap")
    finally:
        stop_proc(proc)
        gameslot.release(owner=owner)
    print("[OK] Gate 2E PASSED!")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--skip-mutations", action="store_true")
    args = ap.parse_args()

    gate_2a()
    s1 = gate_2b_and_2c()
    verify_original_manifest("post-Gate2BC")
    s2 = gate_2d()
    verify_original_manifest("post-Gate2D")
    if not args.skip_mutations:
        gate_2e_mutations()
        verify_original_manifest("post-Gate2E")

    print("\n=== PHASE 2 SUMMARY ===")
    print(json.dumps({"single": s1, "dual": s2}, indent=2))
    print("RESULT: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
