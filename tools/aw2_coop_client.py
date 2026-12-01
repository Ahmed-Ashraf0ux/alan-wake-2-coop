#!/usr/bin/env python3
"""Alan Wake 2 — Minimal Steam Co-op Launcher.

Clean, Steam-only, zero-clutter desktop client inspired by Alan Wake 2's
in-game noir aesthetic. Works both from source and as a frozen PyInstaller .exe
with bundled mod binaries in ./mod/.
"""
from __future__ import annotations

import argparse
import ctypes
import ctypes.wintypes
import json
import math
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

import tkinter as tk
from tkinter import filedialog, messagebox, ttk
from PIL import Image, ImageDraw, ImageTk

# ---------------------------------------------------------------------------
# Paths & Standalone Resource Discovery
# ---------------------------------------------------------------------------
IS_FROZEN = bool(getattr(sys, "frozen", False))
APP_DIR = Path(sys.executable).resolve().parent if IS_FROZEN else Path(__file__).resolve().parents[1]
SETTINGS_DIR = Path(os.environ.get("LOCALAPPDATA", str(Path.home()))) / "AW2Coop"
SETTINGS_PATH = SETTINGS_DIR / "launcher_settings.json"

EXPECTED_EXE = "AlanWake2.exe"
MOD_FILES = ("XInput1_4.dll", "aw2_coop_core.dll", "steam_api64.dll")
OPTIONAL_MOD_FILES = ("known_global_facts.txt",)

SAGA_OUTFITS = [
    (0, "FBI Jacket (Default)"),
    (1, "Crimson Windbreaker (Deluxe)"),
    (2, "Olive Rain Parka"),
    (3, "Oh Deer Diner Sweater"),
    (4, "FBI Jacket — Diner Variant"),
    (5, "Mind Place Sweater"),
]

ALAN_OUTFITS = [
    (0, "Tweed Suit (Default)"),
    (1, "Celebrity Suit (Deluxe)"),
    (2, "AW1 Classic Jacket & Hoodie"),
    (3, "Tweed Suit — No Satchel"),
]

# ---------------------------------------------------------------------------
# Alan Wake 2 Noir Palette
# ---------------------------------------------------------------------------
BG = "#08080A"           # Pitch Dark Place obsidian
SURFACE = "#101014"      # Matte dark charcoal
INPUT_BG = "#15151A"     # Quiet recessed field
BORDER = "#24242B"       # Razor-thin hairline
BORDER_FOCUS = "#4A453B"
TEXT = "#F2EFE9"         # Bone white (AW2 title cards)
TEXT_SUB = "#8A8780"     # Muted ash
TEXT_DIM = "#52504B"     # Subtle whisper
GOLD = "#D6B16A"         # Warm tungsten flashlight gold
GOLD_HOVER = "#E4C483"
GOLD_TEXT = "#0A0907"
CRIMSON = "#B84747"      # Restrained Dark Place red
SAGE = "#6FA883"         # Quiet muted confirmation green


def find_mod_payload_dir() -> Optional[Path]:
    """Locate the directory containing XInput1_4.dll, aw2_coop_core.dll, steam_api64.dll."""
    candidates: List[Path] = [
        APP_DIR / "mod",
        APP_DIR / "bin",
        APP_DIR / "build" / "bin",
    ]
    if hasattr(sys, "_MEIPASS"):
        candidates.insert(0, Path(sys._MEIPASS) / "mod")  # type: ignore[attr-defined]
    for c in candidates:
        if (c / "XInput1_4.dll").exists() and (c / "aw2_coop_core.dll").exists():
            return c
    return None


def find_steam_api_dll() -> Optional[Path]:
    mod_dir = find_mod_payload_dir()
    candidates: List[Path] = []
    if mod_dir:
        candidates.append(mod_dir / "steam_api64.dll")
    candidates.extend([
        APP_DIR / "mod" / "steam_api64.dll",
        APP_DIR / "local" / "steam_redist" / "steam_api64.dll",
    ])
    for c in candidates:
        if c.exists():
            return c
    return None


def find_known_facts_file() -> Optional[Path]:
    mod_dir = find_mod_payload_dir()
    candidates: List[Path] = []
    if mod_dir:
        candidates.append(mod_dir / "known_global_facts.txt")
    candidates.extend([
        APP_DIR / "mod" / "known_global_facts.txt",
        APP_DIR / "local" / "known_global_facts.txt",
        APP_DIR / "build" / "bin" / "known_global_facts.txt",
    ])
    for c in candidates:
        if c.exists():
            return c
    return None


def detect_epic_install_dir() -> Optional[Path]:
    """Read Epic Games Launcher manifests to auto-detect Alan Wake 2 cleanly."""
    manifests_dir = Path(os.environ.get("PROGRAMDATA", r"C:\ProgramData")) / "Epic" / "EpicGamesLauncher" / "Data" / "Manifests"
    if not manifests_dir.exists():
        return None
    try:
        for item in manifests_dir.glob("*.item"):
            try:
                data = json.loads(item.read_text(encoding="utf-8", errors="ignore"))
                name = str(data.get("DisplayName", "")).lower()
                loc = str(data.get("InstallLocation", ""))
                if "alan wake 2" in name and loc:
                    p = Path(loc)
                    if (p / EXPECTED_EXE).exists():
                        return p
            except Exception:
                continue
    except Exception:
        pass
    return None


