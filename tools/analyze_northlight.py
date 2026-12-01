#!/usr/bin/env python3
"""
Static Northlight Engine analyzer for AlanWake2.exe (build 2026.2.3.0).

Reads AlanWake2.exe strictly READ-ONLY using pefile + capstone and produces:
  - local/nl_bindings_2026_2_3_0.json   (all 12 native Luau modules + >=500 nl_* bindings)
  - local/northlight_map_2026_2_3_0.json (Luau VM/C-API, r_String, ScriptSystem, entity handle,
                                          native Global Fact writers, Level-Load states, RTTI vtables)

Verifies known prologue signatures before writing outputs.
"""

from __future__ import annotations

import json
import os
import struct
import sys
from pathlib import Path
from typing import Any

import capstone
import pefile

REPO_ROOT = Path(__file__).resolve().parent.parent
GAME_EXE = Path(os.environ.get("AW2_GAME_DIR", r"C:\Program Files\Epic Games\AlanWake2")) / "AlanWake2.exe"
OUT_BINDINGS = REPO_ROOT / "local" / "nl_bindings_2026_2_3_0.json"
OUT_MAP = REPO_ROOT / "local" / "northlight_map_2026_2_3_0.json"

EXPECTED_SIZE = 62304768
EXPECTED_IMAGE_SIZE = 0x3F45000
TEXT_END_RVA = 0x2644000

NATIVE_MODULES: list[tuple[str, int]] = [
    ("animation", 0x1F1B630),
    ("audio",     0x1F17750),
    ("base",      0x1F0F070),
    ("coregame",  0x1F0B5D0),
    ("imgui",     0x1EEC1B0),
    ("input",     0x1EEBB80),
    ("physics",   0x1EE3F30),
    ("render",    0x1ECD850),
    ("ui",        0x1EBD100),
    ("implot",    0x1EEC190),
    ("bonsai",    0x1B71280),
    ("bigfish",   0x19B4760),
]

