#!/usr/bin/env python3
"""Luau bytecode v3 parser, disassembler, and symbol indexer for Alan Wake 2 .binlua files."""

from __future__ import annotations

import argparse
import json
import struct
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

# Standard Luau v3 instruction encodings & opcode table (up to LOP__COUNT in Luau v3 era)
# Modes: ABC, AD, AsBx, ABx, AUX (next word is 32-bit aux)
OPCODES: dict[int, tuple[str, str]] = {
    0: ("NOP", "NONE"),
    1: ("BREAK", "NONE"),
    2: ("LOADNIL", "A"),
    3: ("LOADB", "ABC"),       # A, B (0/1), C (jump)
    4: ("LOADN", "AsD"),
    5: ("LOADK", "AD"),
    6: ("MOVE", "AB"),
    7: ("GETGLOBAL", "AC_AUX"),
    8: ("SETGLOBAL", "AC_AUX"),
    9: ("GETUPVAL", "AB"),
    10: ("SETUPVAL", "AB"),
    11: ("CLOSEUPVALS", "A"),
    12: ("GETIMPORT", "AD_AUX"),
    13: ("GETTABLE", "ABC"),
    14: ("SETTABLE", "ABC"),
    15: ("GETTABLEKS", "ABC_AUX"),
    16: ("SETTABLEKS", "ABC_AUX"),
    17: ("GETTABLEN", "ABC"),
    18: ("SETTABLEN", "ABC"),
    19: ("NEWCLOSURE", "AD"),
    20: ("NAMECALL", "ABC_AUX"),
    21: ("CALL", "ABC"),
    22: ("RETURN", "AB"),
    23: ("JUMP", "sD"),
    24: ("JUMPBACK", "sD"),
    25: ("JUMPIF", "AsD"),
    26: ("JUMPIFNOT", "AsD"),
    27: ("JUMPIFEQ", "AsD_AUX"),
    28: ("JUMPIFLE", "AsD_AUX"),
    29: ("JUMPIFLT", "AsD_AUX"),
    30: ("JUMPIFNOTEQ", "AsD_AUX"),
    31: ("JUMPIFNOTLE", "AsD_AUX"),
    32: ("JUMPIFNOTLT", "AsD_AUX"),
    33: ("ADD", "ABC"),
    34: ("SUB", "ABC"),
    35: ("MUL", "ABC"),
    36: ("DIV", "ABC"),
    37: ("MOD", "ABC"),
    38: ("POW", "ABC"),
    39: ("ADDK", "ABC"),
    40: ("SUBK", "ABC"),
    41: ("MULK", "ABC"),
    42: ("DIVK", "ABC"),
    43: ("MODK", "ABC"),
    44: ("POWK", "ABC"),
    45: ("AND", "ABC"),
    46: ("OR", "ABC"),
    47: ("ANDK", "ABC"),
    48: ("ORK", "ABC"),
    49: ("CONCAT", "ABC"),
    50: ("NOT", "AB"),
    51: ("MINUS", "AB"),
    52: ("LENGTH", "AB"),
    53: ("NEWTABLE", "AB_AUX"),
    54: ("DUPTABLE", "AD"),
    55: ("SETLIST", "ABC_AUX"),
    56: ("FORNPREP", "AsD"),
    57: ("FORNLOOP", "AsD"),
    58: ("FORGLOOP", "AsD_AUX"),
    59: ("FORGPREP_INEXT", "AsD"),
    60: ("FASTCALL3", "ABC_AUX"),
    61: ("FORGPREP_NEXT", "AsD"),
    62: ("NATIVECALL", "NONE"),
    63: ("GETVARARGS", "AB"),
    64: ("DUPCLOSURE", "AD"),
    65: ("PREPVARARGS", "A"),
    66: ("LOADKX", "A_AUX"),
    67: ("JUMPX", "sE"),
    68: ("FASTCALL", "ABC"),
    69: ("COVERAGE", "E"),
    70: ("CAPTURE", "AB"),
    71: ("SUBRK", "ABC"),
    72: ("DIVRK", "ABC"),
    73: ("FASTCALL1", "ABC"),
    74: ("FASTCALL2", "ABC_AUX"),
    75: ("FASTCALL2K", "ABC_AUX"),
    76: ("FORGPREP", "AsD"),
    77: ("JUMPXEQKNIL", "AsD_AUX"),
    78: ("JUMPXEQKB", "AsD_AUX"),
    79: ("JUMPXEQKN", "AsD_AUX"),
    80: ("JUMPXEQKS", "AsD_AUX"),
}