def detect_game_dir() -> str:
    epic = detect_epic_install_dir()
    if epic:
        return str(epic)
    common = [
        Path(r"C:\Program Files\Epic Games\AlanWake2"),
        Path(r"D:\Games\AlanWake2"),
        Path(r"C:\Games\AlanWake2"),
        Path(r"E:\Games\AlanWake2"),
        Path(r"D:\Epic Games\AlanWake2"),
    ]
    for c in common:
        if (c / EXPECTED_EXE).exists():
            return str(c)
    return ""


def is_steam_running() -> bool:
    try:
        out = subprocess.check_output(
            ["tasklist", "/FI", "IMAGENAME eq steam.exe", "/NH"],
            creationflags=0x08000000,
            text=True,
            timeout=3,
        )
        return "steam.exe" in out.lower()
    except Exception:
        return False


def is_mod_installed(game_dir: Path) -> bool:
    return (
        (game_dir / EXPECTED_EXE).exists()
        and (game_dir / "XInput1_4.dll").exists()
        and (game_dir / "aw2_coop_core.dll").exists()
    )


def install_or_update_mod(game_dir: Path) -> Tuple[bool, str]:
    if not (game_dir / EXPECTED_EXE).exists():
        return False, "AlanWake2.exe not found in the selected folder."
    payload = find_mod_payload_dir()
    if payload is None:
        return False, "Mod files (XInput1_4.dll / aw2_coop_core.dll) are missing from the launcher folder."
    try:
        for fname in ("XInput1_4.dll", "aw2_coop_core.dll"):
            src = payload / fname
            dst = game_dir / fname
            if not dst.exists() or src.stat().st_size != dst.stat().st_size or src.read_bytes() != dst.read_bytes():
                shutil.copy2(src, dst)

        steam_dll = find_steam_api_dll()
        if steam_dll and steam_dll.exists():
            dst_steam = game_dir / "steam_api64.dll"
            if not dst_steam.exists() or steam_dll.stat().st_size != dst_steam.stat().st_size:
                shutil.copy2(steam_dll, dst_steam)

        facts = find_known_facts_file()
        if facts and facts.exists():
            dst_facts = game_dir / "known_global_facts.txt"
            if not dst_facts.exists() or facts.stat().st_size != dst_facts.stat().st_size:
                shutil.copy2(facts, dst_facts)

        # Steam Spacewar AppID (480) required for zero-port-forwarding Valve SDR relay
        (game_dir / "steam_appid.txt").write_text("480\n", encoding="utf-8")
        return True, "Mod installed and up to date."
    except PermissionError:
        return False, "Could not update mod files — close Alan Wake 2 first."
    except Exception as exc:
        return False, f"Install failed: {exc}"


def uninstall_mod(game_dir: Path) -> Tuple[bool, str]:
    removed: List[str] = []
    try:
        for fname in ("XInput1_4.dll", "aw2_coop_core.dll", "aw2_coop.ini", "known_global_facts.txt", "steam_appid.txt"):
            p = game_dir / fname
            if p.exists():
                p.unlink()
                removed.append(fname)
        return True, f"Removed {len(removed)} co-op files." if removed else "No co-op files found."
    except PermissionError:
        return False, "Close Alan Wake 2 before uninstalling."
    except Exception as exc:
        return False, f"Uninstall failed: {exc}"


def write_steam_coop_ini(
    game_dir: Path,
    role: str,
    lobby_code: str,
    password: str,
    saga_outfit: int,
    alan_outfit: int,
) -> Path:
    role_clean = "client" if role.lower() == "join" else "host"
    target_clean = lobby_code.strip() if role_clean == "client" else ""
    lines = [
        "# Alan Wake 2 Co-op — Steam Session Config",
        "enabled = 1",
        "transport = steam",
        f"role = {role_clean}",
        "port = 27015",
        f"target = {target_clean}",
        f"session_password = {password.strip()}",
        "partner_model = match",
        f"saga_outfit = {int(saga_outfit)}",
        f"alan_outfit = {int(alan_outfit)}",
        "auto_reconnect = 1",
        "debug_menu = 0",
        "hud_overlay = 1",
        "auto_dismiss_loading = 1",
    ]
    ini_path = game_dir / "aw2_coop.ini"
    ini_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return ini_path


def load_settings() -> Dict[str, Any]:
    defaults: Dict[str, Any] = {
        "game_dir": detect_game_dir(),
        "mode": "host",
        "lobby_code": "",
        "password": "",
        "saga_outfit": 0,
        "alan_outfit": 0,
    }
    if SETTINGS_PATH.exists():
        try:
            saved = json.loads(SETTINGS_PATH.read_text(encoding="utf-8"))
            if isinstance(saved, dict):
                defaults.update(saved)
        except Exception:
            pass
    if not defaults.get("game_dir") or not (Path(defaults["game_dir"]) / EXPECTED_EXE).exists():
        detected = detect_game_dir()
        if detected:
            defaults["game_dir"] = detected
    return defaults


def save_settings(data: Dict[str, Any]) -> None:
    try:
        SETTINGS_DIR.mkdir(parents=True, exist_ok=True)
        SETTINGS_PATH.write_text(json.dumps(data, indent=2), encoding="utf-8")
    except Exception:
        pass