LUAU_CAPI: dict[str, tuple[int, bytes, str]] = {
    "luau_load":           (0x20ECE90, b"\x48\x89\x5C\x24", "int luau_load(lua_State* L, const char* chunkname, const char* data, size_t size, int env)"),
    "CompileAndLoadLuau":  (0x246C1C0, b"\x48\x89\x5C\x24\x08\x48\x89\x74\x24\x10\x48\x89\x7C\x24\x18\x4C", "bool CompileAndLoadLuau(lua_State* L, const char* src, size_t len, const char* chunk, r_String* err, int env, uint64_t optAndDebug)"),
    "r_String_dtor":       (0x240AB10, b"\x48\x83\xEC\x28\x0F\xB6\x51\x03", "void r_String::~r_String(void* self)"),
    "StringHash":          (0x24B16A0, b"\x40\x53\x41\x54\x41\x55\x41\x57\x48\x83\xEC\x48", "uint64_t StringHash(const char* s, size_t len)"),
    "CreateScriptVM":      (0x246ED30, b"\x48\x89\x5C\x24", "lua_State* CreateScriptVM(...)"),
    "lua_newstate":        (0x2103510, b"\x48\x89\x5C\x24", "lua_State* lua_newstate(lua_Alloc f, void* ud)"),
    "lua_close":           (0x2103F30, b"\x48\x89\x5C\x24\x08\x48\x89\x6C\x24\x10\x48\x89\x74\x24\x18\x57", "void lua_close(lua_State* L)"),
    "lua_pcall":           (0x21183B0, b"\x48\x89\x5C\x24\x08\x48\x89\x74\x24\x10\x57\x48\x83\xEC\x40", "int lua_pcall(lua_State* L, int nargs, int nresults, int errfunc)"),
    "lua_gettop":          (0x2119640, b"\x48\x8B\x51\x08\x48\xB8\xAB\xAA\xAA\xAA\xAA\xAA\xAA\x2A", "int lua_gettop(lua_State* L)"),
    "lua_settop":          (0x2119980, b"\x48\x63\xC2\x4C\x8B\xC1\x85\xD2\x78\x4C", "void lua_settop(lua_State* L, int idx)"),
    "lua_type":            (0x2118E10, b"\x48\x83\xEC\x28\x4C\x8B\xC1\x85\xD2", "int lua_type(lua_State* L, int idx)"),
    "lua_typename":        (0x2119760, b"\x83\xFA\xFF\x75\x08\x48\x8D\x05", "const char* lua_typename(lua_State* L, int t)"),
    "lua_toboolean":       (0x2119790, b"\x48\x83\xEC\x28\x4C\x8B\xC9\x85\xD2", "int lua_toboolean(lua_State* L, int idx)"),
    "lua_tonumberx":       (0x2119580, b"\x40\x53\x48\x83\xEC\x40\x49\x8B\xD8", "double lua_tonumberx(lua_State* L, int idx, int* isnum)"),
    "lua_tointegerx":      (0x2119300, b"\x40\x53\x48\x83\xEC\x40\x49\x8B\xD8", "int64_t lua_tointegerx(lua_State* L, int idx, int* isnum)"),
    "lua_tolstring":       (0x21191C0, b"\x48\x89\x5C\x24\x08\x48\x89\x74\x24\x10\x57\x48\x83\xEC\x20", "const char* lua_tolstring(lua_State* L, int idx, size_t* len)"),
    "lua_tovector":        (0x2119110, b"\x48\x83\xEC\x28\x4C\x8B\xC9\x85\xD2", "const float* lua_tovector(lua_State* L, int idx)"),
    "lua_topointer":       (0x2116EB0, b"\x48\x83\xEC\x28\x4C\x8B\xC9\x85\xD2", "const void* lua_topointer(lua_State* L, int idx)"),
    "lua_tolightuserdata": (0x2119010, b"\x48\x83\xEC\x28\x4C\x8B\xC9\x85\xD2", "void* lua_tolightuserdata(lua_State* L, int idx)"),
    "lua_objlen":          (0x21193D0, b"\x48\x83\xEC\x28\x4C\x8B\xC9\x85\xD2", "int lua_objlen(lua_State* L, int idx)"),
    "lua_getfield":        (0x2119670, b"\x48\x89\x5C\x24\x08\x48\x89\x74\x24\x10\x57\x48\x83\xEC\x40", "int lua_getfield(lua_State* L, int idx, const char* k)"),
    "lua_setfield":        (0x2118EA0, b"\x48\x89\x5C\x24\x08\x48\x89\x74\x24\x10\x57\x48\x83\xEC\x40", "void lua_setfield(lua_State* L, int idx, const char* k)"),
    "lua_rawget":          (0x21181C0, b"\x48\x89\x5C\x24\x08\x57\x48\x83\xEC\x20", "int lua_rawget(lua_State* L, int idx)"),
    "lua_rawgeti":         (0x2119490, b"\x48\x83\xEC\x28\x0F\xB6\x41\x01", "int lua_rawgeti(lua_State* L, int idx, int n)"),
    "lua_pushnil":         (0x21199F0, b"\x48\x8B\x41\x08\xC7\x40\x10\x00\x00\x00\x00", "void lua_pushnil(lua_State* L)"),
    "lua_pushnumber":      (0x2119620, b"\x48\x8B\x41\x08\xC5\xFB\x11\x08", "void lua_pushnumber(lua_State* L, double n)"),
    "lua_pushboolean":     (0x2119190, b"\x4C\x8B\x41\x08\x33\xC0\x85\xD2", "void lua_pushboolean(lua_State* L, int b)"),
    "lua_pushlstring":     (0x2118A60, b"\x48\x89\x5C\x24\x08\x48\x89\x6C\x24\x10\x48\x89\x74\x24\x18\x57", "void lua_pushlstring(lua_State* L, const char* s, size_t len)"),
    "lua_pushstring":      (0x2119540, b"\x48\x85\xD2\x75\x0D", "void lua_pushstring(lua_State* L, const char* s)"),
    "lua_pushvector":      (0x2119460, b"\x48\x8B\x41\x08", "void lua_pushvector(lua_State* L, float x, float y, float z, float w)"),
    "lua_pushvalue":       (0x2118910, b"\x48\x83\xEC\x28\x0F\xB6\x41\x01", "void lua_pushvalue(lua_State* L, int idx)"),
    "lua_pushcclosurek":   (0x2118CD0, b"\x48\x89\x5C\x24\x08", "void lua_pushcclosurek(...)"),
    "lua_next":            (0x2118070, b"\x40\x53\x48\x83\xEC\x20\x0F\xB6\x41\x01", "int lua_next(lua_State* L, int idx)"),
    "lua_remove":          (0x2118120, b"\x48\x83\xEC\x28\x48\x63\xC2", "void lua_remove(lua_State* L, int idx)"),
    "lua_checkstack":      (0x2117650, b"\x48\x89\x5C\x24\x08\x57\x48\x83\xEC\x20", "int lua_checkstack(lua_State* L, int sz)"),
}

