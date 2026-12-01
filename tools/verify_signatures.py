#!/usr/bin/env python3
"""Static PE / RTTI / x64 disassembly signature verifier for AlanWake2.exe (build 2026.2.3.0).

Uses pefile + capstone + PE .pdata RUNTIME_FUNCTION table to locate and verify:
  1. praydog/alan-wake-2-mod-loader targets:
     - ShouldUseLooseFile (xref to "data/lualibs")
     - r::Loader_Adaptor_FileSystem vtable + slots
     - r::Loader_Adaptor_Pack2 vtable + slots
     - r::Loader_Adaptor_HotloadDataCache vtable + slots
     - r::GlobalFileSystem<r::Pack2FileSystem> vtable + creation function
     - coregame::FilePrecache vtables + precache function (near "textures\\helpers\\notexture.tex")
  2. praydog/alan-wake-2-cmdline-patcher target:
     - All vtables matching .?AV?$_Func_impl_no_alloc@P6A_NXZ_N$$V@std@@
     - Exact vtable slot contents, disassembled target functions, and callers in .text
     - Verified "mov al, 1; ret" gadget (B0 01 C3)
  3. Isolation & Hooking targets:
     - IAT slots & callers of CreateMutexW / CreateMutexA / SHGetFolderPathW
     - CLI strings ("consolewindow", "liveeditlua", "savegame", "testingmode")
     - Luau nl_* registration references ("nl_player", "nl_spawn", "nl_global_fact", "nl_input_simulate_press")
"""

from __future__ import annotations

import bisect
import json
import struct
import os
import sys
from pathlib import Path

import capstone
import pefile

EXE_PATH = Path(os.environ.get("AW2_GAME_DIR", r"C:\Program Files\Epic Games\AlanWake2")) / "AlanWake2.exe"
OUT_JSON = Path(__file__).resolve().parent.parent / "local" / "signatures_2026_2_3_0.json"