# ---------------------------------------------------------------------------
# Minimalist Spiral Emblem & Icon Generator (Anti-aliased Supersampled PIL)
# ---------------------------------------------------------------------------
def render_spiral_image(size: int = 44, bg_rgba: Tuple[int, int, int, int] = (8, 8, 10, 255)) -> Image.Image:
    """Draw a crisp, restrained Alan Wake 2 double-spiral emblem."""
    scale = 4
    s = size * scale
    img = Image.new("RGBA", (s, s), bg_rgba)
    draw = ImageDraw.Draw(img)
    cx, cy = s / 2.0, s / 2.0
    max_r = s * 0.42

    # Subtle outer ring
    ring_pad = s * 0.06
    draw.ellipse([ring_pad, ring_pad, s - ring_pad, s - ring_pad], outline=(62, 58, 52, 200), width=max(2, scale))

    # Crisp logarithmic-like spiral (it's not a loop, it's a spiral)
    pts: List[Tuple[float, float]] = []
    turns = 2.65
    steps = 220
    for i in range(steps + 1):
        t = i / steps
        theta = t * turns * 2.0 * math.pi - math.pi / 2.0
        r = (t ** 0.92) * max_r
        pts.append((cx + r * math.cos(theta), cy + r * math.sin(theta)))

    for i in range(len(pts) - 1):
        t = i / len(pts)
        # Blend from warm tungsten center to crisp bone-white outer edge
        red = int(214 + (242 - 214) * t)
        grn = int(177 + (239 - 177) * t)
        blu = int(106 + (233 - 106) * t)
        w = max(2, int((1.5 + 1.3 * t) * scale))
        draw.line([pts[i], pts[i + 1]], fill=(red, grn, blu, 255), width=w)

    return img.resize((size, size), Image.Resampling.LANCZOS)


def ensure_app_icon() -> Optional[Path]:
    try:
        SETTINGS_DIR.mkdir(parents=True, exist_ok=True)
        ico_path = SETTINGS_DIR / "aw2_spiral.ico"
        img64 = render_spiral_image(64, (8, 8, 10, 255))
        img32 = render_spiral_image(32, (8, 8, 10, 255))
        img16 = render_spiral_image(16, (8, 8, 10, 255))
        img64.save(ico_path, format="ICO", sizes=[(64, 64), (32, 32), (16, 16)], append_images=[img32, img16])
        return ico_path
    except Exception:
        return None


def enable_windows_dark_titlebar(root: tk.Tk) -> None:
    if sys.platform != "win32":
        return
    try:
        root.update_idletasks()
        hwnd = ctypes.windll.user32.GetParent(root.winfo_id()) or root.winfo_id()
        val = ctypes.c_int(1)
        # DWMWA_USE_IMMERSIVE_DARK_MODE (20 on Win10 2004+ / Win11, 19 on older Win10)
        ctypes.windll.dwmapi.DwmSetWindowAttribute(hwnd, 20, ctypes.byref(val), ctypes.sizeof(val))
        ctypes.windll.dwmapi.DwmSetWindowAttribute(hwnd, 19, ctypes.byref(val), ctypes.sizeof(val))
        # Match caption bar color to #08080A (COLORREF = 0x000A0808) on Win11
        caption_col = ctypes.c_int(0x000A0808)
        ctypes.windll.dwmapi.DwmSetWindowAttribute(hwnd, 35, ctypes.byref(caption_col), ctypes.sizeof(caption_col))
    except Exception:
        pass


# ---------------------------------------------------------------------------
# Lightweight Bridge Poller (Quietly reads Steam Lobby ID & Partner State)
# ---------------------------------------------------------------------------
def _poll_local_bridge(port: int = 39010) -> Optional[Dict[str, Any]]:
    """Read live Steam Lobby ID & peer status if AW2 is running with the bridge."""
    try:
        with socket.create_connection(("127.0.0.1", port), timeout=0.35) as s:
            s.settimeout(0.5)
            req = json.dumps({"jsonrpc": "2.0", "id": 1, "method": "exec", "params": {"cmd": "net.status"}}) + "\n"
            s.sendall(req.encode("utf-8"))
            raw = b""
            while b"\n" not in raw:
                chunk = s.recv(8192)
                if not chunk:
                    break
                raw += chunk
            msg = json.loads(raw.decode("utf-8", errors="ignore").splitlines()[0])
            res = msg.get("result")
            if isinstance(res, dict):
                out = res.get("output") or res.get("body") or res
                if isinstance(out, str):
                    return json.loads(out)
                if isinstance(out, dict):
                    return out
    except Exception:
        pass
    return None


