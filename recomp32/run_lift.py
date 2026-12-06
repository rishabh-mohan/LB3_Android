"""End-to-end driver lifting LEGOBatman3.exe, d3dx9_43.dll, and D3DCompiler_43.dll to C11."""

from __future__ import annotations

import argparse
import glob
import json
import os
import sys
import time
from typing import Dict, List, Tuple

# Allow running as `python recomp32/run_lift.py` or `python -m recomp32.run_lift`.
_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if _ROOT not in sys.path:
    sys.path.insert(0, _ROOT)

from recomp32.c_codegen import (
    emit_module_shards,
    write_all_funcs_header,
    write_cmake_sources,
)
from recomp32.cfg_builder import build_cfg, save_cfg_json
from recomp32.pe_binary import PEBinary
from recomp32.x86_decoder import X86Decoder

DEFAULT_GAME_BINS = os.path.join(_ROOT, "game_bins")
DEFAULT_OUT_DIR = os.path.join(_ROOT, "generated")

TARGETS = [
    ("LEGOBatman3.exe", 0x00400000, "exe", "g_exe_funcs", "g_exe_func_count"),
    ("d3dx9_43.dll", 0x08000000, "d3dx9", "g_d3dx9_funcs", "g_d3dx9_func_count"),
    ("D3DCompiler_43.dll", 0x09000000, "d3dc", "g_d3dc_funcs", "g_d3dc_func_count"),
]


def _clean_old_shards(out_dir: str, prefixes: List[str]) -> None:
    if not os.path.isdir(out_dir):
        return
    for pfx in prefixes:
        for pat in (f"{pfx}_shard_*.c", f"{pfx}_table.c"):
            for f in glob.glob(os.path.join(out_dir, pat)):
                os.remove(f)


def lift_all(
    game_bins_dir: str = DEFAULT_GAME_BINS,
    out_dir: str = DEFAULT_OUT_DIR,
    shard_size: int = 300,
    emit_comments: bool = False,
    only: str = "",
) -> Dict[str, object]:
    t0 = time.time()
    os.makedirs(out_dir, exist_ok=True)

    selected = [t for t in TARGETS if not only or t[2] == only or t[0].lower() == only.lower()]
    if not selected:
        raise ValueError(f"No matching target for --only={only!r}")

    _clean_old_shards(out_dir, [t[2] for t in selected])

    decoder = X86Decoder()
    all_func_vas: List[int] = []
    all_c_files: List[str] = []
    table_decls: List[Tuple[str, str]] = []
    summary_modules: Dict[str, object] = {}
    total_unhandled: Dict[str, int] = {}

    for bin_name, base_va, prefix, tbl_sym, cnt_sym in selected:
        mt0 = time.time()
        bin_path = os.path.join(game_bins_dir, bin_name)
        print(f"[{prefix}] Loading {bin_path} @ 0x{base_va:08X} ...")
        pe = PEBinary(bin_path, base_va, bin_name)

        print(f"[{prefix}] Building CFG ...")
        cfg = build_cfg(pe, decoder=decoder, scan_prologues=True)
        cfg_json_path = os.path.join(out_dir, f"cfg_{prefix}.json")
        save_cfg_json(cfg, cfg_json_path)

        total_blocks = sum(len(f.blocks) for f in cfg.functions.values())
        total_insns = sum(
            len(b.insns) for f in cfg.functions.values() for b in f.blocks.values()
        )
        print(
            f"[{prefix}] CFG ready in {time.time() - mt0:.2f}s: "
            f"{len(cfg.functions)} funcs, {total_blocks} blocks, "
            f"{total_insns} insns, {len(cfg.jump_tables)} jump tables"
        )

        et0 = time.time()
        c_files, stats = emit_module_shards(
            cfg=cfg,
            out_dir=out_dir,
            prefix=prefix,
            table_symbol=tbl_sym,
            count_symbol=cnt_sym,
            shard_size=shard_size,
            emit_comments=emit_comments,
        )
        print(
            f"[{prefix}] Emitted {len(c_files) - 1} shards + {prefix}_table.c "
            f"in {time.time() - et0:.2f}s (unhandled={sum(stats.unhandled.values())})"
        )
        if stats.unhandled:
            print(f"[{prefix}] WARNING unhandled mnemonics: {dict(stats.unhandled)}")
            for k, v in stats.unhandled.items():
                total_unhandled[k] = total_unhandled.get(k, 0) + v

        all_func_vas.extend(cfg.functions.keys())
        all_c_files.extend(c_files)
        table_decls.append((tbl_sym, cnt_sym))
        summary_modules[prefix] = {
            "binary": bin_name,
            "base_va": f"0x{base_va:08X}",
            "entry_va": f"0x{pe.entry_va:08X}",
            "functions": len(cfg.functions),
            "blocks": total_blocks,
            "instructions": total_insns,
            "jump_tables": len(cfg.jump_tables),
            "shards": len(c_files) - 1,
            "table_file": f"{prefix}_table.c",
            "table_symbol": tbl_sym,
            "count_symbol": cnt_sym,
            "unhandled_opcodes": dict(stats.unhandled),
            "elapsed_sec": round(time.time() - mt0, 2),
        }

    write_all_funcs_header(out_dir, all_func_vas, table_decls)
    write_cmake_sources(out_dir, all_c_files)

    summary = {
        "total_functions": len(all_func_vas),
        "total_c_files": len(all_c_files),
        "total_unhandled": total_unhandled,
        "elapsed_sec": round(time.time() - t0, 2),
        "modules": summary_modules,
    }
    with open(os.path.join(out_dir, "lift_summary.json"), "w", encoding="utf-8") as fp:
        json.dump(summary, fp, indent=2)

    print(
        f"[DONE] Lifted {len(all_func_vas)} functions into {len(all_c_files)} C files "
        f"in {time.time() - t0:.2f}s (total unhandled={sum(total_unhandled.values())})"
    )
    return summary


def main() -> int:
    ap = argparse.ArgumentParser(description="Lift LB3 PE32 binaries to C11 shards.")
    ap.add_argument("--bins", default=DEFAULT_GAME_BINS, help="Directory containing PE32 binaries")
    ap.add_argument("--out", default=DEFAULT_OUT_DIR, help="Output directory for generated C")
    ap.add_argument("--shard-size", type=int, default=300, help="Functions per C shard (default 300)")
    ap.add_argument("--comments", action="store_true", help="Emit disassembly comments in C")
    ap.add_argument("--only", default="", help="Lift only one target (exe, d3dx9, d3dc)")
    ap.add_argument("--fail-on-unhandled", action="store_true", help="Exit 1 if any unhandled opcode")
    args = ap.parse_args()

    summary = lift_all(
        game_bins_dir=args.bins,
        out_dir=args.out,
        shard_size=args.shard_size,
        emit_comments=args.comments,
        only=args.only,
    )
    if args.fail_on_unhandled and summary["total_unhandled"]:
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