HOOK_TARGETS: dict[str, tuple[int, bytes, str]] = {
    "coregame_register":    (0x1F0B5D0, b"\x48\x89\x5C\x24\x08\x48\x89\x74\x24\x10\x48\x89\x7C\x24\x18\x4C", "Registers coregame nl_* globals onto gameplay lua_State*"),
    "lua_close":            (0x2103F30, b"\x48\x89\x5C\x24\x08\x48\x89\x6C\x24\x10\x48\x89\x74\x24\x18\x57", "Destroys lua_State*"),
    "LuaSetFact":           (0x1EFC610, b"\x48\x89\x6C\x24\x10\x48\x89\x74\x24\x18\x4C\x89\x4C\x24\x20\x57", "Lua fact write funnel (has string name on Lua stack + FactContainer* + FactKey*)"),
    "SetFactBool":          (0x01EACD0, b"\x48\x89\x5C\x24\x08\x48\x89\x74\x24\x10\x57\x48\x83\xEC\x40\x48", "Native C++ FactContainer bool write"),
    "SetFactDouble":        (0x01F3A20, b"\x48\x89\x5C\x24\x08\x48\x89\x74\x24\x10\x57\x48\x83\xEC\x50\x48", "Native C++ FactContainer double write"),
    "SetFactString":        (0x025E550, b"\x48\x89\x5C\x24\x08\x48\x89\x6C\x24\x10\x48\x89\x74\x24\x18\x57", "Native C++ FactContainer string write"),
    "SetFactVector":        (0x0F640D0, b"\x48\x89\x5C\x24\x08\x48\x89\x74\x24\x10\x57\x48\x83\xEC\x50\x48", "Native C++ FactContainer vector4 write"),
    "LoadingLevel_OnEnter": (0x184A7A0, b"\x40\x53\x48\x83\xEC\x20\x48\x8B\xD9\xE8", "ProgramFlowServerStateLoadingLevel::OnEnter (slot 3)"),
    "LoadingLevel_OnExit":  (0x184A6E0, b"\x40\x53\x48\x83\xEC\x30\x48\x8B\xD9\xE8", "ProgramFlowServerStateLoadingLevel::OnExit (slot 4)"),
}

RTTI_CLASSES = [
    "DynamicSpawnerSingletonComponent",
    "GameSpawnerSingletonComponent",
    "EntitySpawnerComponent",
    "GameHealthComponent",
    "BodyPartDamageReceiver",
    "DamageReactionComponent",
    "QuestNodeComponent",
    "ProgramFlowServerStateLoadingLevel",
]


def read_cstr(pe: pefile.PE, rva: int, max_len: int = 128) -> str | None:
    try:
        off = pe.get_offset_from_rva(rva)
    except Exception:
        return None
    if off < 0 or off >= len(pe.__data__):
        return None
    chunk = pe.__data__[off:off + max_len]
    nul = chunk.find(b"\0")
    if nul >= 0:
        chunk = chunk[:nul]
    if not chunk:
        return None
    try:
        s = chunk.decode("ascii")
    except UnicodeDecodeError:
        return None
    if all(32 <= ord(c) < 127 for c in s):
        return s
    return None


def load_pdata_functions(pe: pefile.PE) -> dict[int, int]:
    pdata_dir = pe.OPTIONAL_HEADER.DATA_DIRECTORY[3]
    off = pe.get_offset_from_rva(pdata_dir.VirtualAddress)
    pdata = pe.__data__[off:off + pdata_dir.Size]
    funcs: dict[int, int] = {}
    for i in range(0, len(pdata), 12):
        b, e, _ = struct.unpack_from("<III", pdata, i)
        if b and e > b:
            funcs[b] = e
    return funcs