# ---------------------------------------------------------------------------
# Minimalist Alan Wake 2 Co-op App
# ---------------------------------------------------------------------------
class AW2CoopApp:
    def __init__(self, root: tk.Tk, demo_live: bool = False) -> None:
        self.root = root
        self.demo_live = demo_live
        self.settings = load_settings()

        self.root.title("Alan Wake 2 — Co-op")
        self.root.configure(bg=BG)
        self.root.resizable(False, False)

        W, H = 440, 648
        sw = self.root.winfo_screenwidth()
        sh = self.root.winfo_screenheight()
        self.root.geometry(f"{W}x{H}+{(sw - W) // 2}+{(sh - H) // 2}")

        ico = ensure_app_icon()
        if ico and ico.exists():
            try:
                self.root.iconbitmap(str(ico))
            except Exception:
                pass

        self.mode_var = tk.StringVar(value=self.settings.get("mode", "host"))
        self.game_dir_var = tk.StringVar(value=self.settings.get("game_dir", ""))
        self.lobby_var = tk.StringVar(value=self.settings.get("lobby_code", ""))
        self.password_var = tk.StringVar(value=self.settings.get("password", ""))
        self.show_pw_var = tk.BooleanVar(value=False)

        self.saga_var = tk.StringVar(value=self._outfit_label(SAGA_OUTFITS, int(self.settings.get("saga_outfit", 0))))
        self.alan_var = tk.StringVar(value=self._outfit_label(ALAN_OUTFITS, int(self.settings.get("alan_outfit", 0))))

        self.live_lobby_id: str = "109775241240274804" if demo_live else ""
        self.live_connected: bool = bool(demo_live)
        self.stop_poll = threading.Event()

        self._configure_ttk()
        self._build_ui()
        enable_windows_dark_titlebar(self.root)
        self._refresh_mode_ui()
        self._refresh_footer_status()

        if not demo_live:
            threading.Thread(target=self._poll_loop, daemon=True).start()
        else:
            self._update_live_bar("109775241240274804", True, "Partner connected")

        self.root.protocol("WM_DELETE_WINDOW", self._on_close)

    @staticmethod
    def _outfit_label(items: List[Tuple[int, str]], idx: int) -> str:
        for i, label in items:
            if i == idx:
                return label
        return items[0][1]

    @staticmethod
    def _outfit_index(items: List[Tuple[int, str]], label: str) -> int:
        for i, lbl in items:
            if lbl == label:
                return i
        return 0

    def _configure_ttk(self) -> None:
        style = ttk.Style(self.root)
        try:
            style.theme_use("clam")
        except Exception:
            pass
        style.configure(
            "AW2.TCombobox",
            fieldbackground=INPUT_BG,
            background=SURFACE,
            foreground=TEXT,
            arrowcolor=TEXT_SUB,
            bordercolor=BORDER,
            lightcolor=BORDER,
            darkcolor=BORDER,
            padding=6,
        )
        style.map(
            "AW2.TCombobox",
            fieldbackground=[("readonly", INPUT_BG)],
            foreground=[("readonly", TEXT)],
            selectbackground=[("readonly", INPUT_BG)],
            selectforeground=[("readonly", TEXT)],
        )
        self.root.option_add("*TCombobox*Listbox.background", SURFACE)
        self.root.option_add("*TCombobox*Listbox.foreground", TEXT)
        self.root.option_add("*TCombobox*Listbox.selectBackground", GOLD)
        self.root.option_add("*TCombobox*Listbox.selectForeground", GOLD_TEXT)

    def _build_ui(self) -> None:
        outer = tk.Frame(self.root, bg=BG, padx=32, pady=26)
        outer.pack(fill="both", expand=True)

        # ---- Header: Spiral Mark + Stark Tracked AW2 Title ----
        hdr = tk.Frame(outer, bg=BG)
        hdr.pack(fill="x", pady=(0, 22))

        spiral_img = render_spiral_image(42, (8, 8, 10, 255))
        self._spiral_tk = ImageTk.PhotoImage(spiral_img)
        tk.Label(hdr, image=self._spiral_tk, bg=BG, bd=0).pack(side="left", padx=(0, 14))

        title_col = tk.Frame(hdr, bg=BG)
        title_col.pack(side="left", fill="y")
        tk.Label(
            title_col,
            text="A L A N   W A K E   2",
            font=("Segoe UI Semibold", 13),
            fg=TEXT,
            bg=BG,
        ).pack(anchor="w")
        tk.Label(
            title_col,
            text="S T E A M   C O - O P",
            font=("Segoe UI", 8),
            fg=TEXT_SUB,
            bg=BG,
        ).pack(anchor="w", pady=(2, 0))

        self.steam_dot = tk.Label(hdr, text="●  Steam", font=("Segoe UI", 8), fg=SAGE, bg=BG)
        self.steam_dot.pack(side="right", anchor="n", pady=(4, 0))

        # Hairline divider
        tk.Frame(outer, bg=BORDER, height=1).pack(fill="x", pady=(0, 20))

        # ---- Minimalist HOST / JOIN Segmented Tabs ----
        tabs = tk.Frame(outer, bg=BG)
        tabs.pack(fill="x", pady=(0, 22))
        tabs.columnconfigure(0, weight=1)
        tabs.columnconfigure(1, weight=1)

        self.btn_host_tab = tk.Button(
            tabs,
            text="H O S T",
            font=("Segoe UI Semibold", 9),
            bd=0,
            relief="flat",
            cursor="hand2",
            pady=9,
            command=lambda: self._set_mode("host"),
        )
        self.btn_host_tab.grid(row=0, column=0, sticky="ew")

        self.btn_join_tab = tk.Button(
            tabs,
            text="J O I N",
            font=("Segoe UI Semibold", 9),
            bd=0,
            relief="flat",
            cursor="hand2",
            pady=9,
            command=lambda: self._set_mode("join"),
        )
        self.btn_join_tab.grid(row=0, column=1, sticky="ew")

        self.tab_ind_host = tk.Frame(tabs, height=2, bg=GOLD)
        self.tab_ind_host.grid(row=1, column=0, sticky="ew")
        self.tab_ind_join = tk.Frame(tabs, height=2, bg=BORDER)
        self.tab_ind_join.grid(row=1, column=1, sticky="ew")

        # ---- Session Fields Container ----
        self.fields_frame = tk.Frame(outer, bg=BG)
        self.fields_frame.pack(fill="x")

        # Lobby Code (shown only in JOIN mode)
        self.join_code_box = tk.Frame(self.fields_frame, bg=BG)
        tk.Label(
            self.join_code_box,
            text="LOBBY CODE",
            font=("Segoe UI", 8),
            fg=TEXT_SUB,
            bg=BG,
        ).pack(anchor="w", pady=(0, 6))

        code_row = tk.Frame(self.join_code_box, bg=INPUT_BG, highlightbackground=BORDER, highlightthickness=1)
        code_row.pack(fill="x", pady=(0, 16))
        self.lobby_entry = tk.Entry(
            code_row,
            textvariable=self.lobby_var,
            font=("Consolas", 10),
            fg=TEXT,
            bg=INPUT_BG,
            insertbackground=GOLD,
            bd=0,
            relief="flat",
        )
        self.lobby_entry.pack(side="left", fill="x", expand=True, padx=12, pady=10)
        tk.Button(
            code_row,
            text="Paste",
            font=("Segoe UI", 8),
            fg=TEXT_SUB,
            bg=INPUT_BG,
            activeforeground=TEXT,
            activebackground=SURFACE,
            bd=0,
            cursor="hand2",
            padx=10,
            command=self._paste_lobby_code,
        ).pack(side="right", padx=(0, 4))

        # Session Password (optional in both HOST and JOIN)
        tk.Label(
            self.fields_frame,
            text="PASSWORD  (OPTIONAL)",
            font=("Segoe UI", 8),
            fg=TEXT_SUB,
            bg=BG,
        ).pack(anchor="w", pady=(0, 6))

        pw_row = tk.Frame(self.fields_frame, bg=INPUT_BG, highlightbackground=BORDER, highlightthickness=1)
        pw_row.pack(fill="x", pady=(0, 18))
        self.pw_entry = tk.Entry(
            pw_row,
            textvariable=self.password_var,
            font=("Segoe UI", 10),
            fg=TEXT,
            bg=INPUT_BG,
            insertbackground=GOLD,
            show="•",
            bd=0,
            relief="flat",
        )
        self.pw_entry.pack(side="left", fill="x", expand=True, padx=12, pady=10)
        self.btn_pw_toggle = tk.Button(
            pw_row,
            text="Show",
            font=("Segoe UI", 8),
            fg=TEXT_SUB,
            bg=INPUT_BG,
            activeforeground=TEXT,
            activebackground=SURFACE,
            bd=0,
            cursor="hand2",
            padx=10,
            command=self._toggle_pw,
        )
        self.btn_pw_toggle.pack(side="right", padx=(0, 4))

        # ---- Outfits (Clean 2-Column Row) ----
        outfits = tk.Frame(outer, bg=BG)
        outfits.pack(fill="x", pady=(0, 24))
        outfits.columnconfigure(0, weight=1)
        outfits.columnconfigure(1, weight=1)

        tk.Label(outfits, text="SAGA OUTFIT", font=("Segoe UI", 8), fg=TEXT_SUB, bg=BG).grid(row=0, column=0, sticky="w", pady=(0, 6))
        tk.Label(outfits, text="ALAN OUTFIT", font=("Segoe UI", 8), fg=TEXT_SUB, bg=BG).grid(row=0, column=1, sticky="w", padx=(12, 0), pady=(0, 6))

        self.saga_combo = ttk.Combobox(
            outfits,
            textvariable=self.saga_var,
            values=[lbl for _, lbl in SAGA_OUTFITS],
            state="readonly",
            style="AW2.TCombobox",
            font=("Segoe UI", 9),
        )
        self.saga_combo.grid(row=1, column=0, sticky="ew")

        self.alan_combo = ttk.Combobox(
            outfits,
            textvariable=self.alan_var,
            values=[lbl for _, lbl in ALAN_OUTFITS],
            state="readonly",
            style="AW2.TCombobox",
            font=("Segoe UI", 9),
        )
        self.alan_combo.grid(row=1, column=1, sticky="ew", padx=(12, 0))

        # ---- Primary Launch CTA ----
        self.launch_btn = tk.Button(
            outer,
            text="H O S T   &   L A U N C H",
            font=("Segoe UI Semibold", 10),
            fg=GOLD_TEXT,
            bg=GOLD,
            activeforeground=GOLD_TEXT,
            activebackground=GOLD_HOVER,
            bd=0,
            relief="flat",
            cursor="hand2",
            pady=13,
            command=self._on_launch,
        )
        self.launch_btn.pack(fill="x", pady=(0, 18))
        self.launch_btn.bind("<Enter>", lambda _e: self.launch_btn.configure(bg=GOLD_HOVER))
        self.launch_btn.bind("<Leave>", lambda _e: self.launch_btn.configure(bg=GOLD))

        # ---- Quiet Live Session Strip (Lobby Code when Hosting / Connection State) ----
        self.live_box = tk.Frame(outer, bg=SURFACE, highlightbackground=BORDER, highlightthickness=1, padx=14, pady=12)
        self.live_box.pack(fill="x", pady=(0, 18))

        live_top = tk.Frame(self.live_box, bg=SURFACE)
        live_top.pack(fill="x")
        self.live_title_lbl = tk.Label(live_top, text="STEAM LOBBY", font=("Segoe UI", 8), fg=TEXT_SUB, bg=SURFACE)
        self.live_title_lbl.pack(side="left")
        self.live_state_lbl = tk.Label(live_top, text="Ready to launch", font=("Segoe UI", 8), fg=TEXT_DIM, bg=SURFACE)
        self.live_state_lbl.pack(side="right")

        self.live_bot = tk.Frame(self.live_box, bg=SURFACE)
        self.live_bot.pack(fill="x", pady=(6, 0))
        self.lobby_code_display = tk.Label(
            self.live_bot,
            text="Created automatically on launch",
            font=("Consolas", 10),
            fg=TEXT_SUB,
            bg=SURFACE,
        )
        self.lobby_code_display.pack(side="left")

        self.copy_code_btn = tk.Button(
            self.live_bot,
            text="Copy",
            font=("Segoe UI Semibold", 8),
            fg=TEXT,
            bg=INPUT_BG,
            activeforeground=GOLD,
            activebackground=BORDER,
            bd=0,
            cursor="hand2",
            padx=10,
            pady=3,
            command=self._copy_live_lobby,
        )
        self.copy_code_btn.pack(side="right")

        # ---- Quiet Footer: Game Folder + Uninstall + Hotkey Whisper ----
        spacer = tk.Frame(outer, bg=BG)
        spacer.pack(fill="both", expand=True)

        tk.Frame(outer, bg=BORDER, height=1).pack(fill="x", pady=(0, 12))

        foot1 = tk.Frame(outer, bg=BG)
        foot1.pack(fill="x")
        self.game_status_lbl = tk.Label(foot1, text="", font=("Segoe UI", 8), fg=TEXT_SUB, bg=BG, anchor="w")
        self.game_status_lbl.pack(side="left", fill="x", expand=True)

        self.uninstall_btn = tk.Button(
            foot1,
            text="Uninstall",
            font=("Segoe UI", 8),
            fg=TEXT_DIM,
            bg=BG,
            activeforeground=CRIMSON,
            activebackground=BG,
            bd=0,
            cursor="hand2",
            padx=6,
            command=self._on_uninstall,
        )
        self.uninstall_btn.pack(side="right")

        tk.Button(
            foot1,
            text="Change Folder",
            font=("Segoe UI", 8),
            fg=TEXT_SUB,
            bg=BG,
            activeforeground=TEXT,
            activebackground=BG,
            bd=0,
            cursor="hand2",
            padx=6,
            command=self._browse_game_dir,
        ).pack(side="right")

        tk.Label(
            outer,
            text="In-game:   F7 Warp to Partner   ·   F10 Rejoin",
            font=("Segoe UI", 8),
            fg=TEXT_DIM,
            bg=BG,
        ).pack(anchor="w", pady=(8, 0))

    # -----------------------------------------------------------------------
    # UI State & Actions
    # -----------------------------------------------------------------------
    def _set_mode(self, mode: str) -> None:
        self.mode_var.set(mode)
        self._refresh_mode_ui()
        self._persist()

    def _refresh_mode_ui(self) -> None:
        is_host = self.mode_var.get() == "host"
        if is_host:
            self.btn_host_tab.configure(fg=TEXT, bg=BG)
            self.btn_join_tab.configure(fg=TEXT_DIM, bg=BG)
            self.tab_ind_host.configure(bg=GOLD)
            self.tab_ind_join.configure(bg=BORDER)
            self.join_code_box.pack_forget()
            self.launch_btn.configure(text="H O S T   &   L A U N C H")
            self.live_title_lbl.configure(text="YOUR LOBBY CODE")
            self.live_bot.pack(fill="x", pady=(6, 0))
            if not self.live_lobby_id:
                self.lobby_code_display.configure(text="Created automatically on launch", fg=TEXT_SUB)
        else:
            self.btn_host_tab.configure(fg=TEXT_DIM, bg=BG)
            self.btn_join_tab.configure(fg=TEXT, bg=BG)
            self.tab_ind_host.configure(bg=BORDER)
            self.tab_ind_join.configure(bg=GOLD)
            self.join_code_box.pack(fill="x", before=self.fields_frame.winfo_children()[1])
            self.launch_btn.configure(text="J O I N   &   L A U N C H")
            self.live_title_lbl.configure(text="STEAM SESSION")
            self.live_bot.pack_forget()

    def _refresh_footer_status(self) -> None:
        steam_ok = True if self.demo_live else is_steam_running()
        self.steam_dot.configure(
            text="●  Steam Ready" if steam_ok else "●  Start Steam",
            fg=SAGE if steam_ok else GOLD,
        )

        gdir_str = self.game_dir_var.get().strip()
        gdir = Path(gdir_str) if gdir_str else None
        if gdir and (gdir / EXPECTED_EXE).exists():
            installed = is_mod_installed(gdir)
            short = gdir.name if len(str(gdir)) > 32 else str(gdir)
            badge = "Ready" if installed else "Will install on launch"
            self.game_status_lbl.configure(text=f"{short}  ·  {badge}", fg=TEXT_SUB)
            self.uninstall_btn.configure(state="normal" if installed else "disabled")
        else:
            self.game_status_lbl.configure(text="Select your Alan Wake 2 folder", fg=GOLD)
            self.uninstall_btn.configure(state="disabled")

    def _toggle_pw(self) -> None:
        show = not self.show_pw_var.get()
        self.show_pw_var.set(show)
        self.pw_entry.configure(show="" if show else "•")
        self.btn_pw_toggle.configure(text="Hide" if show else "Show")

    def _paste_lobby_code(self) -> None:
        try:
            clip = self.root.clipboard_get().strip()
            if clip:
                self.lobby_var.set(clip)
        except Exception:
            pass

    def _copy_live_lobby(self) -> None:
        if not self.live_lobby_id:
            return
        try:
            self.root.clipboard_clear()
            self.root.clipboard_append(self.live_lobby_id)
            self.copy_code_btn.configure(text="Copied", fg=SAGE)
            self.root.after(1400, lambda: self.copy_code_btn.configure(text="Copy", fg=TEXT))
        except Exception:
            pass

    def _browse_game_dir(self) -> None:
        chosen = filedialog.askdirectory(title="Select Alan Wake 2 Install Folder")
        if chosen:
            p = Path(chosen)
            if not (p / EXPECTED_EXE).exists():
                messagebox.showerror("Alan Wake 2 Not Found", f"{EXPECTED_EXE} was not found in:\n{chosen}")
                return
            self.game_dir_var.set(str(p))
            self._persist()
            self._refresh_footer_status()

    def _on_uninstall(self) -> None:
        gdir_str = self.game_dir_var.get().strip()
        if not gdir_str:
            return
        if not messagebox.askyesno("Uninstall Co-op Mod", "Remove the Alan Wake 2 co-op mod files from your game folder?\n\nYour original game files and saves are never modified."):
            return
        ok, msg = uninstall_mod(Path(gdir_str))
        if ok:
            self.live_state_lbl.configure(text=msg, fg=TEXT_SUB)
        else:
            messagebox.showerror("Uninstall Failed", msg)
        self._refresh_footer_status()

    def _persist(self) -> None:
        save_settings({
            "game_dir": self.game_dir_var.get().strip(),
            "mode": self.mode_var.get(),
            "lobby_code": self.lobby_var.get().strip(),
            "password": self.password_var.get(),
            "saga_outfit": self._outfit_index(SAGA_OUTFITS, self.saga_var.get()),
            "alan_outfit": self._outfit_index(ALAN_OUTFITS, self.alan_var.get()),
        })

    def _on_launch(self) -> None:
        self._persist()
        gdir_str = self.game_dir_var.get().strip()
        if not gdir_str or not (Path(gdir_str) / EXPECTED_EXE).exists():
            self._browse_game_dir()
            gdir_str = self.game_dir_var.get().strip()
            if not gdir_str or not (Path(gdir_str) / EXPECTED_EXE).exists():
                return

        if not is_steam_running():
            messagebox.showwarning(
                "Steam Required",
                "Please open Steam and sign in first.\n\nAlan Wake 2 Co-op uses Steam Relay so neither player needs port forwarding.",
            )
            self._refresh_footer_status()
            return

        mode = self.mode_var.get()
        lobby_code = self.lobby_var.get().strip()
        if mode == "join" and not lobby_code:
            messagebox.showwarning("Lobby Code Needed", "Paste your friend's Steam Lobby Code before joining.")
            self.lobby_entry.focus_set()
            return

        gdir = Path(gdir_str)
        ok, msg = install_or_update_mod(gdir)
        if not ok:
            messagebox.showerror("Install Error", msg)
            return

        write_steam_coop_ini(
            game_dir=gdir,
            role=mode,
            lobby_code=lobby_code,
            password=self.password_var.get(),
            saga_outfit=self._outfit_index(SAGA_OUTFITS, self.saga_var.get()),
            alan_outfit=self._outfit_index(ALAN_OUTFITS, self.alan_var.get()),
        )
        self._refresh_footer_status()

        env = os.environ.copy()
        env["SteamAppId"] = "480"
        env["SteamGameId"] = "480"
        # Ensure real human players always have full mouse aim (never silent-window cursor guard)
        env["AW2_COOP_SILENT_WINDOW"] = "0"

        # Guest Save Isolation: keep Guest's solo campaign saves untouched when joining a friend!
        if mode == "join":
            guest_inst = SETTINGS_DIR / "guest_profile"
            guest_appdata = guest_inst / "appdata_local" / "Remedy" / "AlanWake2"
            guest_appdata.mkdir(parents=True, exist_ok=True)
            real_renderer = Path(os.environ.get("LOCALAPPDATA", "")) / "Remedy" / "AlanWake2" / "renderer.ini"
            if real_renderer.exists() and not (guest_appdata / "renderer.ini").exists():
                try:
                    shutil.copy2(real_renderer, guest_appdata / "renderer.ini")
                except Exception:
                    pass
            env["AW2_COOP_INSTANCE_DIR"] = str(guest_inst)

        try:
            subprocess.Popen([str(gdir / EXPECTED_EXE)], cwd=str(gdir), env=env)
            self.live_state_lbl.configure(text="Launching Alan Wake 2…", fg=GOLD)
        except Exception as exc:
            messagebox.showerror("Launch Failed", f"Could not start {EXPECTED_EXE}:\n{exc}")

    def _update_live_bar(self, lobby_id: str, connected: bool, status_text: str) -> None:
        self.live_lobby_id = lobby_id
        self.live_connected = connected
        if lobby_id:
            self.lobby_code_display.configure(text=lobby_id, fg=TEXT)
        self.live_state_lbl.configure(text=status_text, fg=SAGE if connected else GOLD)

    def _poll_loop(self) -> None:
        while not self.stop_poll.is_set():
            info = _poll_local_bridge(39010)
            if info:
                lobby = str(info.get("steam_lobby_id") or info.get("lobby_id") or "")
                peers = info.get("peers") or []
                connected = bool(peers) or bool(info.get("connected"))
                status = "Partner connected" if connected else ("Waiting for partner…" if self.mode_var.get() == "host" else "Connecting…")
                self.root.after(0, self._update_live_bar, lobby, connected, status)
            self.root.after(0, self._refresh_footer_status)
            self.stop_poll.wait(2.0)

    def _on_close(self) -> None:
        self.stop_poll.set()
        self._persist()
        self.root.destroy()


