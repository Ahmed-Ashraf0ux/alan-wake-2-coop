#!/usr/bin/env python3
"""Disassemble a slice of AlanWake2.exe at an RVA (offsets header values are RVAs).

Usage: python tools/qa/disasm_rva.py 0x2118EA0 [n_bytes] [--exe path]
Prints capstone disassembly with absolute addresses. Read-only.
"""
from __future__ import annotations

import os
import sys
from pathlib import Path

import capstone
import pefile

DEFAULT_EXE = Path(os.environ.get("AW2_GAME_DIR", r"C:\Program Files\Epic Games\AlanWake2")) / "AlanWake2.exe"


def main() -> int:
    rva = int(sys.argv[1], 0)
    n = int(sys.argv[2], 0) if len(sys.argv) > 2 and not sys.argv[2].startswith("--") else 160
    exe = DEFAULT_EXE
    if "--exe" in sys.argv:
        exe = Path(sys.argv[sys.argv.index("--exe") + 1])
    pe = pefile.PE(str(exe), fast_load=True)
    data = pe.get_memory_mapped_image()
    base = pe.OPTIONAL_HEADER.ImageBase
    code = data[rva:rva + n]
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = False
    for ins in md.disasm(code, base + rva):
        print(f"{ins.address:016X}  {ins.mnemonic:8s} {ins.op_str}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