def extract_module_bindings(
    pe: pefile.PE,
    md: capstone.Cs,
    funcs: dict[int, int],
    mod_name: str,
    start_rva: int,
) -> list[dict[str, Any]]:
    img = pe.OPTIONAL_HEADER.ImageBase
    end_rva = funcs.get(start_rva, start_rva + 0x400)
    fo = pe.get_offset_from_rva(start_rva)
    code = pe.__data__[fo:fo + (end_rva - start_rva)]

    reg_val: dict[int, int] = {}
    slots: dict[tuple[int, int], int] = {}
    trailing: dict[str, int] = {}
    last_fn: int | None = None
    last_str: str | None = None

    for ins in md.disasm(code, img + start_rva):
        if ins.mnemonic == "lea" and len(ins.operands) == 2:
            op0, op1 = ins.operands
            if op1.type == capstone.x86.X86_OP_MEM and op1.mem.base == capstone.x86.X86_REG_RIP:
                target_rva = ins.address + ins.size + op1.mem.disp - img
                reg_val[op0.reg] = target_rva
                s = read_cstr(pe, target_rva, 96)
                if op0.reg == capstone.x86.X86_REG_RDX and target_rva in funcs:
                    last_fn = target_rva
                elif s and not s.startswith("<"):
                    last_str = s
        elif ins.mnemonic == "mov" and len(ins.operands) == 2:
            op0, op1 = ins.operands
            if op0.type == capstone.x86.X86_OP_MEM and op1.type == capstone.x86.X86_OP_REG:
                if op0.mem.base in (capstone.x86.X86_REG_RSP, capstone.x86.X86_REG_RBP) and op1.reg in reg_val:
                    slots[(op0.mem.base, op0.mem.disp)] = reg_val[op1.reg]
            elif op0.type == capstone.x86.X86_OP_REG and op1.type == capstone.x86.X86_OP_REG:
                if op1.reg in reg_val:
                    reg_val[op0.reg] = reg_val[op1.reg]
        elif ins.mnemonic == "call" and ins.operands and ins.operands[0].type == capstone.x86.X86_OP_IMM:
            callee = ins.operands[0].imm - img
            if callee == 0x2118CD0 and last_fn and last_str:
                trailing[last_str] = last_fn
                last_fn = None

    out: list[dict[str, Any]] = []
    seen: set[str] = set()
    for (base, disp), str_rva in sorted(slots.items()):
        if (base, disp + 8) not in slots:
            continue
        name = read_cstr(pe, str_rva, 96)
        fn_rva = slots[(base, disp + 8)]
        if not name or name in seen or fn_rva <= 0 or fn_rva >= TEXT_END_RVA:
            continue
        seen.add(name)
        out.append({"name": name, "module": mod_name, "rva": hex(fn_rva)})

    for name, fn_rva in sorted(trailing.items()):
        if name not in seen and 0 < fn_rva < TEXT_END_RVA:
            seen.add(name)
            out.append({"name": name, "module": mod_name, "rva": hex(fn_rva)})

    return out