# ---------------------------------------------------------------------------
# Self-Test & Headless Screenshot Capture
# ---------------------------------------------------------------------------
def run_self_test() -> int:
    # 1. Verify Steam-only INI writer
    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        ini = write_steam_coop_ini(d, role="host", lobby_code="", password="SPIRAL", saga_outfit=1, alan_outfit=2)
        txt = ini.read_text(encoding="utf-8")
        assert "transport = steam" in txt
        assert "role = host" in txt
        assert "session_password = SPIRAL" in txt
        assert "saga_outfit = 1" in txt
        assert "alan_outfit = 2" in txt
        assert "debug_menu = 0" in txt

        ini_c = write_steam_coop_ini(d, role="join", lobby_code="109775241240274804", password="SPIRAL", saga_outfit=0, alan_outfit=0)
        txt_c = ini_c.read_text(encoding="utf-8")
        assert "role = client" in txt_c
        assert "target = 109775241240274804" in txt_c

    # 2. Verify spiral emblem renders cleanly
    im = render_spiral_image(64)
    assert im.size == (64, 64)

    # 3. Verify mod payload discovery in repo
    payload = find_mod_payload_dir()
    assert payload is not None, "Mod payload directory not found"

    print("AW2 Co-op Steam Client self-test: ALL PASSED")
    return 0