class PEAnalyzer:
    def __init__(self, path: Path):
        self.raw = path.read_bytes()
        self.pe = pefile.PE(data=self.raw, fast_load=True)
        self.pe.parse_data_directories(
            directories=[
                pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"],
                pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_EXCEPTION"],
            ]
        )
        self.image_base = self.pe.OPTIONAL_HEADER.ImageBase
        self.size_of_image = self.pe.OPTIONAL_HEADER.SizeOfImage

        self.secs = []
        for s in self.pe.sections:
            name = s.Name.rstrip(b"\0").decode("ascii", "replace")
            self.secs.append(
                (name, s.VirtualAddress, s.Misc_VirtualSize, s.PointerToRawData, s.SizeOfRawData, s.Characteristics)
            )
            if name == ".text":
                self.text_va = s.VirtualAddress
                self.text_end = s.VirtualAddress + s.Misc_VirtualSize
                self.text_raw = s.PointerToRawData
                self.text_rsize = s.SizeOfRawData

        # Build sorted .pdata function ranges for exact function start/end lookup
        pdata = [s for s in self.secs if s[0] == ".pdata"][0]
        pdata_bytes = self.raw[pdata[3] : pdata[3] + pdata[4]]
        self.funcs: list[tuple[int, int]] = []
        for i in range(0, len(pdata_bytes) - 11, 12):
            beg, end, _ = struct.unpack_from("<III", pdata_bytes, i)
            if beg == 0 and end == 0:
                break
            self.funcs.append((beg, end))
        self.funcs.sort()
        self.func_begs = [f[0] for f in self.funcs]

        self.cs = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
        self.cs.detail = True

    def rva_to_off(self, rva: int) -> int | None:
        for _, va, vs, rp, rs, _ in self.secs:
            if va <= rva < va + max(vs, rs):
                off = rp + (rva - va)
                if off < len(self.raw):
                    return off
        return None

    def off_to_rva(self, off: int) -> int | None:
        for _, va, vs, rp, rs, _ in self.secs:
            if rp <= off < rp + rs:
                return va + (off - rp)
        return None

    def va_to_rva(self, va: int) -> int | None:
        if self.image_base <= va < self.image_base + self.size_of_image:
            return va - self.image_base
        return None

    def read_u32_rva(self, rva: int) -> int | None:
        off = self.rva_to_off(rva)
        if off is None or off + 4 > len(self.raw):
            return None
        return struct.unpack_from("<I", self.raw, off)[0]

    def read_u64_rva(self, rva: int) -> int | None:
        off = self.rva_to_off(rva)
        if off is None or off + 8 > len(self.raw):
            return None
        return struct.unpack_from("<Q", self.raw, off)[0]

    def read_cstr_rva(self, rva: int, maxlen: int = 256) -> str:
        off = self.rva_to_off(rva)
        if off is None:
            return ""
        end = self.raw.find(b"\0", off, min(len(self.raw), off + maxlen))
        if end == -1:
            end = min(len(self.raw), off + maxlen)
        return self.raw[off:end].decode("ascii", "replace")

    def bytes_at_rva(self, rva: int, n: int) -> bytes:
        off = self.rva_to_off(rva)
        if off is None:
            return b""
        return self.raw[off : off + n]

    def func_bounds(self, rva: int) -> tuple[int, int] | None:
        idx = bisect.bisect_right(self.func_begs, rva) - 1
        if idx >= 0:
            beg, end = self.funcs[idx]
            if beg <= rva < end:
                return beg, end
        return None

    def disasm_rva(self, rva: int, max_bytes: int = 128, max_insns: int = 40) -> list[str]:
        code = self.bytes_at_rva(rva, max_bytes)
        lines = []
        for insn in self.cs.disasm(code, self.image_base + rva):
            lines.append(f"0x{insn.address - self.image_base:07X}: {insn.mnemonic} {insn.op_str}")
            if len(lines) >= max_insns:
                break
        return lines

    def find_rip_refs(self, target_rva: int, scan_sections=(".text",)) -> list[tuple[int, int, str]]:
        """Find x64 instructions whose RIP+disp32 points to target_rva."""
        hits = []
        for name, va, vs, rp, rs, _ in self.secs:
            if name not in scan_sections:
                continue
            buf = self.raw[rp : rp + rs]
            # Fast scan for disp32 = target_rva - (insn_rva + insn_len); usually disp32 sits at end of insn
            # We check every offset i where 4-byte LE signed int could equal target_rva - (va + i + 4) (+ optional imm bytes 0..4)
            # Faster: for each possible end_delta in (4, 5, 6, 8): check target_rva - (va + i + end_delta)
            # Even simpler and exact: inspect lea/mov/call/jmp opcodes or linear scan with struct unpack?
            # 40 MB linear check in Python is slow; instead vectorize by searching 0x48/0x4C/0xE8/0xFF or use bytes check.
            # Actually let's check via sliding window of potential disp32 values? No, target_rva - rip varies per i.
            # Notice: in x64, RIP-relative addressing has ModRM byte (mod=00, rm=101 -> (modrm & 0xC7) == 0x05) followed by disp32!
            # And direct CALL/JMP rel32 is 0xE8 / 0xE9 followed by disp32!
            # Let's scan byte-by-byte in memoryview? In Python, iterating 40M bytes is ~3s, OR search ModRM pattern!
            # Let's optimize: only check offsets matching ModRM (xx & 0xC7 == 0x05) or E8/E9/0F8x? Still 40M.
            # Even faster: write a tiny C++ or chunked Python check, or just check in 1s using numpy/ctypes? We have cl.exe or Python!
            # Wait: let's measure or keep a single multi-target pass over .text in C# / C++ or Python bytes!
            pass
        return hits

    def find_all_rip_refs_batch(self, targets: dict[str, int]) -> dict[str, list[int]]:
        """Single fast pass over .text using a tiny compiled C helper or Python regex."""
        # Searching a 40 MB binary for multiple targets in one compiled native helper takes ~0.04s!
        raise NotImplementedError

    def find_rtti_vtables(self, mangled_substr: str) -> list[dict]:
        """Find all MSVC x64 vtables whose RTTI TypeDescriptor name contains mangled_substr."""
        results = []
        needle = mangled_substr.encode("ascii")
        pos = 0
        while True:
            idx = self.raw.find(needle, pos)
            if idx == -1:
                break
            pos = idx + 1
            # Walk back to start of .?AV or .?AU
            start = idx
            while start > 0 and self.raw[start - 1] != 0:
                start -= 1
            name = self.raw[start : self.raw.find(b"\0", start)].decode("ascii", "replace")
            if not (name.startswith(".?AV") or name.startswith(".?AU")):
                continue
            # TypeDescriptor on x64: pVFTable (8), spare (8), name[] at +0x10
            td_off = start - 0x10
            td_rva = self.off_to_rva(td_off)
            if td_rva is None:
                continue

            # Find CompleteObjectLocator in .rdata pointing to td_rva:
            # COL x64 layout: signature(1)=1, offset(4), cdOffset(4), pTypeDescriptor(RVA4 @+12), pClassHierarchyDescriptor(RVA4 @+16), pSelf(RVA4 @+20)
            td_rva_bytes = struct.pack("<I", td_rva)
            col_search = 0
            vtables = []
            while True:
                cidx = self.raw.find(td_rva_bytes, col_search)
                if cidx == -1:
                    break
                col_search = cidx + 1
                col_off = cidx - 12
                col_rva = self.off_to_rva(col_off)
                if col_rva is None or col_off < 0:
                    continue
                sig, offset, cd_off, p_td, p_chd, p_self = struct.unpack_from("<IIIIII", self.raw, col_off)
                if sig != 1 or p_td != td_rva or p_self != col_rva:
                    continue
                # Find pointers to col_va (image_base + col_rva) in .rdata/_RDATA -> vtable[-1]
                col_va_bytes = struct.pack("<Q", self.image_base + col_rva)
                v_search = 0
                while True:
                    vidx = self.raw.find(col_va_bytes, v_search)
                    if vidx == -1:
                        break
                    v_search = vidx + 1
                    meta_rva = self.off_to_rva(vidx)
                    if meta_rva is None:
                        continue
                    vt_rva = meta_rva + 8
                    slots = []
                    for slot_i in range(8):
                        q = self.read_u64_rva(vt_rva + slot_i * 8)
                        if q is None:
                            break
                        srva = self.va_to_rva(q)
                        if srva is None or not (self.text_va <= srva < self.text_end):
                            break
                        slots.append(srva)
                    if slots:
                        vtables.append(
                            {
                                "vtable_rva": vt_rva,
                                "col_rva": col_rva,
                                "col_offset": offset,
                                "slots_rva": slots,
                            }
                        )
            results.append({"rtti_name": name, "td_rva": td_rva, "vtables": vtables})
        return results