class ByteReader:
    def __init__(self, data: bytes) -> None:
        self.data = data
        self.pos = 0

    def remaining(self) -> int:
        return len(self.data) - self.pos

    def u8(self) -> int:
        if self.pos >= len(self.data):
            raise EOFError("unexpected EOF reading u8")
        v = self.data[self.pos]
        self.pos += 1
        return v

    def u32(self) -> int:
        if self.pos + 4 > len(self.data):
            raise EOFError("unexpected EOF reading u32")
        v = struct.unpack_from("<I", self.data, self.pos)[0]
        self.pos += 4
        return v

    def f64(self) -> float:
        if self.pos + 8 > len(self.data):
            raise EOFError("unexpected EOF reading f64")
        v = struct.unpack_from("<d", self.data, self.pos)[0]
        self.pos += 8
        return v

    def raw(self, n: int) -> bytes:
        if self.pos + n > len(self.data):
            raise EOFError(f"unexpected EOF reading {n} bytes")
        s = self.data[self.pos : self.pos + n]
        self.pos += n
        return s

    def varint(self) -> int:
        res = 0
        shift = 0
        while True:
            b = self.u8()
            res |= (b & 0x7F) << shift
            if (b & 0x80) == 0:
                return res
            shift += 7
            if shift > 35:
                raise ValueError("varint overflow")


@dataclass
class ConstVal:
    kind: str
    value: Any


@dataclass
class Proto:
    idx: int
    maxstacksize: int
    numparams: int
    nups: int
    is_vararg: int
    code: list[int]
    constants: list[ConstVal]
    child_protos: list[int]
    linedefined: int
    debugname: str
    lines: list[int] = field(default_factory=list)


@dataclass
class Module:
    version: int
    strings: list[str]
    protos: list[Proto]
    main_idx: int


def decode_import_id(strings: list[str], constants: list[ConstVal], imp_id: int) -> str:
    cnt = (imp_id >> 30) & 3
    parts = []
    if cnt >= 1:
        k0 = (imp_id >> 20) & 0x3FF
        parts.append(str(constants[k0].value if k0 < len(constants) else f"k{k0}"))
    if cnt >= 2:
        k1 = (imp_id >> 10) & 0x3FF
        parts.append(str(constants[k1].value if k1 < len(constants) else f"k{k1}"))
    if cnt >= 3:
        k2 = imp_id & 0x3FF
        parts.append(str(constants[k2].value if k2 < len(constants) else f"k{k2}"))
    return ".".join(parts)