def capture_window_screenshot(out_path: Path, demo_live: bool = True, mode: str = "host") -> int:
    root = tk.Tk()
    app = AW2CoopApp(root, demo_live=demo_live)
    app._set_mode(mode)
    root.update_idletasks()
    root.update()
    time.sleep(0.25)

    hwnd = ctypes.windll.user32.GetParent(root.winfo_id()) or root.winfo_id()
    rect = ctypes.wintypes.RECT()
    ctypes.windll.user32.GetWindowRect(hwnd, ctypes.byref(rect))
    w, h = rect.right - rect.left, rect.bottom - rect.top

    gdi32 = ctypes.windll.gdi32
    user32 = ctypes.windll.user32
    hdc_win = user32.GetWindowDC(hwnd)
    hdc_mem = gdi32.CreateCompatibleDC(hdc_win)
    hbmp = gdi32.CreateCompatibleBitmap(hdc_win, w, h)
    gdi32.SelectObject(hdc_mem, hbmp)
    user32.PrintWindow(hwnd, hdc_mem, 2)

    class BITMAPINFOHEADER(ctypes.Structure):
        _fields_ = [
            ("biSize", ctypes.wintypes.DWORD), ("biWidth", ctypes.wintypes.LONG),
            ("biHeight", ctypes.wintypes.LONG), ("biPlanes", ctypes.wintypes.WORD),
            ("biBitCount", ctypes.wintypes.WORD), ("biCompression", ctypes.wintypes.DWORD),
            ("biSizeImage", ctypes.wintypes.DWORD), ("biXPelsPerMeter", ctypes.wintypes.LONG),
            ("biYPelsPerMeter", ctypes.wintypes.LONG), ("biClrUsed", ctypes.wintypes.DWORD),
            ("biClrImportant", ctypes.wintypes.DWORD),
        ]

    bmi = BITMAPINFOHEADER()
    bmi.biSize = ctypes.sizeof(BITMAPINFOHEADER)
    bmi.biWidth = w
    bmi.biHeight = -h
    bmi.biPlanes = 1
    bmi.biBitCount = 32
    buf = (ctypes.c_ubyte * (w * h * 4))()
    gdi32.GetDIBits(hdc_mem, hbmp, 0, h, buf, ctypes.byref(bmi), 0)
    im = Image.frombuffer("RGBA", (w, h), bytes(buf), "raw", "BGRA", 0, 1).convert("RGB")
    out_path.parent.mkdir(parents=True, exist_ok=True)
    im.save(out_path)

    gdi32.DeleteObject(hbmp)
    gdi32.DeleteDC(hdc_mem)
    user32.ReleaseDC(hwnd, hdc_win)
    root.destroy()
    print(f"Saved screenshot: {out_path} ({w}x{h})")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Alan Wake 2 — Steam Co-op Launcher")
    ap.add_argument("--self-test", action="store_true", help="Run automated self-test")
    ap.add_argument("--screenshot", type=str, default="", help="Render and save a screenshot of the launcher")
    ap.add_argument("--mode", choices=["host", "join"], default="host")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()
    if args.screenshot:
        return capture_window_screenshot(Path(args.screenshot), demo_live=True, mode=args.mode)

    root = tk.Tk()
    AW2CoopApp(root, demo_live=False)
    root.mainloop()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