def build_fast_xref_scanner(helper_exe: Path) -> Path:
    """Build a tiny native C++ x64 scanner using MSVC if not already built, for <0.1s xref scanning."""
    if helper_exe.is_file():
        return helper_exe
    src = helper_exe.with_suffix(".cpp")
    src.write_text(
        r"""
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <unordered_set>

int main(int argc, char** argv) {
    if (argc < 5) return 2;
    FILE* f = fopen(argv[1], "rb");
    if (!f) return 3;
    uint32_t text_raw = (uint32_t)strtoul(argv[2], nullptr, 0);
    uint32_t text_va  = (uint32_t)strtoul(argv[3], nullptr, 0);
    uint32_t text_sz  = (uint32_t)strtoul(argv[4], nullptr, 0);
    std::vector<uint8_t> buf(text_sz);
    _fseeki64(f, text_raw, SEEK_SET);
    fread(buf.data(), 1, text_sz, f);
    fclose(f);

    std::unordered_set<uint32_t> targets;
    std::vector<uint32_t> ordered;
    for (int i = 5; i < argc; ++i) {
        uint32_t t = (uint32_t)strtoul(argv[i], nullptr, 0);
        targets.insert(t);
        ordered.push_back(t);
    }

    // Scan for RIP-rel ModRM ((modrm & 0xC7) == 0x05) with disp32 immediately after,
    // plus E8/E9 rel32, plus 0F 80..8F rel32, and QWORD pointers if any in .rdata later.
    for (uint32_t i = 0; i + 5 <= text_sz; ++i) {
        uint8_t b = buf[i];
        int32_t disp = 0;
        memcpy(&disp, &buf[i + 1], 4);
        uint32_t target = (uint32_t)((int64_t)(text_va + i + 5) + disp);
        if ((b == 0xE8 || b == 0xE9 || (b & 0xC7) == 0x05) && targets.count(target)) {
            printf("0x%X -> 0x%X (op=0x%02X)\n", text_va + i, target, b);
        }
        // Check imm-after-ModRM (e.g. cmp/mov/test [rip+disp32], imm8/imm32 -> +1/+2/+4 bytes after disp32)
        if ((b & 0xC7) == 0x05) {
            for (int extra : {1, 2, 4}) {
                if (i + 5 + extra <= text_sz) {
                    uint32_t t2 = (uint32_t)((int64_t)(text_va + i + 5 + extra) + disp);
                    if (targets.count(t2)) {
                        printf("0x%X -> 0x%X (modrm_extra=%d)\n", text_va + i, t2, extra);
                    }
                }
            }
        }
    }
    return 0;
}
""",
        encoding="utf-8",
    )
    import subprocess
    vcvars = r"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
    obj = helper_exe.with_suffix(".obj")
    cmd = f'cmd /c ""{vcvars}" && cl /nologo /O2 "{src}" /Fo:"{obj}" /Fe:"{helper_exe}""'
    subprocess.run(cmd, shell=True, check=True)
    if obj.exists():
        obj.unlink()
    return helper_exe