def parse_luau_v3(data: bytes) -> Module:
    r = ByteReader(data)
    ver = r.u8()
    if ver != 3:
        raise ValueError(f"unsupported Luau bytecode version {ver} (expected 3)")

    str_cnt = r.varint()
    strings: list[str] = []
    for _ in range(str_cnt):
        slen = r.varint()
        s = r.raw(slen).decode("utf-8", "replace")
        strings.append(s)

    def get_str_opt(idx_1based: int) -> str:
        if idx_1based == 0:
            return ""
        if idx_1based - 1 < len(strings):
            return strings[idx_1based - 1]
        raise IndexError(f"string index out of bounds: {idx_1based}")

    proto_cnt = r.varint()
    protos: list[Proto] = []
    for pidx in range(proto_cnt):
        maxstack = r.u8()
        numparams = r.u8()
        nups = r.u8()
        is_vararg = r.u8()

        sizecode = r.varint()
        code = [r.u32() for _ in range(sizecode)]

        sizek = r.varint()
        constants: list[ConstVal] = []
        for _ in range(sizek):
            tag = r.u8()
            if tag == 0:
                constants.append(ConstVal("nil", None))
            elif tag == 1:
                constants.append(ConstVal("bool", r.u8() != 0))
            elif tag == 2:
                constants.append(ConstVal("number", r.f64()))
            elif tag == 3:
                constants.append(ConstVal("string", get_str_opt(r.varint())))
            elif tag == 4:
                constants.append(ConstVal("import", r.u32()))
            elif tag == 5:
                tlen = r.varint()
                keys = [r.varint() for _ in range(tlen)]
                constants.append(ConstVal("table", keys))
            elif tag == 6:
                constants.append(ConstVal("closure", r.varint()))
            else:
                raise ValueError(f"unknown constant tag {tag} in proto {pidx}")

        sizep = r.varint()
        child_protos = [r.varint() for _ in range(sizep)]
        linedefined = r.varint()
        debugname = get_str_opt(r.varint())

        lines: list[int] = []
        has_lineinfo = r.u8()
        if has_lineinfo:
            linegaplog2 = r.u8()
            intervals = ((sizecode - 1) >> linegaplog2) + 1 if sizecode > 0 else 0
            lineinfo = [r.u8() for _ in range(sizecode)]
            abslineinfo = [struct.unpack("<i", r.raw(4))[0] for _ in range(intervals)]
            # Reconstruct exact per-pc line
            lastoffset = 0
            for i in range(sizecode):
                lastoffset = (lastoffset + lineinfo[i]) & 0xFF
                lines.append(abslineinfo[i >> linegaplog2] + lastoffset)

        has_debuginfo = r.u8()
        if has_debuginfo:
            sizelocvars = r.varint()
            for _ in range(sizelocvars):
                _vname = get_str_opt(r.varint())
                _startpc = r.varint()
                _endpc = r.varint()
                _reg = r.u8()
            sizeupvals = r.varint()
            for _ in range(sizeupvals):
                _uname = get_str_opt(r.varint())

        protos.append(
            Proto(
                idx=pidx,
                maxstacksize=maxstack,
                numparams=numparams,
                nups=nups,
                is_vararg=is_vararg,
                code=code,
                constants=constants,
                child_protos=child_protos,
                linedefined=linedefined,
                debugname=debugname,
                lines=lines,
            )
        )

    main_idx = r.varint()
    if r.remaining() != 0:
        raise ValueError(f"trailing {r.remaining()} unparsed bytes after main_idx")
    return Module(version=ver, strings=strings, protos=protos, main_idx=main_idx)


def fmt_const(mod: Module, p: Proto, idx: int) -> str:
    if idx >= len(p.constants):
        return f"K{idx}"
    c = p.constants[idx]
    if c.kind == "string":
        return json.dumps(c.value)
    if c.kind == "import":
        return f"import({decode_import_id(mod.strings, p.constants, c.value)})"
    if c.kind == "closure":
        cp = mod.protos[c.value] if c.value < len(mod.protos) else None
        nm = cp.debugname if (cp and cp.debugname) else f"proto_{c.value}"
        return f"fn({nm})"
    if c.kind == "table":
        keys = [fmt_const(mod, p, k) for k in c.value[:6]]
        return "{" + ", ".join(keys) + (", ..." if len(c.value) > 6 else "") + "}"
    return repr(c.value)