def resolve_rtti(pe: pefile.PE, query: str) -> list[dict[str, Any]]:
    img = pe.OPTIONAL_HEADER.ImageBase
    raw = pe.__data__
    qbytes = query.encode("ascii")
    results: list[dict[str, Any]] = []
    seen_td: set[int] = set()
    idx = 0
    while True:
        idx = raw.find(qbytes, idx)
        if idx < 0:
            break
        st = raw.rfind(b".?", max(0, idx - 48), idx + 1)
        if st >= 0 and (idx - st < 40):
            end_z = raw.find(b"\0", st)
            mangled = raw[st:end_z].decode("ascii", "replace")
            if mangled.startswith((".?AV", ".?AU")) and mangled.endswith("@@") and "<" not in mangled:
                pass
            # Also capture exact template ComponentStub match for BodyPartDamageReceiver
            if (("<" not in mangled) or ("BodyPartDamageReceiver" in mangled and "ComponentStub" in mangled)) and mangled.endswith("@@"):
                td_off = st - 16
                td_rva = pe.get_rva_from_offset(td_off)
                if td_rva not in seen_td:
                    seen_td.add(td_rva)
                    needle = struct.pack("<I", td_rva)
                    cols = []
                    cidx = 0
                    while True:
                        cidx = raw.find(needle, cidx)
                        if cidx < 0:
                            break
                        if cidx >= 12 and cidx + 12 <= len(raw):
                            sig, moff, cd = struct.unpack_from("<III", raw, cidx - 12)
                            p_self = struct.unpack_from("<I", raw, cidx + 8)[0]
                            col_rva = pe.get_rva_from_offset(cidx - 12)
                            if sig == 1 and p_self == col_rva:
                                vpat = struct.pack("<Q", img + col_rva)
                                vidx = 0
                                vts = []
                                while True:
                                    vidx = raw.find(vpat, vidx)
                                    if vidx < 0:
                                        break
                                    vt_rva = pe.get_rva_from_offset(vidx + 8)
                                    slots = []
                                    for k in range(12):
                                        q = struct.unpack_from("<Q", raw, vidx + 8 + k * 8)[0]
                                        if img <= q < img + TEXT_END_RVA:
                                            slots.append(hex(q - img))
                                        else:
                                            break
                                    vts.append({"vtable_rva": hex(vt_rva), "slots": slots})
                                    vidx += 8
                                cols.append({"col_rva": hex(col_rva), "offset": moff, "cd_offset": cd, "vtables": vts})
                        cidx += 4
                    if cols:
                        results.append({"mangled": mangled, "td_rva": hex(td_rva), "cols": cols})
        idx += len(qbytes)
    return results


def verify_prologue(pe: pefile.PE, name: str, rva: int, expected: bytes) -> str:
    off = pe.get_offset_from_rva(rva)
    actual = pe.__data__[off:off + len(expected)]
    if actual != expected:
        raise RuntimeError(f"Prologue mismatch for {name} @ {hex(rva)}: got {actual.hex()} expected {expected.hex()}")
    full16 = pe.__data__[off:off + 16]
    return full16.hex()


