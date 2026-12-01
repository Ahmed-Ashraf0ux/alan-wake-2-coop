#!/usr/bin/env python3
"""Record a real, 100%-actual-footage side-by-side Alan Wake 2 Co-op Mod Trailer
between Host PC and Hyper-V GPU-PV VM over real Valve Steam Spacewar (AppID 480),
featuring the live in-game Co-op Debug Overlay (F9) with real device-to-device RTT latency.

Outputs:
  - .\\local\\aw2_coop_live_trailer.mp4
  - .\\local\\trailer_shots\\*.png  (curated high-res keyframes + contact sheet)
  - .\\local\\trailer_report.json
"""
from __future__ import annotations

import ctypes
import ctypes.wintypes as w
import json
import math
import shutil
import socket
import struct
import subprocess
import os
import sys
import threading
import time
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

import imageio_ffmpeg
from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parents[1]
VM_ROOT = Path(os.environ.get("AW2_VM_ROOT", "local/vm"))
WORK_DIR = VM_ROOT / "trailer_work"
SHOTS_DIR = ROOT / "local" / "trailer_shots"
OUT_MP4 = ROOT / "local" / "aw2_coop_live_trailer.mp4"
REPORT_PATH = ROOT / "local" / "trailer_report.json"

sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "refs" / "coop-anything" / "tools" / "bridge"))
sys.path.insert(0, str(ROOT / "refs" / "coop-anything" / "tools" / "gameslot"))

from bridge_client import Bridge  # type: ignore
import gameslot  # type: ignore
import run_phase2_tests as p2  # type: ignore
import run_phase3_tests as p3  # type: ignore
import run_coop_playtest_screenshots as pt  # type: ignore
import run_vm_coop_test as rvt  # type: ignore
import aw2_coop_launcher as launcher  # type: ignore


# ---------------------------------------------------------------------------
# Fast Borderless DX12 Window + Live CoopDebugOverlay SHM Framebuffer Capture
# ---------------------------------------------------------------------------
_user32 = ctypes.windll.user32
_gdi32 = ctypes.windll.gdi32
_kernel32 = ctypes.windll.kernel32

_kernel32.OpenFileMappingW.argtypes = [w.DWORD, w.BOOL, w.LPCWSTR]
_kernel32.OpenFileMappingW.restype = w.HANDLE
_kernel32.MapViewOfFile.argtypes = [w.HANDLE, w.DWORD, w.DWORD, w.DWORD, ctypes.c_size_t]
_kernel32.MapViewOfFile.restype = ctypes.c_void_p
_kernel32.UnmapViewOfFile.argtypes = [ctypes.c_void_p]
_kernel32.UnmapViewOfFile.restype = w.BOOL
_kernel32.CloseHandle.argtypes = [w.HANDLE]
_kernel32.CloseHandle.restype = w.BOOL


class _BITMAPINFOHEADER(ctypes.Structure):
    _fields_ = [
        ("biSize", w.DWORD), ("biWidth", w.LONG), ("biHeight", w.LONG),
        ("biPlanes", w.WORD), ("biBitCount", w.WORD), ("biCompression", w.DWORD),
        ("biSizeImage", w.DWORD), ("biXPelsPerMeter", w.LONG), ("biYPelsPerMeter", w.LONG),
        ("biClrUsed", w.DWORD), ("biClrImportant", w.DWORD),
    ]


def read_live_overlay_shm(pid: int) -> Optional[Image.Image]:
    """Read the exact live premultiplied BGRA overlay rendered by aw2_coop_core.dll."""
    if pid <= 0:
        return None
    name = f"Local\\AW2CoopOverlay_{pid}"
    FILE_MAP_READ = 0x0004
    hmap = _kernel32.OpenFileMappingW(FILE_MAP_READ, False, name)
    if not hmap:
        return None
    try:
        ptr = _kernel32.MapViewOfFile(hmap, FILE_MAP_READ, 0, 0, 16 + 368 * 294 * 4)
        if not ptr:
            return None
        try:
            hdr = (ctypes.c_uint32 * 4).from_address(ptr)
            vis, ow, oh, _seq = int(hdr[0]), int(hdr[1]), int(hdr[2]), int(hdr[3])
            if vis != 1 or ow <= 0 or oh <= 0 or ow > 368 or oh > 294:
                return None
            nbytes = ow * oh * 4
            raw = ctypes.string_at(ptr + 16, nbytes)
            return Image.frombytes("RGBA", (ow, oh), raw, "raw", "BGRa")
        finally:
            _kernel32.UnmapViewOfFile(ptr)
    finally:
        _kernel32.CloseHandle(hmap)


def capture_borderless_with_overlay(hwnd: int, pid: int, target_size: Tuple[int, int] = (960, 540)) -> Optional[Image.Image]:
    wr = w.RECT()
    cr = w.RECT()
    if not _user32.GetWindowRect(hwnd, ctypes.byref(wr)):
        return None
    if not _user32.GetClientRect(hwnd, ctypes.byref(cr)):
        return None
    win_w, win_h = wr.right - wr.left, wr.bottom - wr.top
    cli_w, cli_h = cr.right - cr.left, cr.bottom - cr.top
    if win_w <= 0 or win_h <= 0 or cli_w <= 0 or cli_h <= 0:
        return None

    pt_tl = w.POINT(0, 0)
    _user32.ClientToScreen(hwnd, ctypes.byref(pt_tl))
    off_x = max(0, pt_tl.x - wr.left)
    off_y = max(0, pt_tl.y - wr.top)

    hdc_win = _user32.GetWindowDC(hwnd)
    hdc_mem = _gdi32.CreateCompatibleDC(hdc_win)
    hbmp = _gdi32.CreateCompatibleBitmap(hdc_win, win_w, win_h)
    _gdi32.SelectObject(hdc_mem, hbmp)
    ok = _user32.PrintWindow(hwnd, hdc_mem, 2)  # PW_RENDERFULLCONTENT
    if not ok:
        _gdi32.BitBlt(hdc_mem, 0, 0, win_w, win_h, hdc_win, 0, 0, 0x00CC0020)

    bmi = _BITMAPINFOHEADER()
    bmi.biSize = ctypes.sizeof(_BITMAPINFOHEADER)
    bmi.biWidth = win_w
    bmi.biHeight = -win_h
    bmi.biPlanes = 1
    bmi.biBitCount = 32
    bmi.biCompression = 0

    buf = ctypes.create_string_buffer(win_w * win_h * 4)
    _gdi32.GetDIBits(hdc_mem, hbmp, 0, win_h, buf, ctypes.byref(bmi), 0)
    img = Image.frombuffer("RGB", (win_w, win_h), buf, "raw", "BGRX", 0, 1).copy()

    _gdi32.DeleteObject(hbmp)
    _gdi32.DeleteDC(hdc_mem)
    _user32.ReleaseDC(hwnd, hdc_win)

    # Crop out the Windows title bar & frame so it's 100% pure borderless gameplay!
    x1 = min(win_w, off_x + cli_w)
    y1 = min(win_h, off_y + cli_h)
    if x1 > off_x + 100 and y1 > off_y + 100:
        img = img.crop((off_x, off_y, x1, y1))

    if img.size != target_size:
        img = img.resize(target_size, Image.Resampling.LANCZOS)

    # Composite the real live in-game CoopDebugOverlay pixels AFTER resize at a matching sleek
    # 256x204 footprint on both panes so it is crisp, legible, and never covers the partner's face!
    ov = read_live_overlay_shm(pid)
    if ov is not None:
        base_rgba = img.convert("RGBA")
        ov_w = int(round(ov.width * 0.70))
        ov_h = int(round(ov.height * 0.70))
        ov_s = ov.resize((max(1, ov_w), max(1, ov_h)), Image.Resampling.LANCZOS)
        base_rgba.alpha_composite(ov_s, (10, 10))
        img = base_rgba.convert("RGB")
    return img


class LocalClipRecorder:
    def __init__(self, hwnd: int, pid: int, out_dir: Path, fps: float = 15.0):
        self.hwnd = hwnd
        self.pid = pid
        self.out_dir = out_dir
        self.fps = fps
        self._stop = threading.Event()
        self._thr: Optional[threading.Thread] = None
        self.frames_written = 0

    def start(self) -> None:
        self.out_dir.mkdir(parents=True, exist_ok=True)
        self._stop.clear()
        self._thr = threading.Thread(target=self._loop, daemon=True)
        self._thr.start()

    def _loop(self) -> None:
        t0 = time.monotonic()
        period = 1.0 / self.fps
        k = 0
        while not self._stop.is_set():
            now = time.monotonic()
            ms = int((now - t0) * 1000.0)
            img = capture_borderless_with_overlay(self.hwnd, self.pid, (960, 540))
            if img is not None:
                img.save(self.out_dir / f"{ms:07d}.jpg", "JPEG", quality=90)
                self.frames_written += 1
            k += 1
            sleep_s = (t0 + k * period) - time.monotonic()
            if sleep_s > 0.002:
                self._stop.wait(sleep_s)

    def stop(self) -> int:
        self._stop.set()
        if self._thr:
            self._thr.join(timeout=5.0)
        return self.frames_written