def disasm_proto(mod: Module, p: Proto) -> list[str]:
    hdr = (
        f"; proto[{p.idx}] name={p.debugname or '<anon>'} "
        f"params={p.numparams} vararg={p.is_vararg} nups={p.nups} "
        f"maxstack={p.maxstacksize} line={p.linedefined} main={p.idx == mod.main_idx}"
    )
    out = [hdr]
    pc = 0
    while pc < len(p.code):
        insn = p.code[pc]
        op = insn & 0xFF
        a = (insn >> 8) & 0xFF
        b = (insn >> 16) & 0xFF
        c = (insn >> 24) & 0xFF
        d = (insn >> 16) & 0xFFFF
        sd = d - 0x10000 if (d & 0x8000) else d
        se = (insn >> 8) - 0x1000000 if (insn & 0x80000000) else (insn >> 8)
        name, mode = OPCODES.get(op, (f"OP_{op}", "ABC"))
        line_str = f"L{p.lines[pc]:<4d}" if pc < len(p.lines) else "     "
        aux = None
        if mode.endswith("_AUX") and pc + 1 < len(p.code):
            aux = p.code[pc + 1]

        comment = ""
        if mode == "NONE":
            args = ""
        elif mode == "A":
            args = f"r{a}"
        elif mode == "AB":
            args = f"r{a}, r{b}"
        elif mode == "ABC":
            args = f"r{a}, {b}, {c}"
        elif mode == "AD":
            args = f"r{a}, {d}"
            if name in ("LOADK", "DUPCLOSURE", "NEWCLOSURE", "DUPTABLE"):
                target_idx = p.child_protos[d] if (name == "NEWCLOSURE" and d < len(p.child_protos)) else d
                if name == "NEWCLOSURE" and d < len(p.child_protos):
                    cp = mod.protos[target_idx]
                    comment = f"; -> proto[{target_idx}] {cp.debugname or '<anon>'}"
                else:
                    comment = f"; {fmt_const(mod, p, d)}"
        elif mode == "AsD":
            args = f"r{a}, {sd:+d}"
            if "JUMP" in name or "FOR" in name:
                comment = f"; -> pc {pc + 1 + sd}"
        elif mode == "sD":
            args = f"{sd:+d}"
            comment = f"; -> pc {pc + 1 + sd}"
        elif mode == "sE":
            args = f"{se:+d}"
            comment = f"; -> pc {pc + 1 + se}"
        elif mode == "E":
            args = f"{se}"
        elif mode == "AC_AUX":
            args = f"r{a}, aux={aux}"
            if aux is not None:
                comment = f"; {fmt_const(mod, p, aux)}"
        elif mode == "AD_AUX":
            args = f"r{a}, {d}"
            if name == "GETIMPORT" and aux is not None:
                comment = f"; {decode_import_id(mod.strings, p.constants, aux)}"
        elif mode == "ABC_AUX":
            args = f"r{a}, r{b}, r{c}, aux={aux}"
            if name in ("GETTABLEKS", "SETTABLEKS", "NAMECALL") and aux is not None:
                comment = f"; {fmt_const(mod, p, aux)}"
        elif mode == "AB_AUX":
            args = f"r{a}, b={b}, aux={aux}"
        elif mode == "AsD_AUX":
            args = f"r{a}, {sd:+d}, aux={aux}"
            comment = f"; -> pc {pc + 1 + sd}"
        elif mode == "A_AUX":
            args = f"r{a}, aux={aux}"
            if aux is not None:
                comment = f"; {fmt_const(mod, p, aux)}"
        else:
            args = f"{a}, {b}, {c}"

        out.append(f"  {pc:04d} {line_str} {name:<14s} {args:<22s} {comment}".rstrip())
        pc += 2 if aux is not None else 1
    return out