def main() -> int:
    if not GAME_EXE.exists():
        print(f"ERROR: missing {GAME_EXE}", file=sys.stderr)
        return 1
    size = GAME_EXE.stat().st_size
    if size != EXPECTED_SIZE:
        print(f"ERROR: size {size} != {EXPECTED_SIZE}", file=sys.stderr)
        return 1

    pe = pefile.PE(str(GAME_EXE), fast_load=True)
    if pe.OPTIONAL_HEADER.SizeOfImage != EXPECTED_IMAGE_SIZE:
        print(f"ERROR: SizeOfImage {hex(pe.OPTIONAL_HEADER.SizeOfImage)} != {hex(EXPECTED_IMAGE_SIZE)}", file=sys.stderr)
        return 1

    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = True
    funcs = load_pdata_functions(pe)

    # Verify Luau C API + Hook targets
    capi_map: dict[str, Any] = {}
    for k, (rva, exp, sig) in LUAU_CAPI.items():
        bytes16 = verify_prologue(pe, k, rva, exp)
        capi_map[k] = {"rva": hex(rva), "signature": sig, "bytes16": bytes16}

    hooks_map: dict[str, Any] = {}
    for k, (rva, exp, desc) in HOOK_TARGETS.items():
        bytes16 = verify_prologue(pe, k, rva, exp)
        hooks_map[k] = {"rva": hex(rva), "description": desc, "bytes16": bytes16}

    # Verify luaT_typenames @ 0x2986510
    img = pe.OPTIONAL_HEADER.ImageBase
    t_off = pe.get_offset_from_rva(0x2986510)
    t_names = {}
    for i in range(10):
        ptr = struct.unpack_from("<Q", pe.__data__, t_off + i * 8)[0]
        if img <= ptr < img + EXPECTED_IMAGE_SIZE:
            t_names[str(i)] = read_cstr(pe, ptr - img, 32)

    # Extract all 12 native modules
    all_bindings: list[dict[str, Any]] = []
    module_counts: dict[str, int] = {}
    by_name: dict[str, dict[str, Any]] = {}
    for mod_name, mod_rva in NATIVE_MODULES:
        entries = extract_module_bindings(pe, md, funcs, mod_name, mod_rva)
        module_counts[mod_name] = len(entries)
        all_bindings.extend(entries)
        for e in entries:
            by_name[e["name"]] = e

    nl_entries = [b for b in all_bindings if b["name"].startswith("nl_")]
    if len(nl_entries) < 500:
        raise RuntimeError(f"Expected >= 500 nl_* bindings, got {len(nl_entries)}")

    OUT_BINDINGS.parent.mkdir(parents=True, exist_ok=True)
    OUT_BINDINGS.write_text(
        json.dumps(
            {
                "exe_version": "2026.2.3.0",
                "total_bindings": len(all_bindings),
                "nl_prefixed_count": len(nl_entries),
                "module_counts": module_counts,
                "module_initializers": {m: hex(r) for m, r in NATIVE_MODULES},
                "bindings": all_bindings,
            },
            indent=2,
        ),
        encoding="utf-8",
    )

    # Resolve key gameplay nl_* targets
    key_names = [
        "nl_player", "nl_world_position", "nl_world_rotation", "nl_move_world",
        "nl_spawn", "nl_spawn_with_owner", "nl_spawn_bundle", "nl_destroy", "nl_is_alive",
        "nl_anim_event", "nl_anim_param_float", "nl_anim_source_play",
        "nl_global_fact", "nl_init_global_fact", "nl_add_global_fact_listener",
        "nl_entity_fact", "nl_timeline_world_fact",
        "nl_game_world", "nl_game_episode", "nl_game_jump_to",
        "nl_game_load_episode", "nl_game_start_episode", "nl_game_start_world", "nl_game_save",
    ]
    key_targets = {n: by_name.get(n) for n in key_names}
    missing = [n for n, v in key_targets.items() if v is None]
    if missing:
        raise RuntimeError(f"Missing key bindings: {missing}")

    # Resolve RTTI vtables
    rtti_map = {cls: resolve_rtti(pe, cls) for cls in RTTI_CLASSES}

    northlight_map = {
        "exe_version": "2026.2.3.0",
        "expected_size": EXPECTED_SIZE,
        "expected_size_of_image": hex(EXPECTED_IMAGE_SIZE),
        "luau_vm": {
            "bytecode_version": 3,
            "tvalue_size": 24,
            "tvalue_tt_offset": 16,
            "lua_state_top_offset": 8,
            "lua_state_base_offset": 16,
            "lua_state_global_offset": 24,
            "lua_state_userdata_offset": 120,
            "pseudo_registry": -10000,
            "pseudo_environ": -10001,
            "pseudo_globals": -10002,
            "tstring_len_offset": 20,
            "tstring_data_offset": 24,
            "type_tags": t_names,
        },
        "r_string_256": {
            "size": 264,
            "init_header_qword": "0x20000020",
            "len_offset": 4,
            "buf_or_ptr_offset": 8,
            "dtor_rva": hex(0x240AB10),
        },
        "script_system": {
            "ctor_rva": hex(0x1EC99E0),
            "dtor_rva": hex(0x1EC9850),
            "ecs_singleton_alloc_rva": hex(0x1ECB0C0),
            "lua_state_member_offset": 8,
            "userdata_backptr_offset": 16,
            "global_fact_container_from_userdata_offset": 16,
        },
        "entity_handle_representation": {
            "luau_tag": 2,
            "luau_type_name": "userdata (LUA_TLIGHTUSERDATA)",
            "value_offset_in_tvalue": 0,
            "size_bytes": 8,
        },
        "global_fact_system": {
            "string_hash_algo": "CityHash64",
            "string_hash_rva": hex(0x24B16A0),
            "lua_set_fact_funnel_rva": hex(0x1EFC610),
            "native_set_bool_rva": hex(0x01EACD0),
            "native_set_double_rva": hex(0x01F3A20),
            "native_set_string_rva": hex(0x025E550),
            "native_set_vector_rva": hex(0x0F640D0),
            "native_get_or_insert_slot_rva": hex(0x01EB860),
        },
        "c_api": capi_map,
        "hook_targets": hooks_map,
        "key_nl_targets": key_targets,
        "rtti_vtables": rtti_map,
    }

    OUT_MAP.write_text(json.dumps(northlight_map, indent=2), encoding="utf-8")
    print(f"Verified prologues OK. Bindings={len(all_bindings)} (nl_*={len(nl_entries)}) -> {OUT_BINDINGS}")
    print(f"Module breakdown: {module_counts}")
    print(f"Map written -> {OUT_MAP}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
