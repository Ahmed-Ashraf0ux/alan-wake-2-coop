#!/usr/bin/env python3
"""Build standalone, shareable Alan Wake 2 Steam Co-op release package.

Outputs:
  release/AW2-Coop/
    AW2-Coop.exe             (standalone frozen launcher — no Python required)
    mod/XInput1_4.dll        (loader)
    mod/aw2_coop_core.dll    (co-op core, verified TLS == (0, 0))
    mod/steam_api64.dll      (Valve Steamworks redistributable)
    mod/known_global_facts.txt
    README.txt
  release/AW2-Coop-Steam-v1.0.zip
"""
from __future__ import annotations

import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

import pefile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import aw2_coop_client as client  # type: ignore

RELEASE_ROOT = ROOT / "release"
STAGE_DIR = RELEASE_ROOT / "AW2-Coop"
BUILD_TMP = RELEASE_ROOT / "_pyinstaller_tmp"
ZIP_PATH = RELEASE_ROOT / "AW2-Coop-Steam-v1.0.zip"

README_TEXT = """ALAN WAKE 2 — STEAM CO-OP
=========================

HOW TO PLAY (2 PLAYERS, NO PORT FORWARDING)
-------------------------------------------
1. Make sure Steam is open and signed in on both PCs.
2. Extract this entire folder anywhere on your PC.
3. Run AW2-Coop.exe.
   - Your Alan Wake 2 folder is detected automatically (or click "Change Folder").
   - The mod files install/update automatically when you launch.
   - Your original game files and saves are never modified.

HOSTING
  1. Select HOST, set an optional password, pick your outfits, and click HOST & LAUNCH.
  2. Copy your Steam Lobby Code from the launcher and send it to your friend.

JOINING
  1. Select JOIN, paste your friend's Lobby Code (+ password if set), and click JOIN & LAUNCH.
  2. Once in the main menu, your game will automatically follow the host into their chapter.

IN-GAME CONTROLS
  F7   Warp to your partner
  F10  Rejoin session if disconnected

UNINSTALL
  Click "Uninstall" in the bottom-right of AW2-Coop.exe at any time.
"""


def verify_zero_tls(dll_path: Path) -> None:
    pe = pefile.PE(str(dll_path), fast_load=True)
    tls = pe.OPTIONAL_HEADER.DATA_DIRECTORY[9]
    if (tls.VirtualAddress, tls.Size) != (0, 0):
        raise RuntimeError(f"Non-zero TLS in {dll_path}: {(tls.VirtualAddress, tls.Size)}")


def main() -> int:
    bin_dir = ROOT / "build" / "bin"
    xinput = bin_dir / "XInput1_4.dll"
    core = bin_dir / "aw2_coop_core.dll"
    steam_dll = ROOT / "local" / "steam_redist" / "steam_api64.dll"
    facts = ROOT / "local" / "known_global_facts.txt"
    if not facts.exists():
        facts = bin_dir / "known_global_facts.txt"

    for req in (xinput, core, steam_dll):
        if not req.exists():
            raise FileNotFoundError(f"Required release binary missing: {req}")
    verify_zero_tls(core)

    if STAGE_DIR.exists():
        shutil.rmtree(STAGE_DIR)
    if BUILD_TMP.exists():
        shutil.rmtree(BUILD_TMP)
    STAGE_DIR.mkdir(parents=True, exist_ok=True)
    BUILD_TMP.mkdir(parents=True, exist_ok=True)

    # Generate crisp multi-size Spiral .ico
    ico_path = BUILD_TMP / "aw2_spiral.ico"
    img256 = client.render_spiral_image(256, (8, 8, 10, 255))
    img64 = client.render_spiral_image(64, (8, 8, 10, 255))
    img32 = client.render_spiral_image(32, (8, 8, 10, 255))
    img16 = client.render_spiral_image(16, (8, 8, 10, 255))
    img256.save(ico_path, format="ICO", sizes=[(256, 256), (64, 64), (32, 32), (16, 16)], append_images=[img64, img32, img16])

    print("[1/3] Freezing AW2-Coop.exe via PyInstaller...", flush=True)
    cmd = [
        sys.executable, "-m", "PyInstaller",
        "--noconfirm",
        "--clean",
        "--onefile",
        "--windowed",
        "--name", "AW2-Coop",
        "--icon", str(ico_path),
        "--distpath", str(STAGE_DIR),
        "--workpath", str(BUILD_TMP / "work"),
        "--specpath", str(BUILD_TMP),
        str(ROOT / "tools" / "aw2_coop_client.py"),
    ]
    r = subprocess.run(cmd, cwd=str(ROOT), capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stdout)
        print(r.stderr)
        raise RuntimeError(f"PyInstaller failed (rc={r.returncode})")

    print("[2/3] Bundling mod payload & README...", flush=True)
    mod_out = STAGE_DIR / "mod"
    mod_out.mkdir(parents=True, exist_ok=True)
    shutil.copy2(xinput, mod_out / "XInput1_4.dll")
    shutil.copy2(core, mod_out / "aw2_coop_core.dll")
    shutil.copy2(steam_dll, mod_out / "steam_api64.dll")
    if facts.exists():
        shutil.copy2(facts, mod_out / "known_global_facts.txt")
    (STAGE_DIR / "README.txt").write_text(README_TEXT, encoding="utf-8")

    # Verify frozen executable self-test
    exe_path = STAGE_DIR / "AW2-Coop.exe"
    r_test = subprocess.run([str(exe_path), "--self-test"], cwd=str(STAGE_DIR), capture_output=True, text=True, timeout=30)
    if r_test.returncode != 0:
        raise RuntimeError(f"Frozen AW2-Coop.exe --self-test failed: {r_test.stdout} {r_test.stderr}")

    print("[3/3] Creating shareable ZIP archive...", flush=True)
    if ZIP_PATH.exists():
        ZIP_PATH.unlink()
    with zipfile.ZipFile(ZIP_PATH, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        for f in sorted(STAGE_DIR.rglob("*")):
            if f.is_file():
                zf.write(f, arcname=str(Path("AW2-Coop") / f.relative_to(STAGE_DIR)))

    shutil.rmtree(BUILD_TMP, ignore_errors=True)
    size_mb = ZIP_PATH.stat().st_size / (1024 * 1024)
    print(f"[OK] Standalone release ready: {STAGE_DIR}")
    print(f"[OK] Shareable archive ready:  {ZIP_PATH} ({size_mb:.2f} MB)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
