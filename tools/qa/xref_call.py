#!/usr/bin/env python3
"""Find direct call sites (E8 rel32) to an RVA in AlanWake2.exe.

Usage: python tools/qa/xref_call.py 0x246C1C0 [--limit 20] [--around 40]
Prints each call-site VA plus a disassembly window before it, so the argument
setup (which register/stack slot carries what) is visible. Read only.
"""
from __future__ import annotations

import os
import sys
from pathlib import Path

import capstone
import pefile

DEFAULT_EXE = Path(os.environ.get("AW2_GAME_DIR", r"C:\Program Files\Epic Games\AlanWake2")) / "AlanWake2.exe"


def main() -> int:
    target = int(sys.argv[1], 0)
    limit = 20
    around = 48
    if "--limit" in sys.argv:
        limit = int(sys.argv[sys.argv.index("--limit") + 1], 0)
    if "--around" in sys.argv:
        around = int(sys.argv[sys.argv.index("--around") + 1], 0)
    exe = DEFAULT_EXE
    if "--exe" in sys.argv:
        exe = Path(sys.argv[sys.argv.index("--exe") + 1])

    pe = pefile.PE(str(exe), fast_load=True)
    base = pe.OPTIONAL_HEADER.ImageBase
    img = pe.get_memory_mapped_image()
    target_va = base + target

    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    hits: list[int] = []
    text = pe.sections[0]
    start = text.VirtualAddress
    end = start + text.Misc_VirtualSize
    data = img[start:end]
    i = 0
    while i < len(data) - 5:
        if data[i] == 0xE8:
            rel = int.from_bytes(data[i + 1:i + 5], "little", signed=True)
            va = base + start + i
            if va + 5 + rel == target_va:
                hits.append(va)
                if len(hits) >= limit:
                    break
        i += 1
    print(f"target {target_va:#x}: {len(hits)} call site(s)")
    for va in hits:
        lo = max(start, (va - base) - around)
        print(f"\n--- call at {va:#x} ---")
        for ins in md.disasm(img[lo:(va - base) + 5], base + lo):
            print(f"{ins.address:016X}  {ins.mnemonic:8s} {ins.op_str}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