# ---------------------------------------------------------------------------
# VM Session 1 Continuous Clip Recorder Daemon (runs inside Hyper-V VM)
# ---------------------------------------------------------------------------
VM_RECORDER_DAEMON_PY = r'''
import ctypes, ctypes.wintypes as w, json, os, shutil, socket, sys, threading, time
from pathlib import Path
from PIL import Image

user32 = ctypes.windll.user32
gdi32 = ctypes.windll.gdi32
kernel32 = ctypes.windll.kernel32

kernel32.OpenFileMappingW.argtypes = [w.DWORD, w.BOOL, w.LPCWSTR]
kernel32.OpenFileMappingW.restype = w.HANDLE
kernel32.MapViewOfFile.argtypes = [w.HANDLE, w.DWORD, w.DWORD, w.DWORD, ctypes.c_size_t]
kernel32.MapViewOfFile.restype = ctypes.c_void_p
kernel32.UnmapViewOfFile.argtypes = [ctypes.c_void_p]
kernel32.UnmapViewOfFile.restype = w.BOOL
kernel32.CloseHandle.argtypes = [w.HANDLE]
kernel32.CloseHandle.restype = w.BOOL

class BIH(ctypes.Structure):
    _fields_ = [
        ("biSize", w.DWORD), ("biWidth", w.LONG), ("biHeight", w.LONG),
        ("biPlanes", w.WORD), ("biBitCount", w.WORD), ("biCompression", w.DWORD),
        ("biSizeImage", w.DWORD), ("biXPelsPerMeter", w.LONG), ("biYPelsPerMeter", w.LONG),
        ("biClrUsed", w.DWORD), ("biClrImportant", w.DWORD),
    ]

def find_aw2():
    res = [0, 0]
    WNDENUMPROC = ctypes.WINFUNCTYPE(ctypes.c_bool, w.HWND, w.LPARAM)
    def cb(hwnd, _):
        if user32.IsWindowVisible(hwnd):
            ln = user32.GetWindowTextLengthW(hwnd)
            if ln > 0:
                b = ctypes.create_unicode_buffer(ln + 1)
                user32.GetWindowTextW(hwnd, b, ln + 1)
                if "Alan Wake 2" in b.value:
                    pid = w.DWORD()
                    user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
                    res[0] = hwnd
                    res[1] = pid.value
                    return False
        return True
    user32.EnumWindows(WNDENUMPROC(cb), 0)
    return res[0], res[1]

def read_overlay(pid):
    if pid <= 0:
        return None
    hmap = kernel32.OpenFileMappingW(0x0004, False, f"Local\\AW2CoopOverlay_{pid}")
    if not hmap:
        return None
    try:
        ptr = kernel32.MapViewOfFile(hmap, 0x0004, 0, 0, 16 + 368 * 294 * 4)
        if not ptr:
            return None
        try:
            hdr = (ctypes.c_uint32 * 4).from_address(ptr)
            vis, ow, oh = int(hdr[0]), int(hdr[1]), int(hdr[2])
            if vis != 1 or ow <= 0 or oh <= 0 or ow > 368 or oh > 294:
                return None
            nbytes = ow * oh * 4
            raw = ctypes.string_at(ptr + 16, nbytes)
            return Image.frombytes("RGBA", (ow, oh), raw, "raw", "BGRa")
        finally:
            kernel32.UnmapViewOfFile(ptr)
    finally:
        kernel32.CloseHandle(hmap)

def capture_one(hwnd, pid):
    wr, cr = w.RECT(), w.RECT()
    if not user32.GetWindowRect(hwnd, ctypes.byref(wr)) or not user32.GetClientRect(hwnd, ctypes.byref(cr)):
        return None
    ww, wh = wr.right - wr.left, wr.bottom - wr.top
    cw, ch = cr.right - cr.left, cr.bottom - cr.top
    if ww <= 0 or wh <= 0 or cw <= 0 or ch <= 0:
        return None
    pt = w.POINT(0, 0)
    user32.ClientToScreen(hwnd, ctypes.byref(pt))
    ox, oy = max(0, pt.x - wr.left), max(0, pt.y - wr.top)

    hdc_w = user32.GetWindowDC(hwnd)
    hdc_m = gdi32.CreateCompatibleDC(hdc_w)
    hbmp = gdi32.CreateCompatibleBitmap(hdc_w, ww, wh)
    gdi32.SelectObject(hdc_m, hbmp)
    if not user32.PrintWindow(hwnd, hdc_m, 2):
        gdi32.BitBlt(hdc_m, 0, 0, ww, wh, hdc_w, 0, 0, 0x00CC0020)
    bmi = BIH(biSize=ctypes.sizeof(BIH), biWidth=ww, biHeight=-wh, biPlanes=1, biBitCount=32)
    buf = ctypes.create_string_buffer(ww * wh * 4)
    gdi32.GetDIBits(hdc_m, hbmp, 0, wh, buf, ctypes.byref(bmi), 0)
    img = Image.frombuffer("RGB", (ww, wh), buf, "raw", "BGRX", 0, 1).copy()
    gdi32.DeleteObject(hbmp)
    gdi32.DeleteDC(hdc_m)
    user32.ReleaseDC(hwnd, hdc_w)

    x1, y1 = min(ww, ox + cw), min(wh, oy + ch)
    if x1 > ox + 100 and y1 > oy + 100:
        img = img.crop((ox, oy, x1, y1))
    if img.size != (960, 540):
        img = img.resize((960, 540), Image.Resampling.LANCZOS)
    ov = read_overlay(pid)
    if ov is not None:
        rgba = img.convert("RGBA")
        ov_w = int(round(ov.width * 0.70))
        ov_h = int(round(ov.height * 0.70))
        ov_s = ov.resize((max(1, ov_w), max(1, ov_h)), Image.Resampling.LANCZOS)
        rgba.alpha_composite(ov_s, (10, 10))
        img = rgba.convert("RGB")
    return img

BASE = Path(r"C:\AW2Coop\instance\trailer_clips")
stop_ev = threading.Event()
rec_thr = None
rec_count = 0

def rec_worker(clip_dir, fps):
    global rec_count
    rec_count = 0
    hwnd, pid = find_aw2()
    if not hwnd:
        return
    t0 = time.monotonic()
    period = 1.0 / fps
    k = 0
    while not stop_ev.is_set():
        ms = int((time.monotonic() - t0) * 1000.0)
        img = capture_one(hwnd, pid)
        if img is not None:
            img.save(clip_dir / f"{ms:07d}.jpg", "JPEG", quality=90)
            rec_count += 1
        k += 1
        sl = (t0 + k * period) - time.monotonic()
        if sl > 0.002:
            stop_ev.wait(sl)

srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(("127.0.0.1", 49901))
srv.listen(4)
Path(r"C:\AW2Coop\instance\vm_rec_ready.txt").write_text("READY", encoding="ascii")

while True:
    conn, _ = srv.accept()
    data = conn.recv(1024).decode("utf-8", errors="ignore").strip()
    parts = data.split()
    cmd = parts[0] if parts else ""
    if cmd == "PING":
        hwnd, pid = find_aw2()
        conn.sendall(f"OK hwnd={hwnd} pid={pid}\n".encode())
    elif cmd == "START":
        clip = parts[1]
        fps = float(parts[2]) if len(parts) > 2 else 15.0
        stop_ev.set()
        if rec_thr and rec_thr.is_alive():
            rec_thr.join(timeout=3.0)
        cdir = BASE / clip
        if cdir.exists():
            shutil.rmtree(cdir, ignore_errors=True)
        cdir.mkdir(parents=True, exist_ok=True)
        stop_ev.clear()
        rec_thr = threading.Thread(target=rec_worker, args=(cdir, fps), daemon=True)
        rec_thr.start()
        conn.sendall(b"STARTED\n")
    elif cmd == "STOP":
        stop_ev.set()
        if rec_thr and rec_thr.is_alive():
            rec_thr.join(timeout=5.0)
        conn.sendall(f"STOPPED frames={rec_count}\n".encode())
    elif cmd == "QUIT":
        stop_ev.set()
        if rec_thr and rec_thr.is_alive():
            rec_thr.join(timeout=3.0)
        conn.sendall(b"BYE\n")
        conn.close()
        break
    else:
        conn.sendall(b"ERR\n")
    conn.close()
'''


def vm_rec_cmd(local_port: int, cmd: str) -> str:
    with socket.create_connection(("127.0.0.1", local_port), timeout=15.0) as s:
        s.sendall((cmd + "\n").encode("utf-8"))
        return s.recv(1024).decode("utf-8", errors="ignore").strip()