def summarize_module(mod: Module) -> dict[str, Any]:
    nl_calls: set[str] = set()
    imports: set[str] = set()
    unknown_ops: set[int] = set()
    for s in mod.strings:
        if s.startswith("nl_"):
            nl_calls.add(s)
    for p in mod.protos:
        for c in p.constants:
            if c.kind == "import":
                imp = decode_import_id(mod.strings, p.constants, c.value)
                imports.add(imp)
                if imp.startswith("nl_"):
                    nl_calls.add(imp)
        pc = 0
        while pc < len(p.code):
            op = p.code[pc] & 0xFF
            if op not in OPCODES:
                unknown_ops.add(op)
                pc += 1
            else:
                mode = OPCODES[op][1]
                pc += 2 if mode.endswith("_AUX") else 1
    return {
        "proto_count": len(mod.protos),
        "string_count": len(mod.strings),
        "nl_calls": sorted(nl_calls),
        "imports": sorted(imports),
        "unknown_ops": sorted(unknown_ops),
        "strings": mod.strings,
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("files", nargs="*", help="Optional specific .binlua/.lua files to print disassembly for")
    ap.add_argument("--all", action="store_true", help="Parse entire extracted corpus and write script_map.json")
    ap.add_argument("--dump-dir", action="store_true", help="Write .disasm.txt files for all parsed scripts")
    args = ap.parse_args()

    extracted_root = Path(__file__).resolve().parent.parent / "local" / "extracted_scripts"
    manifest_path = extracted_root / "manifest.json"
    disasm_dir = extracted_root / "disasm"

    if args.files:
        for fp in args.files:
            p = Path(fp)
            data = p.read_bytes()
            mod = parse_luau_v3(data)
            print(f"=== {p} (protos={len(mod.protos)}, main={mod.main_idx}, strings={len(mod.strings)}) ===")
            for pr in mod.protos:
                for line in disasm_proto(mod, pr):
                    print(line)
            print()
        if not args.all:
            return 0

    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    parsed_ok = 0
    failed: list[dict[str, str]] = []
    entries: list[dict[str, Any]] = []
    all_unknown_ops: set[int] = set()

    for rec in manifest["scripts"]:
        fpath = extracted_root / rec["out_rel"]
        data = fpath.read_bytes()
        try:
            mod = parse_luau_v3(data)
            info = summarize_module(mod)
            parsed_ok += 1
            all_unknown_ops.update(info["unknown_ops"])
            entries.append(
                {
                    "toc": rec["toc"],
                    "vpath": rec["vpath"],
                    "out_rel": rec["out_rel"],
                    "size": rec["size"],
                    "proto_count": info["proto_count"],
                    "nl_calls": info["nl_calls"],
                    "imports": info["imports"],
                    "strings_sample": [s for s in info["strings"] if len(s) <= 120][:40],
                }
            )
            if args.dump_dir:
                out_txt = disasm_dir / (rec["out_rel"].removeprefix("raw/") + ".txt")
                out_txt.parent.mkdir(parents=True, exist_ok=True)
                lines = [f"; {rec['toc']} :: {rec['vpath']}"]
                for pr in mod.protos:
                    lines.extend(disasm_proto(mod, pr))
                out_txt.write_text("\n".join(lines) + "\n", encoding="utf-8")
        except Exception as exc:
            failed.append({"vpath": rec["vpath"], "toc": rec["toc"], "size": str(rec["size"]), "error": str(exc)})

    out_map = {
        "total": len(manifest["scripts"]),
        "parsed_ok": parsed_ok,
        "failed_count": len(failed),
        "unknown_ops": sorted(all_unknown_ops),
        "failed": failed[:50],
        "scripts": entries,
    }
    map_path = Path(__file__).resolve().parent.parent / "local" / "script_map.json"
    map_path.write_text(json.dumps(out_map, indent=2), encoding="utf-8")
    print(
        f"Parsed {parsed_ok}/{len(manifest['scripts'])} scripts "
        f"(failed={len(failed)}, unknown_ops={sorted(all_unknown_ops)}) -> {map_path}"
    )
    if failed:
        for fitem in failed[:10]:
            print("  FAIL:", fitem)
    return 0 if parsed_ok > 0 and len(failed) == 0 else (1 if parsed_ok == 0 else 0)


if __name__ == "__main__":
    sys.exit(main())