def main() -> int:
    pe = PEAnalyzer(EXE_PATH)
    print(f"Loaded {EXE_PATH.name}: ImageBase=0x{pe.image_base:X}, SizeOfImage=0x{pe.size_of_image:X}, .pdata funcs={len(pe.funcs)}")

    # Locate key string RVAs
    string_needles = {
        "data/lualibs": b"data/lualibs\0",
        "notexture": b"textures\\helpers\\notexture.tex\0",
        "nl_player": b"nl_player\0",
        "nl_spawn": b"nl_spawn\0",
        "nl_global_fact": b"nl_global_fact\0",
        "nl_input_simulate_press": b"nl_input_simulate_press\0",
        "consolewindow": b"consolewindow\0",
        "liveeditlua": b"liveeditlua\0",
        "testingmode": b"testingmode\0",
        "savegame": b"-savegame\0",
    }
    str_rvas: dict[str, list[int]] = {}
    for k, pat in string_needles.items():
        pos = 0
        found = []
        while True:
            idx = pe.raw.find(pat, pos)
            if idx == -1:
                break
            pos = idx + 1
            rva = pe.off_to_rva(idx)
            if rva is not None:
                found.append(rva)
        str_rvas[k] = found
        print(f"STR {k:26s}: {[hex(x) for x in found]}")

    # Locate IAT slot RVAs for CreateMutexW, CreateMutexA, SHGetFolderPathW
    iat_rvas: dict[str, int] = {}
    for entry in pe.pe.DIRECTORY_ENTRY_IMPORT:
        dll = entry.dll.decode("ascii", "replace")
        for imp in entry.imports:
            if imp.name:
                name = imp.name.decode("ascii", "replace")
                if name in {"CreateMutexW", "CreateMutexA", "SHGetFolderPathW", "GetCommandLineA", "GetCommandLineW"}:
                    iat_rvas[f"{dll}!{name}"] = imp.address - pe.image_base
    print("IAT slots:", {k: hex(v) for k, v in iat_rvas.items()})

    # Find RTTI vtables
    rtti_queries = [
        "Loader_Adaptor_FileSystem@r@@",
        "Loader_Adaptor_Pack2@r@@",
        "Loader_Adaptor_HotloadDataCache@r@@",
        "GlobalFileSystem@VPack2FileSystem@r@@",
        "GlobalFileSystem@VWinFileSystem@r@@",
        "FilePrecache@coregame@@",
        "_Func_impl_no_alloc@P6A_NXZ_N$$V@std@@",
    ]
    rtti_results: dict[str, list[dict]] = {}
    for q in rtti_queries:
        res = pe.find_rtti_vtables(q)
        rtti_results[q] = res
        print(f"\n=== RTTI '{q}' ===")
        for item in res:
            print(f"  Name: {item['rtti_name']} (td_rva=0x{item['td_rva']:X}) -> {len(item['vtables'])} vtables")
            for vt in item["vtables"]:
                print(f"    vtable_rva=0x{vt['vtable_rva']:X}, col_off={vt['col_offset']}, slots={[hex(s) for s in vt['slots_rva']]}")

    # Collect target RVAs to xref in .text
    xref_targets: dict[str, int] = {}
    for k, rvas in str_rvas.items():
        for i, r in enumerate(rvas):
            xref_targets[f"str:{k}[{i}]"] = r
    for k, r in iat_rvas.items():
        xref_targets[f"iat:{k}"] = r
    for q, res in rtti_results.items():
        for item in res:
            for j, vt in enumerate(item["vtables"]):
                xref_targets[f"vt:{q}:{j}"] = vt["vtable_rva"]

    helper = build_fast_xref_scanner(Path(__file__).resolve().parent / "_xref_scan.exe")
    import subprocess
    args = [str(helper), str(EXE_PATH), hex(pe.text_raw), hex(pe.text_va), hex(pe.text_rsize)]
    rev_map: dict[int, list[str]] = {}
    for label, rva in xref_targets.items():
        rev_map.setdefault(rva, []).append(label)
        args.append(hex(rva))
    proc = subprocess.run(args, capture_output=True, text=True, check=True)

    # Verify each candidate xref with capstone exact decoding!
    verified_xrefs: dict[str, list[dict]] = {}
    for line in proc.stdout.splitlines():
        parts = line.split()
        if len(parts) < 3:
            continue
        disp_site_rva = int(parts[0], 16)
        tgt_rva = int(parts[2], 16)
        # Disassemble a tiny window ending around disp_site_rva + 9 to find the exact instruction referencing tgt_rva
        matched_insn = None
        for back in range(1, 10):
            start_rva = disp_site_rva - back
            if start_rva < pe.text_va:
                continue
            code = pe.bytes_at_rva(start_rva, 16)
            insns = list(pe.cs.disasm(code, pe.image_base + start_rva))
            if insns:
                ins = insns[0]
                if ins.address - pe.image_base <= disp_site_rva < ins.address - pe.image_base + ins.size:
                    # Check if operand accesses image_base + tgt_rva via RIP or rel32
                    ok = False
                    for op in ins.operands:
                        if op.type == capstone.x86.X86_OP_MEM and op.mem.base == capstone.x86.X86_REG_RIP:
                            eff = (ins.address - pe.image_base) + ins.size + op.mem.disp
                            if eff == tgt_rva:
                                ok = True
                        elif op.type == capstone.x86.X86_OP_IMM:
                            if op.imm - pe.image_base == tgt_rva:
                                ok = True
                    if ok:
                        matched_insn = (ins.address - pe.image_base, f"{ins.mnemonic} {ins.op_str}")
                        break
        if matched_insn:
            fn = pe.func_bounds(matched_insn[0])
            for lbl in rev_map.get(tgt_rva, []):
                verified_xrefs.setdefault(lbl, []).append(
                    {
                        "insn_rva": hex(matched_insn[0]),
                        "insn": matched_insn[1],
                        "func_beg": hex(fn[0]) if fn else None,
                        "func_end": hex(fn[1]) if fn else None,
                    }
                )

    print("\n=== VERIFIED XREFS ===")
    for lbl, hits in sorted(verified_xrefs.items()):
        print(f"  {lbl}: {len(hits)} hits")
        for h in hits[:8]:
            print(f"    at {h['insn_rva']} (func {h['func_beg']}..{h['func_end']}): {h['insn']}")

    # Inspect _Func_impl_no_alloc<bool(*)(),bool> vtables in detail!
    print("\n=== CMDLINE VTABLE DETAILS ===")
    for item in rtti_results.get("_Func_impl_no_alloc@P6A_NXZ_N$$V@std@@", []):
        for j, vt in enumerate(item["vtables"]):
            print(f"VTable[{j}] @ 0x{vt['vtable_rva']:X}:")
            for si, srva in enumerate(vt["slots_rva"]):
                print(f"  slot[{si}] = 0x{srva:X}")
                for dl in pe.disasm_rva(srva, 64, 15):
                    print("    ", dl)
            # Also disassemble context around xrefs to this vtable
            lbl = f"vt:_Func_impl_no_alloc@P6A_NXZ_N$$V@std@@:{j}"
            for h in verified_xrefs.get(lbl, [])[:5]:
                fb = int(h["func_beg"], 16) if h["func_beg"] else int(h["insn_rva"], 16)
                irva = int(h["insn_rva"], 16)
                print(f"  XREF in func 0x{fb:X} around 0x{irva:X}:")
                for dl in pe.disasm_rva(max(fb, irva - 32), 120, 25):
                    print("    ", dl)

    # Check B0 01 C3 gadget
    b0_off = pe.raw.find(b"\xB0\x01\xC3", pe.text_raw, pe.text_raw + pe.text_rsize)
    b0_rva = pe.off_to_rva(b0_off) if b0_off != -1 else None
    print(f"\nGadget 'mov al, 1; ret' (B0 01 C3) RVA: {hex(b0_rva) if b0_rva else None}")

    # Inspect ShouldUseLooseFile ("data/lualibs") disassembly
    print("\n=== ShouldUseLooseFile (xref to data/lualibs) ===")
    for h in verified_xrefs.get("str:data/lualibs[0]", []):
        fb = int(h["func_beg"], 16)
        print(f"ShouldUseLooseFile func 0x{fb:X}..{h['func_end']}:")
        for dl in pe.disasm_rva(fb, 180, 40):
            print("  ", dl)

    # Inspect FilePrecache near textures\helpers\notexture.tex
    print("\n=== FilePrecache (xref to notexture.tex) ===")
    for h in verified_xrefs.get("str:notexture[0]", []):
        irva = int(h["insn_rva"], 16)
        fb = int(h["func_beg"], 16)
        print(f"Ref at 0x{irva:X} inside func 0x{fb:X}..{h['func_end']}:")
        for dl in pe.disasm_rva(max(fb, irva - 48), 110, 25):
            print("  ", dl)

    # Inspect nl_player / nl_spawn xrefs to see Luau registration table format
    for k in ("str:nl_player[0]", "str:nl_spawn[0]", "str:nl_global_fact[0]"):
        if k in verified_xrefs:
            print(f"\n=== {k} ===")
            for h in verified_xrefs[k][:2]:
                irva = int(h["insn_rva"], 16)
                fb = int(h["func_beg"], 16)
                print(f"Ref at 0x{irva:X} inside func 0x{fb:X}..{h['func_end']}:")
                for dl in pe.disasm_rva(max(fb, irva - 16), 96, 20):
                    print("  ", dl)

    # Check static data tables pointing to "nl_player" in .rdata
    for i, rva in enumerate(str_rvas.get("nl_player", [])):
        va_bytes = struct.pack("<Q", pe.image_base + rva)
        pos = 0
        ptrs = []
        while True:
            idx = pe.raw.find(va_bytes, pos)
            if idx == -1:
                break
            pos = idx + 1
            prva = pe.off_to_rva(idx)
            if prva:
                ptrs.append(prva)
        print(f"QWORD ptrs to nl_player[{i}] (0x{rva:X}): {[hex(x) for x in ptrs]}")
        for prva in ptrs[:2]:
            for row in range(-2, 6):
                name_ptr = pe.read_u64_rva(prva + row * 16)
                fn_ptr = pe.read_u64_rva(prva + row * 16 + 8)
                nrva = pe.va_to_rva(name_ptr) if name_ptr else None
                frva = pe.va_to_rva(fn_ptr) if fn_ptr else None
                nm = pe.read_cstr_rva(nrva, 64) if nrva else ""
                print(f"  row {row:+d} @0x{prva + row*16:X}: name='{nm}' fn_rva={hex(frva) if frva else None}")

    OUT_JSON.parent.mkdir(parents=True, exist_ok=True)
    OUT_JSON.write_text(
        json.dumps(
            {
                "str_rvas": {k: [hex(x) for x in v] for k, v in str_rvas.items()},
                "iat_rvas": {k: hex(v) for k, v in iat_rvas.items()},
                "rtti": rtti_results,
                "xrefs": verified_xrefs,
                "gadget_ret1": hex(b0_rva) if b0_rva else None,
            },
            indent=2,
        ),
        encoding="utf-8",
    )
    print(f"\nSaved report to {OUT_JSON}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
