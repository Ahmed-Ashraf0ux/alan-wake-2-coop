#!/usr/bin/env python3
"""Read-only extractor for .binlua / .lua scripts inside Alan Wake 2 *.rmdtoc archives."""

from __future__ import annotations

import json
import os
import struct
import sys
from pathlib import Path
from typing import Any

import lz4.block  # type: ignore

DEFAULT_PACK_DIR = Path(os.environ.get("AW2_GAME_DIR", r"C:\Program Files\Epic Games\AlanWake2")) / "data_pack2" / "pc"
OUT_BASE = Path(__file__).resolve().parent.parent / "local" / "extracted_scripts"
MAX_TOTAL_BYTES = 100 * 1024 * 1024  # 100 MB hard safety cap on D:


def _decompress_toc_metadata(f, ci_off: int, ci_sz: int) -> bytes:
    f.seek(ci_off)
    buf = bytearray()
    for _ in range(ci_sz // 16):
        is_c, _fi, _u2, boff, u3, busz, bsz = struct.unpack("<BBBIbii", f.read(16))
        pos = f.tell()
        real_off = boff + ((u3 & 0xFF) << 32)
        f.seek(real_off)
        if bsz == 0 or is_c == 0:
            buf.extend(f.read(busz))
        else:
            buf.extend(lz4.block.decompress(f.read(bsz), uncompressed_size=busz))
        f.seek(pos)
    return bytes(buf)


def parse_and_extract_toc(toc_path: Path, raw_out_root: Path, running_bytes: list[int]) -> list[dict[str, Any]]:
    toc_stem = toc_path.stem
    records: list[dict[str, Any]] = []

    with toc_path.open("rb") as f:
        hdr = struct.unpack("<22i", f.read(88))
        (
            magic, unko, ci_off, ci_sz,
            rp_off, rp_cnt,
            t1_off, t1_cnt,
            t2_off, t2_cnt,
            n_off, n_sz,
            _t3_off, _t3_cnt,
            _t4_off, _t4_sz,
            _u0, _u1, _u2, _u3,
            t5_off, _t5_sz,
        ) = hdr
        if magic != 0x52544F43:
            raise ValueError(f"{toc_path}: unexpected magic 0x{magic:08X}")

        meta = _decompress_toc_metadata(f, ci_off, ci_sz)

    names = meta[n_off : n_off + n_sz]

    blobs: list[Path] = []
    for i in range(rp_cnt):
        no, nl, _h = struct.unpack_from("<iiQ", meta, rp_off + i * 16)
        rel = names[no : no + nl].decode("utf-8", "replace")
        p = (toc_path.parent / rel).resolve()
        if not p.is_file():
            # Fallback matching RMDTOC-Tool's Replace("../pc/", "")
            p = (toc_path.parent / rel.replace("../pc/", "")).resolve()
        blobs.append(p)

    files = []
    for i in range(t2_cnt):
        co, cs, fid, no, nl, dsz, _do, _ds = struct.unpack_from("<8i", meta, t2_off + i * 32)
        nm = names[no : no + nl].decode("utf-8", "replace")
        files.append((i, co, cs, fid, nm, dsz))

    folders = []
    for i in range(t1_cnt):
        level, f_idx, f_cnt, files_idx, files_cnt, no, nl = struct.unpack_from("<7i", meta, t1_off + i * 28)
        nm = names[no : no + nl].decode("utf-8", "replace")
        folders.append((level, f_idx, f_cnt, files_idx, files_cnt, nm))

    # Reconstruct full virtual path per file index
    file_vpaths: dict[int, str] = {}
    if folders:
        stack: list[tuple[int, str]] = [(0, "")]
        seen_folders: set[int] = set()
        while stack:
            fidx, prefix = stack.pop()
            if fidx in seen_folders or fidx < 0 or fidx >= len(folders):
                continue
            seen_folders.add(fidx)
            _lvl, ch_start, ch_cnt, fl_start, fl_cnt, fname = folders[fidx]
            cur_dir = prefix if fidx == 0 else (f"{prefix}/{fname}" if prefix else fname)
            for j in range(fl_start, min(len(files), fl_start + fl_cnt)):
                file_vpaths[j] = f"{cur_dir}/{files[j][4]}" if cur_dir else files[j][4]
            for c in range(ch_start, min(len(folders), ch_start + ch_cnt)):
                stack.append((c, cur_dir))

    open_blobs: dict[Path, Any] = {}
    try:
        for idx, co, cs, fid, nm, dsz in files:
            low = nm.lower()
            if not (low.endswith(".binlua") or low.endswith(".lua")):
                continue
            vpath = file_vpaths.get(idx, f"__unparented/{nm}")
            # Sanitize relative path
            rel_parts = [part for part in vpath.replace("\\", "/").split("/") if part and part not in (".", "..")]
            rel_posix = "/".join(rel_parts)

            chunks = bytearray()
            for j in range(cs // 16):
                is_c, b_fi, _u2, boff, u3, busz, bsz = struct.unpack_from("<BBBIbii", meta, t5_off + co + j * 16)
                blob_path = blobs[b_fi]
                if blob_path not in open_blobs:
                    open_blobs[blob_path] = blob_path.open("rb")
                bf = open_blobs[blob_path]
                bf.seek(boff + ((u3 & 0xFF) << 32))
                if bsz == 0 or is_c == 0:
                    chunks.extend(bf.read(busz))
                else:
                    chunks.extend(lz4.block.decompress(bf.read(bsz), uncompressed_size=busz))

            running_bytes[0] += len(chunks)
            if running_bytes[0] > MAX_TOTAL_BYTES:
                raise RuntimeError(f"Extraction aborted: exceeded {MAX_TOTAL_BYTES} byte cap")

            out_path = raw_out_root / toc_stem / Path(*rel_parts)
            out_path.parent.mkdir(parents=True, exist_ok=True)
            out_path.write_bytes(chunks)
            records.append(
                {
                    "toc": toc_path.name,
                    "vpath": rel_posix,
                    "out_rel": str(out_path.relative_to(OUT_BASE)).replace("\\", "/"),
                    "size": len(chunks),
                    "header_decompress_size": dsz,
                    "file_id": fid,
                }
            )
    finally:
        for bf in open_blobs.values():
            bf.close()

    return records


def main() -> int:
    OUT_BASE.mkdir(parents=True, exist_ok=True)
    raw_root = OUT_BASE / "raw"
    raw_root.mkdir(parents=True, exist_ok=True)

    tocs = sorted(DEFAULT_PACK_DIR.glob("*-generic.rmdtoc"))
    if not tocs:
        print(f"ERROR: no *-generic.rmdtoc found in {DEFAULT_PACK_DIR}", file=sys.stderr)
        return 1

    all_records: list[dict[str, Any]] = []
    running = [0]
    for toc in tocs:
        recs = parse_and_extract_toc(toc, raw_root, running)
        print(f"{toc.name}: extracted {len(recs)} script(s)")
        all_records.extend(recs)

    manifest = {
        "source_dir": str(DEFAULT_PACK_DIR),
        "tocs": [t.name for t in tocs],
        "count": len(all_records),
        "total_bytes": running[0],
        "scripts": all_records,
    }
    (OUT_BASE / "manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    print(f"Total extracted: {len(all_records)} scripts, {running[0] / (1024*1024):.2f} MB")
    return 0


if __name__ == "__main__":
    sys.exit(main())