def pull_vm_clip_dir(vm: rvt.VmSsh, clip_name: str, local_dst: Path) -> int:
    """Tar-stream all JPEGs of a recorded VM clip over SSH cleanly in ~1 second."""
    local_dst.mkdir(parents=True, exist_ok=True)
    remote_py = (
        f"import sys, tarfile, pathlib\n"
        f"d = pathlib.Path(r'C:\\AW2Coop\\instance\\trailer_clips\\{clip_name}')\n"
        f"with tarfile.open(fileobj=sys.stdout.buffer, mode='w|') as tf:\n"
        f"    for p in sorted(d.glob('*.jpg')):\n"
        f"        tf.add(p, arcname=p.name)\n"
    )
    proc = subprocess.Popen(
        vm.base_cmd + ["python -"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    assert proc.stdin is not None and proc.stdout is not None
    proc.stdin.write(remote_py.encode("utf-8"))
    proc.stdin.close()
    import tarfile
    cnt = 0
    with tarfile.open(fileobj=proc.stdout, mode="r|") as tf:
        for member in tf:
            if member.isfile() and member.name.endswith(".jpg"):
                fobj = tf.extractfile(member)
                if fobj:
                    (local_dst / member.name).write_bytes(fobj.read())
                    cnt += 1
    proc.wait(timeout=60)
    return cnt


# ---------------------------------------------------------------------------
# Cinematic Alan Wake 2 Trailer Frame Composer & FFmpeg H.264 Encoder
# ---------------------------------------------------------------------------
def load_font(name: str, size: int) -> ImageFont.FreeTypeFont:
    for cand in [
        Path(r"C:\Windows\Fonts") / name,
        Path(r"C:\Windows\Fonts\segoeuib.ttf"),
        Path(r"C:\Windows\Fonts\segoeui.ttf"),
        Path(r"C:\Windows\Fonts\consola.ttf"),
    ]:
        if cand.exists():
            try:
                return ImageFont.truetype(str(cand), size)
            except Exception:
                pass
    return ImageFont.load_default()


FONT_HERO = load_font("segoeuib.ttf", 64)
FONT_SUB = load_font("segoeui.ttf", 28)
FONT_SLATE_NUM = load_font("consolab.ttf", 22)
FONT_SLATE_TITLE = load_font("segoeuib.ttf", 44)
FONT_BAR = load_font("segoeuib.ttf", 17)
FONT_MONO_SM = load_font("consolab.ttf", 16)
FONT_LOWER = load_font("segoeuib.ttf", 20)


def draw_centered_text(draw: ImageDraw.ImageDraw, y: int, text: str, font: Any, fill: Tuple[int, int, int], width: int = 1920) -> None:
    bbox = draw.textbbox((0, 0), text, font=font)
    tw = bbox[2] - bbox[0]
    draw.text(((width - tw) // 2, y), text, font=font, fill=fill)


def make_title_card(title: str, subtitle: str, detail: str, accent_tag: str = "", alpha_mult: float = 1.0) -> Image.Image:
    W, H = 1920, 600
    img = Image.new("RGB", (W, H), (8, 10, 14))
    draw = ImageDraw.Draw(img)

    # Subtle radial warm flashlight glow in center-top
    for r in range(280, 0, -14):
        frac = (1.0 - r / 280.0) * 0.16 * alpha_mult
        c = (int(8 + 232 * frac), int(10 + 168 * frac), int(14 + 56 * frac))
        draw.ellipse((W // 2 - r * 2, H // 2 - r, W // 2 + r * 2, H // 2 + r), fill=c)

    def scale_col(rgb: Tuple[int, int, int]) -> Tuple[int, int, int]:
        return (int(8 + (rgb[0] - 8) * alpha_mult), int(10 + (rgb[1] - 10) * alpha_mult), int(14 + (rgb[2] - 14) * alpha_mult))

    # Top & bottom subtle amber cinema rules
    rule_col = scale_col((232, 168, 56))
    draw.rectangle((W // 2 - 220, 145, W // 2 + 220, 148), fill=rule_col)
    draw.rectangle((W // 2 - 220, 455, W // 2 + 220, 458), fill=rule_col)

    if accent_tag:
        draw_centered_text(draw, 165, accent_tag, FONT_SLATE_NUM, scale_col((232, 168, 56)), W)
    draw_centered_text(draw, 208, title, FONT_HERO, scale_col((245, 248, 252)), W)
    draw_centered_text(draw, 296, subtitle, FONT_SUB, scale_col((148, 212, 252)), W)
    draw_centered_text(draw, 362, detail, FONT_MONO_SM, scale_col((190, 200, 214)), W)
    return img


def make_scene_slate(scene_num: str, headline: str, subline: str, alpha_mult: float = 1.0) -> Image.Image:
    W, H = 1920, 600
    img = Image.new("RGB", (W, H), (8, 10, 14))
    draw = ImageDraw.Draw(img)

    def sc(rgb: Tuple[int, int, int]) -> Tuple[int, int, int]:
        return (int(8 + (rgb[0] - 8) * alpha_mult), int(10 + (rgb[1] - 10) * alpha_mult), int(14 + (rgb[2] - 14) * alpha_mult))

    draw.rectangle((W // 2 - 160, 210, W // 2 + 160, 213), fill=sc((232, 168, 56)))
    draw_centered_text(draw, 172, scene_num, FONT_SLATE_NUM, sc((232, 168, 56)), W)
    draw_centered_text(draw, 232, headline, FONT_SLATE_TITLE, sc((245, 248, 252)), W)
    draw_centered_text(draw, 304, subline, FONT_SUB, sc((166, 182, 204)), W)
    return img


def compose_sidebyside_frame(
    host_img: Image.Image,
    vm_img: Image.Image,
    top_center: str,
    lower_third: str,
    host_label: str,
    vm_label: str,
) -> Image.Image:
    """Compose crisp 1920x600 trailer frame: 32px top bar + 1920x540 dual gameplay + 28px lower-third."""
    W, H = 1920, 600
    top_h = 32
    canvas = Image.new("RGB", (W, H), (10, 12, 17))
    canvas.paste(host_img, (0, top_h))
    canvas.paste(vm_img, (960, top_h))

    draw = ImageDraw.Draw(canvas)
    # Center divider hairline
    draw.rectangle((959, top_h, 961, top_h + 540), fill=(232, 168, 56))
    # Top bar accent
    draw.rectangle((0, 0, W, 2), fill=(232, 168, 56))
    draw.text((16, 7), host_label, font=FONT_BAR, fill=(102, 235, 168))
    draw_centered_text(draw, 8, top_center, FONT_MONO_SM, (232, 168, 56), W)
    bbox_r = draw.textbbox((0, 0), vm_label, font=FONT_BAR)
    draw.text((W - (bbox_r[2] - bbox_r[0]) - 16, 7), vm_label, font=FONT_BAR, fill=(125, 211, 252))

    # Bottom cinematic lower-third bar
    draw.rectangle((0, top_h + 540, W, H), fill=(11, 14, 20))
    draw.rectangle((0, top_h + 540, W, top_h + 541), fill=(48, 56, 70))
    draw_centered_text(draw, top_h + 544, lower_third, FONT_LOWER, (238, 242, 248), W)
    return canvas


def load_timed_frames(folder: Path) -> List[Tuple[int, Path]]:
    out = []
    for p in sorted(folder.glob("*.jpg")):
        try:
            ms = int(p.stem)
            out.append((ms, p))
        except ValueError:
            pass
    return out


def nearest_frame(frames: List[Tuple[int, Path]], target_ms: int) -> Path:
    lo, hi = 0, len(frames) - 1
    while lo < hi:
        mid = (lo + hi) // 2
        if frames[mid][0] < target_ms:
            lo = mid + 1
        else:
            hi = mid
    if lo > 0 and abs(frames[lo - 1][0] - target_ms) < abs(frames[lo][0] - target_ms):
        return frames[lo - 1][1]
    return frames[lo][1]


def make_contact_sheet(images: List[Tuple[str, Image.Image]], out_path: Path, title: str) -> None:
    if not images:
        return
    cols = 2
    rows = (len(images) + cols - 1) // cols
    tw, th = 960, 300
    pad = 10
    hdr = 44
    canvas = Image.new("RGB", (cols * tw + (cols + 1) * pad, hdr + rows * (th + 26 + pad) + pad), (10, 12, 17))
    draw = ImageDraw.Draw(canvas)
    draw.text((16, 11), title, font=FONT_LOWER, fill=(232, 168, 56))
    for idx, (lbl, im) in enumerate(images):
        r, c = divmod(idx, cols)
        x = pad + c * (tw + pad)
        y = hdr + r * (th + 26 + pad)
        canvas.paste(im.resize((tw, th), Image.Resampling.LANCZOS), (x, y))
        draw.text((x + 6, y + th + 4), lbl, font=FONT_MONO_SM, fill=(215, 224, 236))
    out_path.parent.mkdir(parents=True, exist_ok=True)
    canvas.save(out_path)


# ---------------------------------------------------------------------------
# Camera Framing Helper (Wide-Open Sunlit Bright Falls Street — Zero Doorway!)
# ---------------------------------------------------------------------------
def frame_brightfalls_open_street(bh: Bridge, bc: Bridge) -> Tuple[float, float, float, float]:
    """Turn Host cleanly down the sunlit Bright Falls Deerfest street & step out onto the wide-open
    crosswalk (completely clear of the Oh Deer Diner doorway!), then place VM facing Host 2.9m ahead."""
    # First turn Host to face (+0.37, -0.93) down the wide-open sunlit Deerfest street!
    for _ in range(14):
        _, p_a = p3.exec_json(bh, "puppet.status")
        pt.sim_walk(bh, "KEY_W", 0.22)
        _, p_b = p3.exec_json(bh, "puppet.status")
        hfx = float(p_b["local_pos"]["x"]) - float(p_a["local_pos"]["x"])
        hfz = float(p_b["local_pos"]["z"]) - float(p_a["local_pos"]["z"])
        hlen = math.hypot(hfx, hfz)
        if hlen > 0.04:
            hfx /= hlen
            hfz /= hlen
            dot = hfx * 0.37 + hfz * (-0.93)
            if dot > 0.88:
                break
            cross = hfx * (-0.93) - hfz * 0.37
            amt = 110.0 if dot < 0.0 else 48.0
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
                "for i=1,4 do pcall(nl_input_simulate_press, 'MOUSE_DELTA_X', 115.0); end; return true",
            )
            time.sleep(0.06)

    # Walk 2.2s straight out onto the wide-open sunlit Deerfest crosswalk (100% clear of diner wall!)
    _, ph_w0 = p3.exec_json(bh, "puppet.status")
    pt.sim_walk(bh, "KEY_W", 2.2)
    time.sleep(0.35)
    _, ph_w1 = p3.exec_json(bh, "puppet.status")
    cfx = float(ph_w1["local_pos"]["x"]) - float(ph_w0["local_pos"]["x"])
    cfz = float(ph_w1["local_pos"]["z"]) - float(ph_w0["local_pos"]["z"])
    cflen = math.hypot(cfx, cfz) or 1.0
    cfx /= cflen
    cfz /= cflen
    crx, crz = cfz, -cfx

    # Place VM cleanly face-to-face offset into the open right-center third (side_offset=0.95)
    # so BOTH Sagas stand completely separated & head-to-toe visible on BOTH screens!
    for attempt in range(3):
        pt.position_face_to_face(bh, bc, dist=2.7, side_offset=0.95)
        time.sleep(1.2)
        _, ph_s = p3.exec_json(bh, "puppet.status")
        _, pc_s = p3.exec_json(bc, "puppet.status")
        hy = float(ph_s.get("local_pos", {}).get("y", 0.0))
        vy = float(pc_s.get("local_pos", {}).get("y", 0.0))
        print(
            f"  [BRIGHT FALLS FRAME attempt {attempt + 1}] Host pos={ph_s.get('local_pos')} pup={ph_s.get('puppet_pos')} | "
            f"VM pos={pc_s.get('local_pos')} pup={pc_s.get('puppet_pos')}",
            flush=True,
        )
        if abs(vy - hy) < 1.8 and vy > -20.0:
            break
    return cfx, cfz, crx, crz


def main() -> int:
    FPS = 15
    if WORK_DIR.exists():
        shutil.rmtree(WORK_DIR, ignore_errors=True)
    WORK_DIR.mkdir(parents=True, exist_ok=True)
    SHOTS_DIR.mkdir(parents=True, exist_ok=True)
    for old_png in SHOTS_DIR.glob("*.png"):
        try:
            old_png.unlink()
        except Exception:
            pass

    st = rvt.load_vm_status()
    vm = rvt.VmSsh(st["vm_ip"], st["ssh_user"], st["ssh_key"])
    vm_info = rvt.deploy_to_vm(vm)
    use_session1 = bool(vm_info.get("EXPLORER_SESSIONS", "").strip())
    assert use_session1, "VM Session 1 desktop must be active!"

    # Deploy real Valve steam_api64.dll + steam_appid.txt (480) + VM continuous recorder daemon
    host_dir = ROOT / "test_game_host"
    p2.deploy_mod_to(host_dir)
    (host_dir / "known_global_facts.txt").write_bytes((ROOT / "local" / "known_global_facts.txt").read_bytes())

    real_steam_dll = ROOT / "local" / "steam_redist" / "steam_api64.dll"
    assert real_steam_dll.exists(), f"Missing {real_steam_dll}"
    (host_dir / "steam_api64.dll").write_bytes(real_steam_dll.read_bytes())
    (host_dir / "steam_appid.txt").write_text("480\n", encoding="ascii")
    vm.push_file(real_steam_dll, r"C:\AW2Coop\steam_api64.dll")
    tmp_aid = WORK_DIR / "steam_appid.txt"
    tmp_aid.write_text("480\n", encoding="ascii")
    vm.push_file(tmp_aid, r"C:\AW2Coop\steam_appid.txt")

    tmp_rec = WORK_DIR / "vm_clip_recorder.py"
    tmp_rec.write_text(VM_RECORDER_DAEMON_PY, encoding="utf-8")
    vm.push_file(tmp_rec, r"C:\AW2Coop\tools\vm_clip_recorder.py")

    stale_h = ROOT / "local" / "instances" / "vm_test_host" / "steam_api64.dll"
    if stale_h.exists():
        stale_h.unlink()
    vm.run_ps("Remove-Item C:\\AW2Coop\\instance\\steam_api64.dll, C:\\AW2Coop\\instance\\vm_rec_ready.txt -Force -ErrorAction SilentlyContinue")

    p2.verify_original_manifest("trailer_pre")
    owner = f"aw2_trailer_{int(time.time())}"
    slots = p2.acquire_slots(owner=owner, slots=1, ttl=1200, wait=20)
    inst_h = ROOT / "local" / "instances" / "vm_test_host"

    # Write Host INI: Password-Locked Steam Spacewar, Same-Protagonist Mode, Host Outfits (Saga=0 FBI Jacket, Alan=2 AW1 Classic)
    session_pw = "BRIGHT-482"
    launcher.write_coop_ini(
        host_dir,
        transport="steam",
        role="host",
        port=27015,
        target="",
        session_password=session_pw,
        partner_model="match",
        saga_outfit=0,
        alan_outfit=2,
        auto_reconnect=True,
        debug_menu=False,
    )
    extra_fast = ["-skipsplashscreen", "-skipvideos", "-skipcutscenes", "-skiploadingprompt", "-nodiskcheck"]

    proc_h = None
    tunnel_bridge = None
    tunnel_rec = None
    rec_port = 0
    clips_meta: List[Dict[str, Any]] = []
    report: Dict[str, Any] = {"ok": False, "transport": "steam", "clips": []}

    try:
        print("\n=== [1/6] Booting Host PC & Hyper-V VM over Real Valve Steam Spacewar (AppID 480) ===", flush=True)
        proc_h = p2.launch_instance(host_dir, inst_h, slot=slots[0], owner=owner, username="HostPC", account_id="164088", extra_args=extra_fast)

        with p2.wait_bridge(inst_h / "bridge_endpoint.json", proc_h, timeout_s=100.0) as bh:
            rvt.wait_menu_tolerant(bh, "HostPC", timeout_s=120.0)

            def check_host_lobby():
                _, nh = p3.exec_json(bh, "net.status")
                lid = int(nh.get("lobby_id", 0) or 0)
                sid = int(nh.get("local_identity", 0) or 0)
                return (lid > 0 and sid > 0), (lid, sid)

            host_lobby_id, host_steam_id = pt.wait_until("Host real Steam Spacewar lobby", 30.0, 0.5, check_host_lobby)
            target = f"steam_lobby:{host_lobby_id}"
            print(f"  [OK] Host SteamID={host_steam_id} Lobby={target}", flush=True)

            # Launch VM Client with matching Password + Distinct DLC Outfits (Saga=1 Crimson Windbreaker, Alan=1 Deluxe Celebrity Suit)
            vm_pid, vm_bport = rvt.launch_vm_aw2(
                vm, "steam", target, 27015, use_session1=True,
                session_password=session_pw,
                partner_model="match",
                saga_outfit=1,
                alan_outfit=1,
                auto_reconnect=True,
                debug_menu=False,
            )
            tunnel_bridge, local_bport = vm.open_tunnel(vm_bport)

            # Start VM continuous clip recorder daemon inside Session 1!
            rec_cmd_f = WORK_DIR / "start_rec.cmd"
            rec_cmd_f.write_text('@echo off\r\nstart "" /b pythonw C:\\AW2Coop\\tools\\vm_clip_recorder.py\r\n', encoding="ascii")
            vm.push_file(rec_cmd_f, r"C:\AW2Coop\run_task.cmd")
            vm.run_ps(r"""
Start-ScheduledTask -TaskName AW2Coop-RunInDesktop
for ($i=0; $i -lt 15; $i++) { if (Test-Path C:\AW2Coop\instance\vm_rec_ready.txt) { break }; Start-Sleep -Milliseconds 500 }
""")
            tunnel_rec, rec_port = vm.open_tunnel(49901)
            print("  [VM Recorder] Ping:", vm_rec_cmd(rec_port, "PING"), flush=True)

            with Bridge.connect(f"tcp://127.0.0.1:{local_bport}", wait_s=30.0) as bc:
                rvt.wait_menu_tolerant(bc, "HyperV-VM", timeout_s=240.0)

                def check_conn_and_rtt():
                    _, nh = p3.exec_json(bh, "net.status")
                    _, nc = p3.exec_json(bc, "net.status")
                    h_lat = nh.get("latency", {})
                    c_lat = nc.get("latency", {})
                    ok = (
                        nc.get("welcome_received") is True
                        and len(nh.get("connected_peers", [])) >= 1
                        and int(h_lat.get("samples", 0)) >= 3
                        and int(c_lat.get("samples", 0)) >= 3
                    )
                    return ok, (nh, nc)

                nh0, nc0 = pt.wait_until("real Steam Spacewar connect + live RTT ping", 45.0, 0.5, check_conn_and_rtt)
                vm_steam_id = int(nc0.get("local_identity", 0))
                print(
                    f"  [OK] Connected via Valve Steam Spacewar! Lobby={host_lobby_id} | "
                    f"Host RTT={nh0['latency']['rtt_ms']:.1f}ms  VM RTT={nc0['latency']['rtt_ms']:.1f}ms",
                    flush=True,
                )
                report["host_steam_id"] = host_steam_id
                report["vm_steam_id"] = vm_steam_id
                report["lobby_id"] = host_lobby_id

                hwnd_h = pt.find_aw2_hwnd(proc_h.pid)
                assert hwnd_h, "Host Alan Wake 2 HWND not found!"

                def record_clip(
                    clip_id: str,
                    slate_num: str,
                    slate_title: str,
                    slate_sub: str,
                    lower_third: str,
                    action_fn,
                    host_tag: str = "",
                    vm_tag: str = "",
                ):
                    print(f"\n>>> RECORDING {clip_id}: {slate_title} <<<", flush=True)
                    h_dir = WORK_DIR / clip_id / "host"
                    v_dir = WORK_DIR / clip_id / "vm"
                    h_rec = LocalClipRecorder(hwnd_h, proc_h.pid, h_dir, fps=float(FPS))
                    vm_rec_cmd(rec_port, f"START {clip_id} {FPS}")
                    h_rec.start()
                    try:
                        action_fn()
                    finally:
                        h_cnt = h_rec.stop()
                        v_resp = vm_rec_cmd(rec_port, "STOP")
                    v_pulled = pull_vm_clip_dir(vm, clip_id, v_dir)
                    print(f"  [CLIP DONE] {clip_id}: host_frames={h_cnt} vm_resp=({v_resp}) vm_pulled={v_pulled}", flush=True)
                    clips_meta.append({
                        "id": clip_id,
                        "slate_num": slate_num,
                        "slate_title": slate_title,
                        "slate_sub": slate_sub,
                        "lower_third": lower_third,
                        "host_tag": host_tag,
                        "vm_tag": vm_tag,
                        "host_dir": h_dir,
                        "vm_dir": v_dir,
                        "host_frames": h_cnt,
                        "vm_frames": v_pulled,
                    })

                # ---- Load Cauldron Lake -> Bright Falls Daylight ----
                print("\n=== [2/6] Loading Bright Falls Daylight (Auto-Follow over Steam Spacewar) ===", flush=True)
                p3.exec_json(bh, "game.start_world gameworld cauldronlake jp_000_arrival_at_parking_area 1")
                pt.wait_both_playable(bh, bc, expected_ep="cauldronlake", timeout_s=360.0)
                # Let Cauldron Lake's post-load intro script finish settling cleanly (~4.5s) on BOTH machines
                # before invoking nl_game_start_episode('brightfalls', ...), preventing Northlight from dropping the jump point!
                time.sleep(4.5)
                for _ in range(4):
                    p3.try_eval_luau(
                        bh,
                        "nl_global_fact('missions/active_thread', 'return', 'persistent'); "
                        "nl_global_fact('missions/return', 12, 'persistent'); "
                        "nl_game_start_episode('brightfalls', 'jp_010_front_of_diner'); return true",
                    )
                    time.sleep(4.0)
                    try:
                        _, lh_c = p3.exec_json(bh, "lua.status")
                        _, ph_c = p3.exec_json(bh, "puppet.status")
                        hx_c = float(ph_c.get("local_pos", {}).get("x", 999.0))
                        if lh_c.get("is_loading_level") or ph_c.get("loading") or (ph_c.get("episode") == "brightfalls" and hx_c < 180.0):
                            break
                    except Exception:
                        break
                pt.wait_both_playable(bh, bc, expected_ep="brightfalls", timeout_s=360.0)
                time.sleep(4.0)
                # Verify BOTH Host and VM actually streamed Bright Falls (x < 180, y < 10 — NOT stuck at Cauldron Lake!)
                for tag_chk, br_chk in (("Host", bh), ("VM", bc)):
                    _, ps_chk = p3.exec_json(br_chk, "puppet.status")
                    lp_chk = ps_chk.get("local_pos", {})
                    if float(lp_chk.get("x", 999.0)) > 180.0 or float(lp_chk.get("y", 99.0)) > 10.0:
                        print(f"  [RETRY BRIGHT FALLS] {tag_chk} still at {lp_chk}, re-invoking jp_010_front_of_diner...", flush=True)
                        p3.try_eval_luau(
                            br_chk,
                            "nl_global_fact('missions/active_thread', 'return', 'persistent'); "
                            "nl_global_fact('missions/return', 12, 'persistent'); "
                            "nl_game_start_episode('brightfalls', 'jp_010_front_of_diner'); return true",
                        )
                        time.sleep(3.0)
                        pt.wait_both_playable(bh, bc, expected_ep="brightfalls", timeout_s=240.0)
                        time.sleep(3.5)

                # Frame BOTH players face-to-face on the sunlit Bright Falls Deerfest street & wait for DLC outfit stream!
                time.sleep(2.5)
                frame_brightfalls_open_street(bh, bc)
                time.sleep(1.5)

                # ================================================================
                # CLIP 1: Bright Falls — Saga + Saga Real Motion-Matching Locomotion + Live F9 Debug Menu
                # ================================================================
                saga_host_tag = f"HOST PC • SAGA (FBI Jacket • Steam {str(host_steam_id)[-6:]})"
                saga_vm_tag = f"HYPER-V VM • SAGA (Crimson Windbreaker • Steam {str(vm_steam_id)[-6:]})"
                alan_host_tag = f"HOST PC • ALAN (AW1 Classic • Steam {str(host_steam_id)[-6:]})"
                alan_vm_tag = f"HYPER-V VM • ALAN (Celebrity Suit • Steam {str(vm_steam_id)[-6:]})"

                # Verify real Northlight ECS Motion-Matching driver is active on BOTH Host & VM!
                _, ph_pre1 = p3.exec_json(bh, "puppet.status")
                _, pc_pre1 = p3.exec_json(bc, "puppet.status")
                print(
                    f"  [ECS LOCO CHECK Bright Falls] Host ecs_driving={ph_pre1.get('puppet_ecs_driving')} lbl={ph_pre1.get('puppet_label')} | "
                    f"VM ecs_driving={pc_pre1.get('puppet_ecs_driving')} lbl={pc_pre1.get('puppet_label')}",
                    flush=True,
                )
                report["ecs_driving_brightfalls"] = {
                    "host": bool(ph_pre1.get("puppet_ecs_driving")),
                    "vm": bool(pc_pre1.get("puppet_ecs_driving")),
                }

                clip1_marks: Dict[str, float] = {}

                def act_clip1():
                    t_c1 = time.monotonic()
                    # Start with compact F8 latency pill for 1.5s showing BOTH Sagas cleanly!
                    time.sleep(1.5)
                    # Toggle [F9] Co-op Debug Menu ON LIVE on both Host & VM!
                    p3.exec_json(bh, "coop.hotkey f9")
                    p3.exec_json(bc, "coop.hotkey f9")
                    time.sleep(1.4)
                    # Host (FBI Jacket) walks cleanly right-to-left across VM's camera (1.8s stride!) then stops & walks back!
                    clip1_marks["host_walk_s"] = time.monotonic() - t_c1
                    pt.sim_walk(bh, "KEY_D", 1.8)
                    time.sleep(0.5)
                    pt.sim_walk(bh, "KEY_A", 1.8)
                    time.sleep(0.5)
                    # Now VM (Crimson Windbreaker) walks cleanly right-to-left across Host's camera (1.8s stride!), toggles flashlight, & walks back!
                    clip1_marks["vm_walk_s"] = time.monotonic() - t_c1
                    pt.sim_walk(bc, "KEY_D", 1.8)
                    time.sleep(0.5)
                    p3.try_eval_luau(bc, "local bf=require('bigfish'); local p=nl_player(); pcall(bf.flashlight_set_on, p, false); return true")
                    pt.sim_walk(bc, "KEY_A", 1.8)
                    p3.try_eval_luau(bc, "local bf=require('bigfish'); local p=nl_player(); pcall(bf.flashlight_set_on, p, true); return true")
                    time.sleep(0.8)

                record_clip(
                    "clip1_brightfalls_locomotion",
                    "SCENE 01",
                    "SAGA + SAGA  •  REAL MOTION-MATCHING  •  LIVE RTT [F9]",
                    "Full Northlight Walking Animations  •  FBI Jacket vs Crimson Windbreaker",
                    "01 / BRIGHT FALLS — REAL MOTION-MATCHING PARTNER LOCOMOTION • DISTINCT DLC OUTFITS • LIVE [F9] RTT",
                    act_clip1,
                    host_tag=saga_host_tag,
                    vm_tag=saga_vm_tag,
                )

                # ================================================================
                # CLIP 2: Mind Place [Tab] Isolation — Real Wooden Mind Place Cabin (ZERO White Screen!)
                # ================================================================
                # Ensure both Sagas are framed cleanly in the open sunlit street before Scene 2
                pt.position_face_to_face(bh, bc, dist=2.7, side_offset=0.95)
                p3.try_eval_luau(
                    bc,
                    "pcall(nl_global_fact, 'character_space/locked_outside', false); "
                    "pcall(nl_global_fact, 'character_space/lock_in_current_space', false); "
                    "pcall(nl_global_fact, 'character_space/critical_dialogue_in_progress', false); "
                    "pcall(nl_global_fact, 'character_space/timeline_in_progress', false); "
                    "pcall(nl_global_fact, 'tutorials/completed/MIND_PLACE_PAUSING', true); "
                    "pcall(nl_global_fact, 'character_space/modules/module_evidence_board/active', true); return true",
                )
                time.sleep(0.6)
                _, pc_before_mp = p3.exec_json(bc, "puppet.status")
                phys_before_mp = dict(pc_before_mp["local_pos"])
                clip2_marks: Dict[str, float] = {}

                def act_clip2():
                    t_c2 = time.monotonic()
                    # Start with BOTH Sagas clearly visible head-to-toe on both screens
                    time.sleep(1.8)
                    # VM enters physical Mind Place!
                    p3.try_eval_luau(bc, "nl_input_simulate_focus(true); nl_input_pc_mode(true); nl_input_simulate_press('KEY_TAB'); return true")
                    time.sleep(0.25)
                    p3.try_eval_luau(bc, "nl_input_simulate_release('KEY_TAB'); return true")
                    time.sleep(1.5)
                    _, pc_chk = p3.exec_json(bc, "puppet.status")
                    if not pc_chk.get("local_in_character_space"):
                        p3.try_eval_luau(
                            bc,
                            "local bf=require('bigfish'); "
                            "pcall(nl_global_fact, 'character_space/player_position', 'inside'); "
                            "pcall(nl_global_fact, 'character_space/in_character_space', true); "
                            "pcall(bf.avatar_id, 'saga_character_space', false, false); return true",
                        )
                    # Give VM time for the cozy wooden Mind Place cabin interior to settle cleanly!
                    mp_deadline = time.monotonic() + 6.0
                    pc_in_mp = {}
                    mp_jump_m = 0.0
                    while time.monotonic() < mp_deadline:
                        time.sleep(0.35)
                        _, pc_in_mp = p3.exec_json(bc, "puppet.status")
                        mp_jump_m = pt.dist3(pc_in_mp["local_pos"], phys_before_mp)
                        if pc_in_mp.get("local_in_character_space") and mp_jump_m > 50.0:
                            break
                    time.sleep(1.0)
                    _, pc_in_mp = p3.exec_json(bc, "puppet.status")
                    mp_jump_m = pt.dist3(pc_in_mp["local_pos"], phys_before_mp)
                    print(f"  [MIND PLACE CHECK] in_cs={pc_in_mp.get('local_in_character_space')} vm_pos={pc_in_mp.get('local_pos')} cabin_jump={mp_jump_m:.1f}m", flush=True)
                    report["mind_place_check"] = {
                        "in_cs": bool(pc_in_mp.get("local_in_character_space")),
                        "vm_pos": pc_in_mp.get("local_pos"),
                        "cabin_jump_m": round(mp_jump_m, 2),
                    }
                    clip2_marks["in_cabin_s"] = time.monotonic() - t_c2
                    # VM walks inside the cozy wooden Mind Place cabin while Host walks outside next to VM's frozen Saga!
                    p3.try_eval_luau(bh, "nl_input_simulate_focus(true); nl_input_pc_mode(true); nl_input_simulate_press('KEY_D'); return true")
                    p3.try_eval_luau(bc, "nl_input_simulate_focus(true); nl_input_pc_mode(true); nl_input_simulate_press('KEY_W'); return true")
                    time.sleep(1.0)
                    p3.try_eval_luau(bh, "nl_input_simulate_release('KEY_D'); return true")
                    p3.try_eval_luau(bc, "nl_input_simulate_release('KEY_W'); return true")
                    time.sleep(0.5)
                    p3.try_eval_luau(bh, "nl_input_simulate_focus(true); nl_input_pc_mode(true); nl_input_simulate_press('KEY_A'); return true")
                    p3.try_eval_luau(bc, "nl_input_simulate_focus(true); nl_input_pc_mode(true); nl_input_simulate_press('KEY_S'); return true")
                    time.sleep(1.0)
                    p3.try_eval_luau(bh, "nl_input_simulate_release('KEY_A'); return true")
                    p3.try_eval_luau(bc, "nl_input_simulate_release('KEY_S'); return true")
                    time.sleep(0.8)
                    # VM exits Mind Place through the game's own transition. Do not force
                    # bf.avatar_id after 1.5s; that stranded the client at the cabin's
                    # 176m character-space coordinates with the cabin unloaded.
                    p3.try_eval_luau(bc, "nl_input_simulate_focus(true); nl_input_pc_mode(true); nl_input_simulate_press('KEY_TAB'); return true")
                    time.sleep(0.25)
                    p3.try_eval_luau(bc, "nl_input_simulate_release('KEY_TAB'); return true")
                    exit_deadline = time.monotonic() + 10.0
                    pc_chk2 = {}
                    while time.monotonic() < exit_deadline:
                        time.sleep(0.4)
                        _, pc_chk2 = p3.exec_json(bc, "puppet.status")
                        if (not pc_chk2.get("local_in_character_space")
                                and pc_chk2.get("local_ecs_ready")
                                and pt.dist3(pc_chk2.get("local_pos", phys_before_mp), phys_before_mp) < 5.0):
                            break
                    if pc_chk2.get("local_in_character_space"):
                        p3.try_eval_luau(
                            bc,
                            "local bf=require('bigfish'); "
                            "pcall(nl_global_fact, 'character_space/player_position', 'outside'); "
                            "pcall(nl_global_fact, 'character_space/in_character_space', false); "
                            "pcall(bf.avatar_id, 'saga', true, false); return true",
                        )
                        time.sleep(1.2)
                    _, pc_chk2 = p3.exec_json(bc, "puppet.status")
                    if (pt.dist3(pc_chk2.get("local_pos", phys_before_mp), phys_before_mp) > 20.0
                            or not pc_chk2.get("local_ecs_ready")):
                        p3.exec_json(bc, f"puppet.teleport_local {phys_before_mp['x']:.3f} {phys_before_mp['y']:.3f} {phys_before_mp['z']:.3f}")
                        time.sleep(1.2)
                    # Let VM re-bind cleanly and immediately walk together showing seamless post-Mind-Place locomotion!
                    time.sleep(0.8)
                    pt.sim_walk(bc, "KEY_D", 1.1)
                    time.sleep(0.3)
                    pt.sim_walk(bc, "KEY_A", 1.1)
                    time.sleep(0.8)

                record_clip(
                    "clip2_mind_place",
                    "SCENE 02",
                    "MIND PLACE CABIN ISOLATION (SAGA + SAGA)",
                    "Real Wooden Mind Place Cabin  •  Partner Saga Freezes Cleanly on Bright Falls Street",
                    "02 / MIND PLACE [TAB] — CLIENT EXPLORES WOODEN MIND PLACE CABIN WHILE HOST ROAMS BRIGHT FALLS",
                    act_clip2,
                    host_tag=saga_host_tag,
                    vm_tag=saga_vm_tag,
                )

                # ================================================================
                # CLIP 3: Instant [F7] Partner Warp — BOTH Sagas Stay On-Camera Throughout!
                # ================================================================
                pt.position_face_to_face(bh, bc, dist=2.8, side_offset=0.95)
                time.sleep(0.8)

                def act_clip3():
                    # Start with BOTH Sagas clearly visible side-by-side on the sunlit street!
                    time.sleep(1.4)
                    # Host walks sideways right across the open crosswalk (real Motion-Matching strides!)
                    pt.sim_walk(bh, "KEY_D", 2.1)
                    time.sleep(0.9)
                    # VM triggers live [F7] Partner Warp -> snaps right back next to Host Saga!
                    p3.exec_json(bc, "coop.hotkey f7")
                    time.sleep(0.8)
                    # Host steps slightly back & left so BOTH Sagas are framed clearly face-to-face after warp!
                    pt.sim_walk(bh, "KEY_S", 0.95)
                    pt.sim_walk(bh, "KEY_A", 0.45)
                    time.sleep(0.9)
                    # Both walk in the SAME world direction while facing each other (Host KEY_D + VM KEY_A)!
                    p3.try_eval_luau(bh, "nl_input_simulate_focus(true); nl_input_pc_mode(true); nl_input_simulate_press('KEY_D'); return true")
                    p3.try_eval_luau(bc, "nl_input_simulate_focus(true); nl_input_pc_mode(true); nl_input_simulate_press('KEY_A'); return true")
                    time.sleep(1.8)
                    p3.try_eval_luau(bh, "nl_input_simulate_release('KEY_D'); return true")
                    p3.try_eval_luau(bc, "nl_input_simulate_release('KEY_A'); return true")
                    time.sleep(0.4)
                    p3.try_eval_luau(bh, "nl_input_simulate_focus(true); nl_input_pc_mode(true); nl_input_simulate_press('KEY_A'); return true")
                    p3.try_eval_luau(bc, "nl_input_simulate_focus(true); nl_input_pc_mode(true); nl_input_simulate_press('KEY_D'); return true")
                    time.sleep(1.8)
                    p3.try_eval_luau(bh, "nl_input_simulate_release('KEY_A'); return true")
                    p3.try_eval_luau(bc, "nl_input_simulate_release('KEY_D'); return true")
                    time.sleep(1.0)

                record_clip(
                    "clip3_partner_warp",
                    "SCENE 03",
                    "INSTANT PARTNER WARP [F7] & CO-OP EXPLORATION",
                    "Regroup Instantly Across Bright Falls  •  Seamless Mid-Game Rejoin [F10]",
                    "03 / BRIGHT FALLS — HOST SEPARATES • CLIENT PRESSES [F7] TO WARP DIRECTLY TO PARTNER SAGA",
                    act_clip3,
                    host_tag=saga_host_tag,
                    vm_tag=saga_vm_tag,
                )

                # ================================================================
                # CLIP 4: Dark Place NYC (Parliament Tower) — ALAN + ALAN Real Motion-Matching & Shared Combat!
                # ================================================================
                print("\n=== [3/6] Auto-Following to Dark Place NYC (Alan + Alan DLC Outfits & Shared Taken Combat) ===", flush=True)
                for _ in range(3):
                    p3.try_eval_luau(
                        bh,
                        "nl_global_fact('missions/active_thread', 'initiation', 'persistent'); "
                        "nl_global_fact('missions/initiation', 90, 'persistent'); "
                        "nl_global_fact('darkplace/hub_progression', 5, 'persistent'); "
                        "nl_global_fact('darkplace/in08/stream_plaza_pre_hotel_enemies', true, 'persistent'); "
                        "nl_global_fact('darkplace/in08/stream_plaza_approaching_cinema_enemies', true, 'persistent'); "
                        "nl_game_start_episode('darkplace', 'jp_010_at_the_parliament_tower_in09'); return true",
                    )
                    time.sleep(4.0)
                    try:
                        _, lh_c = p3.exec_json(bh, "lua.status")
                        _, ph_c = p3.exec_json(bh, "puppet.status")
                        if lh_c.get("is_loading_level") or ph_c.get("loading") or ph_c.get("episode") == "darkplace":
                            break
                    except Exception:
                        break
                pt.wait_both_playable(bh, bc, expected_ep="darkplace", timeout_s=360.0)
                time.sleep(5.0)
                # Step slightly into the warm golden lamp-lit plaza and frame BOTH Alans cleanly separated (side_offset=0.95)!
                pt.sim_walk(bh, "KEY_W", 0.9)
                time.sleep(0.4)
                pt.position_face_to_face(bh, bc, dist=2.6, side_offset=0.95)
                p3.try_eval_luau(bh, "local bf=require('bigfish'); local p=nl_player(); pcall(bf.flashlight_set_on, p, true); return true")
                p3.try_eval_luau(bc, "local bf=require('bigfish'); local p=nl_player(); pcall(bf.flashlight_set_on, p, true); return true")
                time.sleep(1.6)

                _, ph_pre4 = p3.exec_json(bh, "puppet.status")
                _, pc_pre4 = p3.exec_json(bc, "puppet.status")
                print(
                    f"  [ECS LOCO CHECK Dark Place] Host ecs_driving={ph_pre4.get('puppet_ecs_driving')} lbl={ph_pre4.get('puppet_label')} | "
                    f"VM ecs_driving={pc_pre4.get('puppet_ecs_driving')} lbl={pc_pre4.get('puppet_label')}",
                    flush=True,
                )
                report["ecs_driving_darkplace"] = {
                    "host": bool(ph_pre4.get("puppet_ecs_driving")),
                    "vm": bool(pc_pre4.get("puppet_ecs_driving")),
                }
                clip4_marks: Dict[str, float] = {}

                def act_clip4():
                    t_c4 = time.monotonic()
                    # Hold 1.6s face-to-face showcasing BOTH Alan Wakes in AW1 Classic Jacket vs Deluxe Celebrity Suit!
                    time.sleep(1.6)
                    # VM Celebrity Suit Alan walks smoothly across Host's camera (1.8s full Motion-Matching walk!) then back!
                    clip4_marks["vm_walk_s"] = time.monotonic() - t_c4
                    pt.sim_walk(bc, "KEY_D", 1.8)
                    time.sleep(0.4)
                    pt.sim_walk(bc, "KEY_A", 1.8)
                    time.sleep(0.4)
                    # Host AW1 Classic Alan walks smoothly across VM's camera (1.8s!) then back!
                    clip4_marks["host_walk_s"] = time.monotonic() - t_c4
                    pt.sim_walk(bh, "KEY_D", 1.8)
                    time.sleep(0.4)
                    pt.sim_walk(bh, "KEY_A", 1.8)
                    time.sleep(0.4)

                    # Client burns shield & kills the nearest real Taken enemy -> Host receives synced damage & lethal kill!
                    for dmg_step in (650, 750, 950):
                        p3.try_eval_luau(
                            bc,
                            f"local bf=require('bigfish'); local es=bf.get_active_enemies() or {{}}; "
                            f"if #es > 0 then local e=es[1]; pcall(bf.darkness_shield_enabled, e, false); "
                            f"pcall(bf.inflict_damage, e, {dmg_step}, 1.0, 0.0, 'impact', 5, 'none', 180); end; return #es",
                        )
                        time.sleep(0.9)

                    # Synchronized formation walk together with flashlights illuminating BOTH Alan Wakes!
                    p3.try_eval_luau(bh, "nl_input_simulate_focus(true); nl_input_pc_mode(true); nl_input_simulate_press('KEY_D'); return true")
                    p3.try_eval_luau(bc, "nl_input_simulate_focus(true); nl_input_pc_mode(true); nl_input_simulate_press('KEY_A'); return true")
                    time.sleep(1.6)
                    p3.try_eval_luau(bh, "nl_input_simulate_release('KEY_D'); return true")
                    p3.try_eval_luau(bc, "nl_input_simulate_release('KEY_A'); return true")
                    time.sleep(0.8)

                record_clip(
                    "clip4_darkplace_combat",
                    "SCENE 04",
                    "DARK PLACE NYC  •  ALAN + ALAN MOTION-MATCHING & COMBAT",
                    "AW1 Classic Jacket vs Deluxe Celebrity Suit  •  Real Walking Strides & Synced Taken Kills",
                    "04 / DARK PLACE NYC — ALAN + ALAN REAL MOTION-MATCHING LOCOMOTION • SHARED TAKEN COMBAT",
                    act_clip4,
                    host_tag=alan_host_tag,
                    vm_tag=alan_vm_tag,
                )

                # Grab final live telemetry for the Outro Card & Report!
                _, nh_end = p3.exec_json(bh, "net.status")
                _, nc_end = p3.exec_json(bc, "net.status")
                _, ch_end = p3.exec_json(bh, "combat.status")
                _, cc_end = p3.exec_json(bc, "combat.status")
                _, ph_end = p3.exec_json(bh, "puppet.status")
                _, pc_end = p3.exec_json(bc, "puppet.status")

                report["telemetry"] = {
                    "host_latency": nh_end.get("latency", {}),
                    "vm_latency": nc_end.get("latency", {}),
                    "host_packets_rx": nh_end["transport_stats"]["packets_received"],
                    "vm_packets_rx": nc_end["transport_stats"]["packets_received"],
                    "host_timeouts": nh_end["transport_stats"]["peer_timeouts"],
                    "vm_timeouts": nc_end["transport_stats"]["peer_timeouts"],
                    "host_enemies": ch_end.get("world_enemies_active"),
                    "vm_enemies_matched": cc_end.get("world_enemies_matched"),
                    "host_hits_applied": ch_end.get("real_client_hits_applied"),
                    "vm_hits_sent": cc_end.get("real_client_hits_sent"),
                    "host_smooth_moves": ph_end.get("smooth_moves_applied"),
                    "vm_smooth_moves": pc_end.get("smooth_moves_applied"),
                }
                print("\n=== [4/6] Final Live Steam Spacewar Telemetry ===", flush=True)
                print(json.dumps(report["telemetry"], indent=2), flush=True)

                # Stop VM recorder daemon cleanly
                try:
                    vm_rec_cmd(rec_port, "QUIT")
                except Exception:
                    pass

        # ================================================================
        # ASSEMBLE CRISP 1920x600 15 FPS H.264 MP4 TRAILER + KEYFRAME GALLERY
        # ================================================================
        print("\n=== [5/6] Assembling 1920x600 H.264 Side-by-Side Mod Trailer MP4 & Keyframe Gallery ===", flush=True)
        ffmpeg_exe = imageio_ffmpeg.get_ffmpeg_exe()
        OUT_MP4.parent.mkdir(parents=True, exist_ok=True)

        ff_cmd = [
            ffmpeg_exe, "-y",
            "-f", "rawvideo",
            "-vcodec", "rawvideo",
            "-s", "1920x600",
            "-pix_fmt", "rgb24",
            "-r", str(FPS),
            "-i", "-",
            "-c:v", "libx264",
            "-preset", "medium",
            "-crf", "19",
            "-pix_fmt", "yuv420p",
            "-movflags", "+faststart",
            str(OUT_MP4),
        ]
        ff = subprocess.Popen(ff_cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        assert ff.stdin is not None
        total_out_frames = 0

        def write_frame(im: Image.Image) -> None:
            nonlocal total_out_frames
            ff.stdin.write(im.tobytes())
            total_out_frames += 1

        # 1. Intro Title Card (2.8s = 42 frames with fade-in & fade-out)
        for i in range(42):
            a = min(1.0, i / 10.0) * min(1.0, (41 - i) / 10.0)
            write_frame(
                make_title_card(
                    "ALAN WAKE 2",
                    "SEAMLESS FULL-CAMPAIGN ONLINE CO-OP MOD",
                    "100% REAL LIVE FOOTAGE  •  TWO MACHINES  •  PASSWORD-LOCKED STEAM SPACEWAR (480)",
                    accent_tag="MOD SHOWCASE TRAILER",
                    alpha_mult=a,
                )
            )

        # 1B. Pre-Launch Seamless Co-op Desktop Client Card (2.6s = 39 frames)
        client_shot = ROOT / "local" / "playtest_screenshots" / "aw2_coop_desktop_client.png"
        if client_shot.exists():
            c_raw = Image.open(client_shot).convert("RGB")
            c_canvas = Image.new("RGB", (1920, 600), (10, 12, 18))
            ch = 510
            cw = int(c_raw.width * (ch / c_raw.height))
            c_resized = c_raw.resize((cw, ch), Image.Resampling.LANCZOS)
            c_canvas.paste(c_resized, (60, 45))
            cdraw = ImageDraw.Draw(c_canvas)
            try:
                f_h = ImageFont.truetype(r"C:\Windows\Fonts\segoeuib.ttf", 34)
                f_b = ImageFont.truetype(r"C:\Windows\Fonts\seguisb.ttf", 22)
                f_s = ImageFont.truetype(r"C:\Windows\Fonts\segoeui.ttf", 19)
            except Exception:
                f_h = f_b = f_s = ImageFont.load_default()
            tx = 60 + cw + 55
            cdraw.text((tx, 75), "SEAMLESS PRE-LAUNCH CLIENT", fill=(240, 184, 72), font=f_h)
            bullets = [
                ("•  Session Password Lock", "Host & Client share a passphrase; mismatches rejected", (167, 139, 250)),
                ("•  Same-Protagonist DLC Outfits", "Saga + Saga & Alan + Alan in distinct built-in / DLC outfits", (56, 189, 248)),
                ("•  Mid-Game Rejoin Anytime [F10]", "Auto-reconnect or rejoin live without restarting the game", (52, 211, 153)),
                ("•  Steam Spacewar (480) & UDP", "Zero port forwarding + live in-game RTT Debug Menu [F9]", (240, 184, 72)),
            ]
            by = 155
            for b_title, b_sub, b_col in bullets:
                cdraw.text((tx, by), b_title, fill=b_col, font=f_b)
                cdraw.text((tx + 24, by + 32), b_sub, fill=(195, 206, 222), font=f_s)
                by += 92
            for i in range(39):
                a = min(1.0, i / 7.0) * min(1.0, (38 - i) / 7.0)
                if a < 0.999:
                    blk = Image.new("RGB", (1920, 600), (0, 0, 0))
                    write_frame(Image.blend(blk, c_canvas, a))
                else:
                    write_frame(c_canvas)

        top_center = f"STEAM SPACEWAR (480)  •  PW LOCKED  •  LOBBY {host_lobby_id}"
        host_lbl = f"HOST PC  (FBI Jacket / AW1 Classic  •  Steam {str(host_steam_id)[-6:]})"
        vm_lbl = f"HYPER-V GPU-PV VM  (Crimson Windbreaker / Celebrity Suit  •  Steam {str(vm_steam_id)[-6:]})"
        gallery_shots: List[Tuple[str, Image.Image]] = []

        # 2. Each recorded live gameplay clip!
        for cm in clips_meta:
            h_frames = load_timed_frames(cm["host_dir"])
            v_frames = load_timed_frames(cm["vm_dir"])
            if not h_frames or not v_frames:
                print(f"  [WARN] Skipping empty clip {cm['id']}: h={len(h_frames)} v={len(v_frames)}", flush=True)
                continue

            # 1.6s scene slate (24 frames)
            for i in range(24):
                a = min(1.0, i / 6.0) * min(1.0, (23 - i) / 6.0)
                write_frame(make_scene_slate(cm["slate_num"], cm["slate_title"], cm["slate_sub"], alpha_mult=a))

            dur_ms = min(h_frames[-1][0], v_frames[-1][0])
            n_clip_frames = max(1, int((dur_ms / 1000.0) * FPS))
            # Pick 3 evenly-spaced keyframes per clip to save into trailer_shots/!
            key_indices = {
                int(n_clip_frames * 0.18),
                int(n_clip_frames * 0.52),
                int(n_clip_frames * 0.84),
            }
            print(f"  Encoding {cm['id']}: {dur_ms/1000.0:.2f}s ({n_clip_frames} synced frames @ {FPS}fps)...", flush=True)
            for k in range(n_clip_frames):
                t_ms = int((k * 1000.0) / FPS)
                hf = nearest_frame(h_frames, t_ms)
                vf = nearest_frame(v_frames, t_ms)
                ih = Image.open(hf).convert("RGB")
                iv = Image.open(vf).convert("RGB")
                c_host_lbl = cm.get("host_tag") or host_lbl
                c_vm_lbl = cm.get("vm_tag") or vm_lbl
                comp = compose_sidebyside_frame(ih, iv, top_center, cm["lower_third"], c_host_lbl, c_vm_lbl)
                write_frame(comp)

                if k in key_indices:
                    shot_name = f"{cm['id']}_t{t_ms/1000.0:04.1f}s.png"
                    comp.save(SHOTS_DIR / shot_name)
                    gallery_shots.append((f"{cm['slate_num']} ({t_ms/1000.0:.1f}s) — {cm['slate_title']}", comp.copy()))

            report["clips"].append({
                "id": cm["id"],
                "duration_s": round(dur_ms / 1000.0, 2),
                "encoded_frames": n_clip_frames,
                "raw_host_frames": len(h_frames),
                "raw_vm_frames": len(v_frames),
            })

            # Save high-resolution 6-frame consecutive 0.30s Motion QA Strips & Mind Place Cabin QA shot!
            def _save_6frame_strip(frames_list, start_s: float, out_name: str, title: str):
                imgs = []
                for idx in range(6):
                    ts_ms = int((start_s + 0.25 + idx * 0.30) * 1000.0)
                    im = Image.open(nearest_frame(frames_list, ts_ms)).convert("RGB")
                    imgs.append((f"t={ts_ms/1000.0:.2f}s (+{0.25 + idx*0.30:.2f}s)", im))
                cols, rows = 3, 2
                tw, th, pad, hdr = 640, 360, 8, 40
                canvas = Image.new("RGB", (cols * tw + (cols + 1) * pad, hdr + rows * (th + 24 + pad) + pad), (10, 12, 17))
                dr = ImageDraw.Draw(canvas)
                dr.text((14, 10), title, font=FONT_LOWER, fill=(232, 168, 56))
                for idx, (lbl, im) in enumerate(imgs):
                    r, c = divmod(idx, cols)
                    x = pad + c * (tw + pad)
                    y = hdr + r * (th + 24 + pad)
                    canvas.paste(im.resize((tw, th), Image.Resampling.LANCZOS), (x, y))
                    dr.text((x + 6, y + th + 4), lbl, font=FONT_MONO_SM, fill=(215, 224, 236))
                canvas.save(SHOTS_DIR / out_name)
                print(f"  [QA STRIP] {SHOTS_DIR / out_name}", flush=True)

            if cm["id"] == "clip1_brightfalls_locomotion":
                _save_6frame_strip(
                    h_frames,
                    clip1_marks.get("vm_walk_s", 7.0),
                    "qa_clip1_saga_walk_host_pov.png",
                    "QA STRIP — HOST POV Watching VM Crimson Windbreaker Saga Walk (0.30s consecutive frames)",
                )
                _save_6frame_strip(
                    v_frames,
                    clip1_marks.get("host_walk_s", 3.0),
                    "qa_clip1_saga_walk_vm_pov.png",
                    "QA STRIP — VM POV Watching Host FBI Jacket Saga Walk (0.30s consecutive frames)",
                )
            elif cm["id"] == "clip2_mind_place":
                mp_t_ms = int((clip2_marks.get("in_cabin_s", 5.8) + 0.6) * 1000.0)
                ih_mp = Image.open(nearest_frame(h_frames, mp_t_ms)).convert("RGB")
                iv_mp = Image.open(nearest_frame(v_frames, mp_t_ms)).convert("RGB")
                # Compute VM Mind Place mean luma (white screen would be > 220; real wooden cabin is ~20-120!)
                gray_mp = iv_mp.convert("L")
                vm_luma = sum(gray_mp.getdata()) / float(gray_mp.width * gray_mp.height)
                report.setdefault("mind_place_check", {})["vm_mean_luma"] = round(vm_luma, 1)
                print(f"  [QA MIND PLACE] t={mp_t_ms/1000.0:.2f}s VM cabin mean_luma={vm_luma:.1f} (real wooden cabin < 160)", flush=True)
                comp_mp = compose_sidebyside_frame(ih_mp, iv_mp, top_center, cm["lower_third"], cm.get("host_tag") or host_lbl, cm.get("vm_tag") or vm_lbl)
                comp_mp.save(SHOTS_DIR / "qa_clip2_mindplace_cabin.png")
                print(f"  [QA MIND PLACE SHOT] {SHOTS_DIR / 'qa_clip2_mindplace_cabin.png'}", flush=True)
            elif cm["id"] == "clip4_darkplace_combat":
                _save_6frame_strip(
                    h_frames,
                    clip4_marks.get("vm_walk_s", 1.8),
                    "qa_clip4_alan_walk_host_pov.png",
                    "QA STRIP — HOST POV Watching VM Celebrity Suit Alan Walk in Dark Place (0.30s frames)",
                )
                _save_6frame_strip(
                    v_frames,
                    clip4_marks.get("host_walk_s", 5.8),
                    "qa_clip4_alan_walk_vm_pov.png",
                    "QA STRIP — VM POV Watching Host AW1 Classic Alan Walk in Dark Place (0.30s frames)",
                )

        # 3. Outro Telemetry Card (3.6s = 54 frames)
        tel = report.get("telemetry", {})
        h_avg = tel.get("host_latency", {}).get("avg_ms", -1.0)
        v_avg = tel.get("vm_latency", {}).get("avg_ms", -1.0)
        tot_pkts = int(tel.get("host_packets_rx", 0)) + int(tel.get("vm_packets_rx", 0))
        outro_detail = (
            f"REAL STEAM LOBBY {host_lobby_id}  •  AVG RTT {h_avg:.1f} / {v_avg:.1f} ms  •  "
            f"{tot_pkts:,} RELAYED PACKETS  •  0 DROPS"
        )
        for i in range(54):
            a = min(1.0, i / 10.0) * min(1.0, (53 - i) / 12.0)
            write_frame(
                make_title_card(
                    "PLAY START TO FINISH IN CO-OP",
                    "Direct UDP  &  Steam Spacewar (AppID 480)  •  Zero Port Forwarding",
                    outro_detail,
                    accent_tag="[F6] SYNC   •   [F7] WARP   •   [F8] HUD   •   [F9] DEBUG   •   [F10] REJOIN",
                    alpha_mult=a,
                )
            )

        ff.stdin.close()
        _, ff_err = ff.communicate(timeout=180)
        assert ff.returncode == 0, f"ffmpeg failed:\n{ff_err.decode(errors='replace')}"

        # Also build a crisp Contact Sheet Overview PNG of ALL 12 trailer keyframes (all 4 scenes)!
        sheet_path = SHOTS_DIR / "trailer_overview_gallery.png"
        make_contact_sheet(
            gallery_shots,
            sheet_path,
            f"Alan Wake 2 Co-op Mod — Live 2-Machine Steam Spacewar (480) Trailer Keyframes | Avg RTT {h_avg:.1f}ms",
        )

        # Copy MP4 to <VM_ROOT> as well for convenience
        shutil.copy2(OUT_MP4, VM_ROOT / "aw2_coop_live_trailer.mp4")

        report["ok"] = True
        report["mp4_path"] = str(OUT_MP4)
        report["mp4_size_mb"] = round(OUT_MP4.stat().st_size / (1024 * 1024), 2)
        report["total_frames"] = total_out_frames
        report["duration_s"] = round(total_out_frames / FPS, 2)
        report["gallery_sheet"] = str(sheet_path)
        report["keyframe_count"] = len(gallery_shots)
        REPORT_PATH.write_text(json.dumps(report, indent=2), encoding="utf-8")

        print(f"\n=== [6/6] LIVE TWO-MACHINE TRAILER COMPLETE! ===", flush=True)
        print(f"  MP4 Video : {OUT_MP4} ({report['mp4_size_mb']} MB, {report['duration_s']}s @ {FPS}fps)", flush=True)
        print(f"  Gallery   : {sheet_path} ({len(gallery_shots)} keyframes in {SHOTS_DIR})", flush=True)
        print(f"  Report    : {REPORT_PATH}", flush=True)
        return 0
    finally:
        for tp in (tunnel_bridge, tunnel_rec):
            if tp and tp.poll() is None:
                tp.terminate()
        p2.stop_proc(proc_h)
        try:
            vm.run_ps(
                "Stop-Process -Name AlanWake2,pythonw -Force -ErrorAction SilentlyContinue; "
                "Remove-Item C:\\AW2Coop\\aw2_coop.ini -Force -ErrorAction SilentlyContinue"
            )
        except Exception:
            pass
        for fname in ("aw2_coop.ini", "steam_api64.dll", "steam_appid.txt"):
            fp = host_dir / fname
            if fp.exists():
                fp.unlink()
        gameslot.release(owner=owner)
        p2.verify_original_manifest("trailer_post")


if __name__ == "__main__":
    raise SystemExit(main())
