"""Multi-pass Control Flow Graph (CFG) builder for relocated x86-32 PE binaries.

Discovers reachable functions, basic blocks, tail calls, and switch jump tables
across both split-.rdata executables (LEGOBatman3.exe) and merged-.text/.rdata
DLLs (d3dx9_43.dll, D3DCompiler_43.dll) while rejecting embedded data blobs
(strings, floats, vtables, jump tables, lookup tables).
"""

from __future__ import annotations

import bisect
import json
import os
from dataclasses import dataclass, field
from typing import Any, Dict, List, Optional, Set, Tuple

from .pe_binary import PEBinary
from .x86_decoder import (
    Insn,
    Operand,
    X86Decoder,
    is_string_op,
    normalize_mnemonic,
    parse_operands,
)

# Source priority order (higher priority wins if a function is discovered via multiple passes).
_SOURCE_PRIORITY: Dict[str, int] = {
    "entry": 8,
    "export": 7,
    "tls": 6,
    "seh": 5,
    "call": 4,
    "reloc_data": 3,
    "reloc_exec": 2,
    "prologue": 1,
}

# Canonical conditional jump / loop mnemonics produced by X86Decoder.
_COND_JCC = frozenset({
    "je", "jne", "jb", "jae", "jbe", "ja",
    "jl", "jge", "jle", "jg",
    "js", "jns", "jo", "jno", "jp", "jnp",
    "jecxz", "jcxz", "loop", "loope", "loopne",
})

# Non-branch instructions that terminate a basic block.
_BLOCK_TERMINATORS = frozenset({
    "ret", "retf", "iret", "iretd", "int3", "ud2", "hlt",
})

# Ring-0 / 16-bit / BCD / privileged / non-Win32 mnemonics that never appear in
# legitimate 32-bit MSVC Win32 user-mode code.
_FORBIDDEN_MNEMS = frozenset({
    # Port I/O
    "in", "out", "insb", "insw", "insd", "outsb", "outsw", "outsd",
    # Privileged / system / ring-0
    "hlt", "cli", "sti", "iret", "iretd", "iretq",
    "sldt", "lgdt", "sgdt", "lldt", "lidt", "sidt", "ltr", "str",
    "lar", "lsl", "smsw", "lmsw", "clts", "verr", "verw",
    "invd", "wbinvd", "invlpg", "wrmsr", "rdmsr", "rdpmc",
    "syscall", "sysret", "sysenter", "sysexit", "swapgs", "rsm",
    "monitor", "mwait", "vmcall", "vmlaunch", "vmresume", "vmxoff", "vmxon",
    # 16-bit / BCD / far transfer / obsolete
    "arpl", "bound", "lds", "les", "lfs", "lgs", "lss",
    "ljmp", "lcall", "retf",
    "aaa", "aas", "aam", "aad", "daa", "das", "into", "salc",
    "pushaw", "popaw", "pushfw", "popfw", "enter",
    # Software interrupt / debug traps never emitted as normal code
    "int", "int1", "icebp",
    # MPX / esoteric x87
    "bndldx", "bndstx", "bndmk", "bndcl", "bndcu", "bndcn", "bndmov",
    "fstpnce", "ffreep", "fbld", "fbstp",
    # Prefetch / misc invalid
    "prefetchw", "wait_bad",
})

_UPPER_BOUND_INCLUSIVE_JCC = frozenset({"ja", "jg", "jbe", "jle"})
_UPPER_BOUND_EXCLUSIVE_JCC = frozenset({"jae", "jge", "jb", "jl"})

_DISASM_CHUNK_SIZE = 256
_DRY_CHUNK_SIZE = 192
_MAX_JT_ENTRIES = 512
_JT_MIN_DELTA = -0x20000
_JT_MAX_DELTA = 0x40000

# Common canonical mnemonics with no prefix and no alias/disambiguation needed.
_FAST_CANONICAL_MNEMS = frozenset({
    "mov", "push", "pop", "call", "add", "sub", "cmp", "test", "lea", "xor",
    "and", "or", "ret", "jmp", "je", "jne", "jb", "jae", "jbe", "ja",
    "jl", "jge", "jle", "jg", "js", "jns", "jp", "jnp", "jo", "jno",
    "fld", "fstp", "fst", "fmul", "fadd", "fsub", "fdiv", "fldz", "fld1",
    "fxch", "fnstsw", "fcom", "fcomp", "fcompp", "fmulp", "faddp", "fsubp",
    "fsubrp", "fdivp", "fdivrp", "fchs", "fild", "fistp", "fldcw", "fnstcw",
    "inc", "dec", "movzx", "movsx", "imul", "mul", "idiv", "div",
    "shl", "shr", "sar", "rol", "ror", "adc", "sbb", "neg", "not",
    "nop", "int3", "leave", "cdq", "cwde", "xchg", "cld", "std", "sahf",
    "movaps", "movups", "movss", "addps", "mulps", "subps", "divps",
    "xorps", "andps", "orps", "andnps", "shufps", "unpcklps", "unpckhps",
    "movq", "movd", "movdqa", "movapd", "pxor", "pand", "por",
    "sete", "setne", "setb", "setae", "setbe", "seta", "setl", "setge", "setle", "setg",
})

_LOCAL_OPS_CACHE: Dict[str, Tuple[Operand, ...]] = {}
_LOCAL_OPS_CACHE_MAX = 400000


def _fast_parse_operands(op_str: str) -> Tuple[Operand, ...]:
    """Fast wrapper over parse_operands avoiding regex/genexpr for plain hex immediates."""
    if not op_str:
        return ()
    cached = _LOCAL_OPS_CACHE.get(op_str)
    if cached is not None:
        return cached
    if (
        len(op_str) > 2
        and op_str[0] == "0"
        and op_str[1] == "x"
        and "," not in op_str
        and ":" not in op_str
        and " " not in op_str
    ):
        return (Operand(kind="imm", size=0, imm=int(op_str, 16)),)
    ops = parse_operands(op_str)
    if len(_LOCAL_OPS_CACHE) < _LOCAL_OPS_CACHE_MAX:
        _LOCAL_OPS_CACHE[op_str] = ops
    return ops


@dataclass
class BasicBlock:
    start_va: int
    end_va: int
    insns: List[Insn]
    succs: List[int] = field(default_factory=list)
    jump_table: Optional[Dict[str, Any]] = None  # {'table_va': int, 'targets': List[int]}
    tail_calls: List[int] = field(default_factory=list)


@dataclass
class FunctionCFG:
    entry_va: int
    name: str  # f"sub_{entry_va:08X}"
    blocks: Dict[int, BasicBlock]  # sorted by start_va
    source: str  # 'entry'|'export'|'tls'|'seh'|'call'|'reloc_data'|'reloc_exec'|'prologue'
    is_export: bool = False
    export_name: str = ""


@dataclass
class ModuleCFG:
    pe: PEBinary
    functions: Dict[int, FunctionCFG]  # sorted by entry_va
    jump_tables: Dict[int, List[int]]  # table_va -> unique target VAs
    skipped_blobs: List[Dict[str, Any]]


class _RangeSet:
    """Fast sorted interval container for non-code data blobs inside .text."""

    __slots__ = ("_starts", "_ends")

    def __init__(self) -> None:
        self._starts: List[int] = []
        self._ends: List[int] = []

    def add(self, start: int, end: int) -> None:
        if end <= start:
            return
        idx = bisect.bisect_left(self._starts, start)
        # Merge with previous interval if overlapping/adjacent
        if idx > 0 and self._ends[idx - 1] >= start:
            idx -= 1
            start = min(start, self._starts[idx])
            end = max(end, self._ends[idx])
            self._starts[idx] = start
            self._ends[idx] = end
        else:
            self._starts.insert(idx, start)
            self._ends.insert(idx, end)
        # Merge with following intervals
        while idx + 1 < len(self._starts) and self._starts[idx + 1] <= self._ends[idx]:
            self._ends[idx] = max(self._ends[idx], self._ends[idx + 1])
            del self._starts[idx + 1]
            del self._ends[idx + 1]

    def contains(self, va: int) -> bool:
        idx = bisect.bisect_right(self._starts, va) - 1
        return idx >= 0 and va < self._ends[idx]

    def next_start_after(self, va: int) -> int:
        idx = bisect.bisect_left(self._starts, va)
        if idx < len(self._starts):
            return self._starts[idx]
        return 0xFFFFFFFF


class _CFGBuilder:
    """Stateful multi-pass CFG builder for a single PEBinary."""

    def __init__(self, pe: PEBinary, decoder: X86Decoder, scan_prologues: bool) -> None:
        self.pe = pe
        self.decoder = decoder
        self.scan_prologues = scan_prologues

        self.img = pe.image
        self.img_bytes = bytes(pe.image)
        self.tbase = pe.target_base
        self.image_end = pe.target_base + pe.image_size
        self.reloc_map = pe.reloc_map
        self.reloc_vas = pe.reloc_vas
        self.iat_map = pe.iat_map
        self.has_separate_rdata = pe.has_separate_rdata()

        # Fast exec-section bounds cache.
        self.exec_ranges: List[Tuple[int, int]] = [
            (s.va, s.end_va) for s in pe.exec_sections
        ]
        self._single_exec = len(self.exec_ranges) == 1
        if self._single_exec:
            self._exec_start, self._exec_end = self.exec_ranges[0]
        else:
            self._exec_start, self._exec_end = 0, 0

        # Non-code data ranges inside executable sections (PE dirs + jump tables +
        # switch byte tables + merged-.text vtables).
        self.data_blobs = _RangeSet()
        for s, e in pe.non_code_ranges:
            self.data_blobs.add(s, e)
        self.skipped_blobs: List[Dict[str, Any]] = []
        self._recorded_blobs: Set[Tuple[int, int]] = set()

        # Decoded instruction cache: va -> Insn (only for confirmed/traced code).
        self.insn_cache: Dict[int, Insn] = {}
        self.bad_vas: Set[int] = set()
        self._rejected_strict: Set[int] = set()
        self._rejected_loose: Set[int] = set()

        # Discovered CFG discovery state.
        self.known_funcs: Dict[int, str] = {}
        self.visited_insns: Set[int] = set()
        self.explored_blocks: Set[int] = set()

        # Switch jump tables.
        self.jump_tables: Dict[int, List[int]] = {}
        self.jmp_to_table: Dict[int, int] = {}
        self.jt_slot_vas: Set[int] = set()

        # References harvested from decoded code during exploration.
        self.vtable_roots_seen: Set[int] = set()
        self.discovered_vtable_funcs: Dict[int, str] = {}  # va -> 'reloc_data'|'reloc_exec'
        self.code_imm_refs: Set[int] = set()
        self.code_mem_data_refs: Set[int] = set()

        # Export lookup map: entry_va -> export_name.
        self.export_names: Dict[int, str] = {}
        for va, ename, _ in pe.exports:
            self.export_names.setdefault(va, ename)

    # ------------------------------------------------------------------
    # Fast address / data-blob predicates
    # ------------------------------------------------------------------

    def _is_exec(self, va: int) -> bool:
        if self._single_exec:
            return self._exec_start <= va < self._exec_end
        for s, e in self.exec_ranges:
            if s <= va < e:
                return True
        return False

    def _exec_end_for(self, va: int) -> int:
        if self._single_exec:
            return self._exec_end if self._exec_start <= va < self._exec_end else 0
        for s, e in self.exec_ranges:
            if s <= va < e:
                return e
        return 0

    def _is_valid_code_va(self, va: int) -> bool:
        if not self._is_exec(va):
            return False
        if self.data_blobs.contains(va):
            return False
        return True

    def _overlaps_reloc_start(self, va: int) -> bool:
        relocs = self.reloc_vas
        return (
            va in relocs
            or (va - 1) in relocs
            or (va - 2) in relocs
            or (va - 3) in relocs
        )

    def _record_blob(self, start: int, end: int, kind: str, **extra: Any) -> None:
        if end <= start:
            return
        self.data_blobs.add(start, end)
        # Invalidate any cached instructions that fell inside the newly discovered blob.
        cache = self.insn_cache
        if cache:
            for va in range(start, end):
                if va in cache:
                    del cache[va]
        key = (start, end)
        if key not in self._recorded_blobs:
            self._recorded_blobs.add(key)
            entry: Dict[str, Any] = {
                "start_va": start,
                "end_va": end,
                "size": end - start,
                "kind": kind,
            }
            entry.update(extra)
            self.skipped_blobs.append(entry)

    # ------------------------------------------------------------------
    # Cached chunked instruction decoder
    # ------------------------------------------------------------------

    def _get_insn(self, va: int) -> Optional[Insn]:
        cache = self.insn_cache
        ins = cache.get(va)
        if ins is not None:
            return ins
        bad = self.bad_vas
        if va in bad:
            return None
        sec_end = self._exec_end_for(va)
        if not sec_end or self.data_blobs.contains(va):
            bad.add(va)
            return None

        # Clamp chunk end to section end and next known data blob.
        next_blob = self.data_blobs.next_start_after(va)
        chunk_end = min(va + _DISASM_CHUNK_SIZE, sec_end, next_blob)
        if chunk_end <= va:
            bad.add(va)
            return None

        rva = va - self.tbase
        chunk = self.img_bytes[rva : chunk_end - self.tbase]
        if not chunk:
            bad.add(va)
            return None

        first_ins: Optional[Insn] = None

        for addr, size, raw_mnem, op_str in self.decoder.disasm_lite(chunk, va):
            if addr in cache:
                if first_ins is None and addr == va:
                    first_ins = cache[addr]
                break
            try:
                ops = _fast_parse_operands(op_str)
            except ValueError:
                bad.add(addr)
                break
            if raw_mnem in _FAST_CANONICAL_MNEMS:
                mnem = raw_mnem
                prefix = ""
            else:
                mnem, prefix = normalize_mnemonic(raw_mnem, ops)
            if mnem in _FORBIDDEN_MNEMS:
                bad.add(addr)
                break
            decoded = Insn(
                va=addr,
                size=size,
                raw_mnemonic=raw_mnem,
                mnemonic=mnem,
                prefix=prefix,
                operands=ops,
                op_str=op_str,
            )
            cache[addr] = decoded
            if first_ins is None:
                first_ins = decoded
            # Stop pre-decoding past unconditional terminators so we don't decode
            # trailing jump tables or 0xCC padding.
            if mnem == "jmp" or mnem in _BLOCK_TERMINATORS:
                break

        if first_ins is None or first_ins.va != va:
            bad.add(va)
            return None
        return first_ins

    def _decode_one_uncached(self, va: int) -> Optional[Insn]:
        """Decode a single instruction without mutating insn_cache."""
        cached = self.insn_cache.get(va)
        if cached is not None:
            return cached
        sec_end = self._exec_end_for(va)
        if not sec_end or self.data_blobs.contains(va):
            return None
        rva = va - self.tbase
        chunk = self.img_bytes[rva : min(rva + 15, sec_end - self.tbase)]
        if not chunk:
            return None
        for addr, size, raw_mnem, op_str in self.decoder.disasm_lite(chunk, va):
            try:
                ops = parse_operands(op_str)
            except ValueError:
                return None
            mnem, prefix = normalize_mnemonic(raw_mnem, ops)
            return Insn(
                va=addr,
                size=size,
                raw_mnemonic=raw_mnem,
                mnemonic=mnem,
                prefix=prefix,
                operands=ops,
                op_str=op_str,
            )
        return None

    # ------------------------------------------------------------------
    # Function registration & candidate validation
    # ------------------------------------------------------------------

    def _register_func(self, va: int, source: str) -> bool:
        """Register function entry VA; returns True if newly added."""
        if not self._is_valid_code_va(va):
            return False
        existing = self.known_funcs.get(va)
        if existing is not None:
            if _SOURCE_PRIORITY.get(source, 0) > _SOURCE_PRIORITY.get(existing, 0):
                self.known_funcs[va] = source
            return False
        ins = self._get_insn(va)
        if ins is None:
            return False
        self.known_funcs[va] = source
        return True

    def _looks_like_ascii_or_utf16_string(self, va: int) -> bool:
        rva = va - self.tbase
        raw = self.img_bytes[rva : rva + 32]
        if len(raw) < 4:
            return False
        # UTF-16LE printable string (at least 3 ASCII chars separated by 0x00)
        if (
            len(raw) >= 6
            and raw[1] == 0 and raw[3] == 0 and raw[5] == 0
            and 0x20 <= raw[0] <= 0x7E
            and 0x20 <= raw[2] <= 0x7E
            and 0x20 <= raw[4] <= 0x7E
        ):
            return True
        # NUL-terminated ASCII string (>= 4 printable chars followed by NUL)
        # or long printable ASCII run (>= 8 printable chars)
        printable = 0
        for b in raw:
            if (0x20 <= b <= 0x7E) or b in (0x09, 0x0A, 0x0D):
                printable += 1
                if printable >= 8:
                    return True
            elif b == 0:
                return printable >= 4
            else:
                return False
        return False

    def _has_strong_prologue(self, va: int) -> bool:
        """Check whether bytes at va match an unambiguous MSVC function prologue."""
        rva = va - self.tbase
        b = self.img_bytes[rva : rva + 13]
        if len(b) < 2:
            return False
        b0, b1 = b[0], b[1]
        # mov edi, edi; push ebp; mov ebp, esp  (MSVC /hotpatch)
        if len(b) >= 5 and b0 == 0x8B and b1 == 0xFF and b[2] == 0x55 and b[3] == 0x8B and b[4] == 0xEC:
            return True
        # push ebp; mov ebp, esp
        if len(b) >= 3 and b0 == 0x55 and b1 == 0x8B and b[2] == 0xEC:
            return True
        # MSVC SEH prologue: push imm8; push imm32; mov eax, fs:[0]
        if (
            len(b) >= 13
            and b0 == 0x6A
            and b[2] == 0x68
            and b[7:13] == b"\x64\xa1\x00\x00\x00\x00"
        ):
            return True
        # mov eax, fs:[0]
        if len(b) >= 6 and b[:6] == b"\x64\xa1\x00\x00\x00\x00":
            return True
        return False

    def _has_recognized_entry_bytes(self, va: int, prev_b: int) -> bool:
        """Check recognized MSVC function / thunk / leaf-function entry byte patterns."""
        rva = va - self.tbase
        b = self.img_bytes[rva : rva + 13]
        if not b:
            return False
        b0 = b[0]
        if len(b) >= 2:
            b1 = b[1]
            # 8B FF (mov edi, edi)
            if b0 == 0x8B and b1 == 0xFF:
                return True
            # 55 8B EC (push ebp; mov ebp, esp)
            if len(b) >= 3 and b0 == 0x55 and b1 == 0x8B and b[2] == 0xEC:
                return True
            # 83 EC imm8 / 81 EC imm32 (sub esp, ...)
            if b0 in (0x83, 0x81) and b1 == 0xEC:
                return True
            # FF 25 [iat/abs] (jmp dword ptr [imm32])
            if b0 == 0xFF and b1 == 0x25:
                return True
            # E9 rel32 (jmp thunk)
            if b0 == 0xE9 and len(b) >= 5:
                return True
            # B8 imm32; C3/C2 (return constant) or B8 imm32; E8 (__EH_prolog)
            if b0 == 0xB8 and len(b) >= 6 and b[5] in (0xC3, 0xC2, 0xE8, 0xE9):
                return True
            # 33 C0 / 31 C0 (xor eax, eax)
            if b0 in (0x33, 0x31) and b1 == 0xC0:
                return True
            # A1 [imm32] (mov eax, [imm32])
            if b0 == 0xA1 and len(b) >= 5 and (va + 1) in self.reloc_vas:
                return True
            # 6A imm8; 68 imm32 (SEH / push args)
            if b0 == 0x6A and len(b) >= 3 and b[2] == 0x68:
                return True
            # 64 A1 00 00 00 00
            if len(b) >= 6 and b[:6] == b"\x64\xa1\x00\x00\x00\x00":
                return True
            # 8B 44 24 / 8B 4C 24 / 8B 54 24 (mov reg, [esp+imm8])
            if len(b) >= 3 and b0 == 0x8B and b1 in (0x44, 0x4C, 0x54) and b[2] == 0x24:
                return True
            # 8B 01 / 8B 41 / 8B 49 / 8B 51 / 8B 81 (thiscall [ecx+...])
            if b0 == 0x8B and b1 in (0x01, 0x41, 0x49, 0x51, 0x81, 0x89, 0x91):
                return True
            # D9 / DD / F3 0F / 0F 0E (x87 / SSE / 3DNow! femms math functions)
            if b0 == 0x0F and b1 == 0x0E:
                return True
            if b0 in (0xD9, 0xDD) and b1 in (0x44, 0x01, 0x41, 0x05, 0xE8, 0xEE):
                return True
            if b0 == 0xF3 and b1 == 0x0F:
                return True
            # Register saves: push ebx/ecx/ebp/esi/edi followed by common prologue byte
            if b0 in (0x51, 0x53, 0x55, 0x56, 0x57) and b1 in (
                0x51, 0x52, 0x53, 0x55, 0x56, 0x57,
                0x8B, 0x83, 0x81, 0x8D, 0x33, 0x31, 0x6A, 0x68, 0xA1, 0xE8, 0xFF, 0xF3, 0x0F, 0xD9, 0xDD,
            ):
                return True
            # C2 imm16 (ret imm16): stdcall stack pop is always 4-byte aligned,
            # and must sit at a code-padded boundary to avoid matching data words.
            if b0 == 0xC2 and len(b) >= 4 and (b1 & 3) == 0 and b[2] == 0x00:
                if prev_b in (0xCC, 0x90, 0xC3) or b[3] in (0xCC, 0x90):
                    return True
        # Single-byte ret (C3): require surrounding code padding.
        if b0 == 0xC3 and (prev_b in (0xCC, 0x90) or (len(b) >= 2 and b[1] in (0xCC, 0x90))):
            return True
        return False

    def _is_valid_insn_semantic(self, ins: Insn, strict: bool) -> bool:
        """Check a single decoded instruction for invalid/garbage Win32 patterns."""
        mnem = ins.mnemonic
        if mnem in _FORBIDDEN_MNEMS:
            return False
        # 00 00 -> add byte ptr [eax], al (null padding / zero table)
        if mnem == "add" and ins.op_str == "byte ptr [eax], al":
            return False
        # Win32 stdcall/thiscall ret imm16 always pops a 4-byte-aligned amount.
        if mnem == "ret" and ins.operands:
            op0 = ins.operands[0]
            if op0.kind == "imm" and ((op0.imm & 3) != 0 or op0.imm > 0x1000):
                return False

        # Relocation alignment inside instruction: relocs cannot start at ins.va
        # or overlap instruction boundary.
        va = ins.va
        end = va + ins.size
        relocs = self.reloc_vas
        if (
            va in relocs
            or (va - 1) in relocs
            or (va - 2) in relocs
            or (va - 3) in relocs
        ):
            return False
        if end - va >= 2:
            r_start = end - 3
            if r_start <= va:
                r_start = va + 1
            for r in range(r_start, end):
                if r in relocs:
                    return False

        # Validate operands.
        tbase = self.tbase
        image_end = self.image_end
        for op in ins.operands:
            if op.kind == "reg":
                if op.reg_class == "seg":
                    return False
            elif op.kind == "mem":
                if op.seg:
                    if op.seg == "fs":
                        pass  # Win32 TEB / SEH
                    elif op.seg == "es" and is_string_op(mnem):
                        pass  # rep movs/stos/cmps/scas
                    else:
                        return False
                elif not op.base and not op.index:
                    addr = op.disp & 0xFFFFFFFF
                    # In Win32 user code, absolute [disp32] must be a mapped VA,
                    # a small NULL-page offset (intentional crash/null-struct offset), or
                    # KUSER_SHARED_DATA (0x7FFE0000).
                    null_limit = 0x1000 if strict else 0x4000
                    if not (
                        (tbase <= addr < image_end)
                        or addr < null_limit
                        or (0x7FFE0000 <= addr < 0x7FFF0000)
                    ):
                        return False
                    # In strict mode, any non-tiny absolute memory ref inside our
                    # image range in a relocated PE MUST have a relocation entry!
                    if strict and (tbase <= addr < image_end):
                        has_reloc = False
                        for r in range(va + 1, end - 3):
                            if r in relocs:
                                has_reloc = True
                                break
                        if not has_reloc:
                            return False
        return True

    def _is_valid_function_candidate(self, va: int, strict: bool = False) -> bool:
        """Dry-run validate a candidate function entry VA with zero false positives."""
        rej_set = self._rejected_strict if strict else self._rejected_loose
        if va in rej_set:
            return False
        if va in self.known_funcs or va in self.visited_insns or va in self.bad_vas:
            return False
        if not self._is_valid_code_va(va) or self._overlaps_reloc_start(va):
            rej_set.add(va)
            return False

        img_b = self.img_bytes
        tbase = self.tbase
        rva0 = va - tbase
        first_b = img_b[rva0]
        if first_b == 0xCC:
            rej_set.add(va)
            return False
        if first_b == 0x00 and rva0 + 1 < len(img_b) and img_b[rva0 + 1] == 0x00:
            rej_set.add(va)
            return False

        prev_b = img_b[rva0 - 1] if va > self._exec_start else 0xCC
        is_strong_pro = False
        if strict:
            if self._looks_like_ascii_or_utf16_string(va):
                rej_set.add(va)
                return False
            is_strong_pro = self._has_strong_prologue(va)
            if not is_strong_pro:
                has_ret_imm16 = (
                    rva0 >= 3
                    and img_b[rva0 - 3] == 0xC2
                    and img_b[rva0 - 1] == 0x00
                    and (img_b[rva0 - 2] & 3) == 0
                )
                has_code_pad = prev_b in (0xCC, 0x90, 0xC3) or has_ret_imm16
                if not has_code_pad and not self._has_recognized_entry_bytes(va, prev_b):
                    rej_set.add(va)
                    return False

        # Dry-run linear + short-branch decode up to 256 instructions (handles
        # long straight-line SIMD/table initializers before their first branch/ret).
        # Decoded instructions are buffered in dry_insns and committed to insn_cache
        # ONLY if validation succeeds (zero double-decoding on accepted functions,
        # zero cache pollution on rejected data).
        max_insns = 256 if (not strict or is_strong_pro) else 64
        dry_insns: Dict[int, Insn] = {}
        work: List[int] = [va]
        count = 0
        saw_cf = False
        saw_known = False
        saw_term = False
        insn_cache = self.insn_cache
        visited = self.visited_insns
        known = self.known_funcs
        iat_map = self.iat_map
        disasm_lite = self.decoder.disasm_lite

        while work and count < max_insns:
            cur = work.pop()
            if cur in dry_insns:
                continue
            if cur in visited:
                saw_known = True
                saw_cf = True
                continue
            if not self._is_valid_code_va(cur) or self._overlaps_reloc_start(cur):
                rej_set.add(va)
                return False

            sec_end = self._exec_end_for(cur)
            next_blob = self.data_blobs.next_start_after(cur)
            chunk_end = min(cur + _DRY_CHUNK_SIZE, sec_end, next_blob)
            if chunk_end <= cur:
                rej_set.add(va)
                return False
            chunk = img_b[cur - tbase : chunk_end - tbase]
            if not chunk:
                rej_set.add(va)
                return False

            decoded_any = False
            for addr, size, raw_mnem, op_str in disasm_lite(chunk, cur):
                decoded_any = True
                if addr in dry_insns:
                    break
                if addr in visited:
                    saw_known = True
                    saw_cf = True
                    break
                ins = insn_cache.get(addr)
                if ins is None:
                    try:
                        ops = _fast_parse_operands(op_str)
                    except ValueError:
                        rej_set.add(va)
                        return False
                    if raw_mnem in _FAST_CANONICAL_MNEMS:
                        mnem = raw_mnem
                        prefix = ""
                    else:
                        mnem, prefix = normalize_mnemonic(raw_mnem, ops)
                    ins = Insn(addr, size, raw_mnem, mnem, prefix, ops, op_str)
                else:
                    mnem = ins.mnemonic
                    ops = ins.operands

                if not self._is_valid_insn_semantic(ins, strict):
                    rej_set.add(va)
                    return False

                dry_insns[addr] = ins
                count += 1

                if mnem in _BLOCK_TERMINATORS:
                    if mnem == "int3" and count == 1:
                        rej_set.add(va)
                        return False
                    saw_cf = True
                    saw_term = True
                    break

                if mnem == "call":
                    saw_cf = True
                    if len(ops) == 1 and ops[0].kind == "imm":
                        tgt = ops[0].imm & 0xFFFFFFFF
                        if not self._is_valid_code_va(tgt) or self._overlaps_reloc_start(tgt):
                            rej_set.add(va)
                            return False
                        if tgt in known or tgt in visited:
                            saw_known = True
                    elif len(ops) == 1 and ops[0].kind == "mem":
                        op0 = ops[0]
                        if not op0.base and not op0.index and not op0.seg:
                            if (op0.disp & 0xFFFFFFFF) in iat_map:
                                saw_known = True
                    if not strict and saw_known:
                        work.clear()
                        break
                elif mnem == "jmp":
                    saw_cf = True
                    saw_term = True
                    if len(ops) == 1 and ops[0].kind == "imm":
                        tgt = ops[0].imm & 0xFFFFFFFF
                        if not self._is_valid_code_va(tgt) or self._overlaps_reloc_start(tgt):
                            rej_set.add(va)
                            return False
                        if tgt in known or tgt in visited:
                            saw_known = True
                        elif strict and len(work) < 3 and tgt not in dry_insns:
                            work.append(tgt)
                    break
                elif mnem in _COND_JCC:
                    saw_cf = True
                    if len(ops) == 1 and ops[0].kind == "imm":
                        tgt = ops[0].imm & 0xFFFFFFFF
                        if not self._is_valid_code_va(tgt) or self._overlaps_reloc_start(tgt):
                            rej_set.add(va)
                            return False
                        if tgt in visited or tgt in known:
                            saw_known = True
                        elif strict and len(work) < 2 and tgt not in dry_insns:
                            work.append(tgt)
                if count >= max_insns:
                    break

            if not decoded_any:
                rej_set.add(va)
                return False

            # If we hit the end of an 80-byte chunk without terminating or hitting
            # max_insns, continue linearly on the next chunk!
            if (
                not saw_term
                and count < max_insns
                and not work
                and not (not strict and saw_known)
            ):
                nxt_cur = addr + size
                if nxt_cur not in dry_insns and nxt_cur not in visited and nxt_cur < sec_end:
                    work.append(nxt_cur)

        if count == 0:
            rej_set.add(va)
            return False
        if not (saw_cf or saw_known or saw_term):
            # Long straight-line valid code sequence (e.g. unrolled SIMD static
            # initializer referenced by a data relocation) is valid if non-strict
            # and we decoded many semantically valid instructions cleanly.
            if strict or count < 48:
                rej_set.add(va)
                return False
        if strict:
            if count >= max_insns and not (saw_term or saw_known or is_strong_pro):
                # Soft rejection: do NOT permanently ban in rej_set since a later
                # round may discover its callees / targets.
                return False
            # Reject isolated 1-insn ret/ret N inside non-padded data blobs.
            if count == 1:
                only = dry_insns[va]
                if only.mnemonic == "ret":
                    nxt_rva = only.va + only.size - tbase
                    next_b = img_b[nxt_rva] if nxt_rva < len(img_b) else 0xCC
                    if prev_b not in (0xCC, 0x90, 0xC3) and next_b not in (0xCC, 0x90):
                        rej_set.add(va)
                        return False

        # Candidate passed! Commit dry-run decoded instructions into insn_cache.
        insn_cache.update(dry_insns)
        return True

    # ------------------------------------------------------------------
    # Switch jump table resolution
    # ------------------------------------------------------------------

    def _is_valid_jt_target(self, tgt: int, jmp_va: int) -> bool:
        if not self._is_valid_code_va(tgt):
            return False
        if self._overlaps_reloc_start(tgt):
            return False
        delta = tgt - jmp_va
        if delta < _JT_MIN_DELTA or delta > _JT_MAX_DELTA:
            return False
        ins = self._decode_one_uncached(tgt)
        if ins is None:
            return False
        if ins.mnemonic in _FORBIDDEN_MNEMS:
            return False
        if ins.mnemonic == "add" and ins.op_str == "byte ptr [eax], al":
            return False
        return True

    def _extract_jt_pattern(
        self, jmp_ins: Insn, hist: List[Insn]
    ) -> Optional[Tuple[int, str]]:
        """Identify (table_va, index_reg) for an indirect jump instruction."""
        if not jmp_ins.operands:
            return None
        op = jmp_ins.operands[0]

        # Track simple intra-block constant register assignments:
        #   mov reg, imm32 / lea reg, [imm32]
        reg_const: Dict[str, int] = {}
        reg_loaded_mem: Dict[str, Any] = {}  # reg -> (base, index, scale, disp)
        for ins in hist[:-1]:
            m = ins.mnemonic
            ops = ins.operands
            if m == "mov" and len(ops) == 2 and ops[0].kind == "reg" and ops[0].reg_class == "gpr32":
                dst = ops[0].reg
                src = ops[1]
                if src.kind == "imm":
                    val = src.imm & 0xFFFFFFFF
                    if self.tbase <= val < self.image_end:
                        reg_const[dst] = val
                    else:
                        reg_const.pop(dst, None)
                    reg_loaded_mem.pop(dst, None)
                elif src.kind == "mem" and src.scale == 4 and src.index:
                    reg_loaded_mem[dst] = src
                    reg_const.pop(dst, None)
                elif src.kind == "reg" and src.reg in reg_const:
                    reg_const[dst] = reg_const[src.reg]
                    reg_loaded_mem.pop(dst, None)
                else:
                    reg_const.pop(dst, None)
                    reg_loaded_mem.pop(dst, None)
            elif m == "lea" and len(ops) == 2 and ops[0].kind == "reg" and ops[0].reg_class == "gpr32":
                dst = ops[0].reg
                src = ops[1]
                if src.kind == "mem" and not src.base and not src.index:
                    val = src.disp & 0xFFFFFFFF
                    if self.tbase <= val < self.image_end:
                        reg_const[dst] = val
                    else:
                        reg_const.pop(dst, None)
                elif src.kind == "mem" and src.scale == 4 and src.index:
                    reg_loaded_mem[dst] = src
                    reg_const.pop(dst, None)
                else:
                    reg_const.pop(dst, None)
                    reg_loaded_mem.pop(dst, None)
            elif ops and ops[0].kind == "reg" and ops[0].reg_class == "gpr32":
                if m not in ("cmp", "test"):
                    dst = ops[0].reg
                    reg_const.pop(dst, None)
                    reg_loaded_mem.pop(dst, None)

        # Pattern A: jmp dword ptr [idx*4 + disp]
        if op.kind == "mem" and op.scale == 4 and op.index and not op.base and op.disp:
            table_va = op.disp & 0xFFFFFFFF
            if self.tbase <= table_va < self.image_end:
                return table_va, op.index

        # Pattern B1: jmp dword ptr [base_reg + idx*4 (+ disp)] where base_reg is const VA
        if op.kind == "mem" and op.scale == 4 and op.index and op.base:
            base_va = reg_const.get(op.base)
            if base_va is not None:
                table_va = (base_va + op.disp) & 0xFFFFFFFF
                if self.tbase <= table_va < self.image_end:
                    return table_va, op.index

        # Pattern B2: mov r2, [table_va + idx*4] (or [base_reg + idx*4]); jmp r2
        if op.kind == "reg" and op.reg in reg_loaded_mem:
            mem = reg_loaded_mem[op.reg]
            if not mem.base and mem.disp:
                table_va = mem.disp & 0xFFFFFFFF
                if self.tbase <= table_va < self.image_end:
                    return table_va, mem.index
            elif mem.base and mem.base in reg_const:
                table_va = (reg_const[mem.base] + mem.disp) & 0xFFFFFFFF
                if self.tbase <= table_va < self.image_end:
                    return table_va, mem.index

        # Pattern B3: lea r2, [idx*4 + disp]; jmp dword ptr [r2]
        if op.kind == "mem" and op.base and not op.index and op.base in reg_loaded_mem:
            mem = reg_loaded_mem[op.base]
            if not mem.base and mem.disp:
                table_va = (mem.disp + op.disp) & 0xFFFFFFFF
                if self.tbase <= table_va < self.image_end:
                    return table_va, mem.index

        return None

    def _find_jt_upper_bound(
        self, idx_reg: str, hist: List[Insn]
    ) -> Tuple[int, Optional[Tuple[int, int]]]:
        """Scan backwards for cmp/and bounds and two-level byte-index tables.

        Returns (upper_bound, optional_byte_table_blob(start, end)).
        """
        target_reg = idx_reg
        byte_table_va: Optional[int] = None
        byte_table_blob: Optional[Tuple[int, int]] = None

        # Scan backwards (excluding the jmp itself) up to 12 instructions.
        scan = hist[:-1][-12:]
        bound: Optional[int] = None

        i = len(scan) - 1
        while i >= 0:
            ins = scan[i]
            m = ins.mnemonic
            ops = ins.operands

            # Two-level byte index table:
            #   movzx idx_reg, byte ptr [orig_reg + byte_tbl_va]
            if (
                byte_table_va is None
                and m == "movzx"
                and len(ops) == 2
                and ops[0].kind == "reg"
                and ops[0].reg == target_reg
                and ops[1].kind == "mem"
                and ops[1].size == 1
                and ops[1].disp
            ):
                mem = ops[1]
                orig_reg = mem.base or mem.index
                cand_bt = mem.disp & 0xFFFFFFFF
                if orig_reg and (self.tbase <= cand_bt < self.image_end):
                    byte_table_va = cand_bt
                    target_reg = orig_reg
                    i -= 1
                    continue

            # Bitmask bound: and reg, MASK (e.g. and edx, 3 -> 4 entries)
            if (
                m == "and"
                and len(ops) == 2
                and ops[0].kind == "reg"
                and ops[0].reg == target_reg
                and ops[1].kind == "imm"
            ):
                mask = ops[1].imm & 0xFFFFFFFF
                if 0 < mask < _MAX_JT_ENTRIES and ((mask + 1) & mask) == 0:
                    bound = mask + 1
                    break

            # Comparison bound: cmp reg, MAX
            if (
                m == "cmp"
                and len(ops) == 2
                and ops[0].kind == "reg"
                and ops[0].reg == target_reg
                and ops[1].kind == "imm"
            ):
                imm_val = ops[1].imm & 0xFFFFFFFF
                if 0 < imm_val <= 1024:
                    # Check following conditional branch for inclusive vs exclusive.
                    jcc_m = ""
                    if i + 1 < len(scan) and scan[i + 1].mnemonic in _COND_JCC:
                        jcc_m = scan[i + 1].mnemonic
                    if jcc_m in _UPPER_BOUND_EXCLUSIVE_JCC:
                        bound = imm_val
                    else:
                        bound = imm_val + 1
                    break

            i -= 1

        if byte_table_va is not None and bound is not None and 0 < bound <= 1024:
            bt_bytes = self.pe.read_bytes(byte_table_va, bound)
            if bt_bytes:
                max_idx = max(bt_bytes)
                if max_idx < _MAX_JT_ENTRIES:
                    byte_table_blob = (byte_table_va, byte_table_va + len(bt_bytes))
                    return min(max_idx + 1, _MAX_JT_ENTRIES), byte_table_blob

        if bound is not None:
            return min(bound, _MAX_JT_ENTRIES), byte_table_blob
        return _MAX_JT_ENTRIES, byte_table_blob

    def _resolve_jump_table(
        self, jmp_ins: Insn, hist: List[Insn]
    ) -> Optional[Tuple[int, List[int]]]:
        """Attempt to resolve a switch jump table for an indirect jmp."""
        pat = self._extract_jt_pattern(jmp_ins, hist)
        if pat is None:
            return None
        table_va, idx_reg = pat

        # Reuse if another jmp already resolved this exact table_va.
        existing = self.jump_tables.get(table_va)
        if existing is not None:
            self.jmp_to_table[jmp_ins.va] = table_va
            return table_va, existing

        upper_bound, byte_tbl_blob = self._find_jt_upper_bound(idx_reg, hist)
        relocs = self.reloc_vas
        rmap = self.reloc_map
        jmp_va = jmp_ins.va

        entries: List[int] = []
        blob_start = table_va
        blob_end = table_va

        if table_va in relocs:
            # Standard 0-based jump table.
            for idx in range(upper_bound):
                slot_va = table_va + idx * 4
                if slot_va not in relocs:
                    break
                if idx > 0 and (
                    slot_va in self.jump_tables
                    or slot_va in self.known_funcs
                    or slot_va in self.visited_insns
                ):
                    break
                tgt = rmap[slot_va]
                if not self._is_valid_jt_target(tgt, jmp_va):
                    break
                entries.append(tgt)
            blob_start = table_va
            blob_end = table_va + len(entries) * 4
        elif (table_va + 4) in relocs:
            # 1-based shifted jump table (e.g. MSVC CRT memcpy unaligned switch).
            limit = min(upper_bound, 64)
            for idx in range(1, limit):
                slot_va = table_va + idx * 4
                if slot_va not in relocs:
                    break
                if (
                    slot_va in self.jump_tables
                    or slot_va in self.known_funcs
                    or slot_va in self.visited_insns
                ):
                    break
                tgt = rmap[slot_va]
                if not self._is_valid_jt_target(tgt, jmp_va):
                    break
                entries.append(tgt)
            if len(entries) < 2:
                return None
            blob_start = table_va + 4
            blob_end = table_va + (1 + len(entries)) * 4
        elif (table_va - 4) in relocs:
            # Negative-indexed jump table (e.g. MSVC CRT memcpy/memmove trailing-bytes).
            limit = min(upper_bound, 32)
            for k in range(1, limit + 1):
                slot_va = table_va - k * 4
                if slot_va not in relocs:
                    break
                if (
                    slot_va in self.jump_tables
                    or slot_va in self.known_funcs
                    or slot_va in self.visited_insns
                ):
                    break
                tgt = rmap[slot_va]
                if not self._is_valid_jt_target(tgt, jmp_va):
                    break
                entries.append(tgt)
            if len(entries) < 2:
                return None
            entries.reverse()
            blob_start = table_va - len(entries) * 4
            blob_end = table_va
        else:
            return None

        if not entries:
            return None

        # Deduplicate targets while preserving case order.
        unique_targets: List[int] = []
        seen_t: Set[int] = set()
        for t in entries:
            if t not in seen_t:
                seen_t.add(t)
                unique_targets.append(t)

        self.jump_tables[table_va] = unique_targets
        self.jmp_to_table[jmp_va] = table_va
        for s_va in range(blob_start, blob_end, 4):
            self.jt_slot_vas.add(s_va)
        self._record_blob(
            blob_start, blob_end, "jump_table", jmp_va=jmp_va, entry_count=len(entries)
        )
        if byte_tbl_blob is not None:
            bt_s, bt_e = byte_tbl_blob
            # Only record if inside an executable section and not overlapping visited code.
            if self._is_exec(bt_s) and bt_s not in self.visited_insns:
                self._record_blob(bt_s, bt_e, "switch_byte_table", jmp_va=jmp_va)

        return table_va, unique_targets

    # ------------------------------------------------------------------
    # Code-reference harvesting (vtables & data vs imm refs)
    # ------------------------------------------------------------------

    def _scan_vtable_at(self, vtable_va: int) -> None:
        """Scan consecutive relocated exec pointers starting at vtable_va."""
        if vtable_va in self.vtable_roots_seen:
            return
        self.vtable_roots_seen.add(vtable_va)

        relocs = self.reloc_vas
        if vtable_va not in relocs or vtable_va in self.jt_slot_vas:
            return
        rmap = self.reloc_map
        first_tgt = rmap[vtable_va]
        if not self._is_valid_code_va(first_tgt) or self._overlaps_reloc_start(first_tgt):
            return

        # Make sure vtable_va is not a jump table or visited code.
        if vtable_va in self.jump_tables or vtable_va in self.visited_insns:
            return

        in_exec = self._is_exec(vtable_va)
        src_tag = "reloc_exec" if in_exec else "reloc_data"
        check_strings = in_exec or not self.has_separate_rdata

        slots: List[int] = []
        cur = vtable_va
        while len(slots) < 256:
            if cur not in relocs or cur in self.jt_slot_vas or cur in self.jump_tables:
                break
            tgt = rmap[cur]
            if not self._is_valid_code_va(tgt) or self._overlaps_reloc_start(tgt):
                break
            # Quick single-insn check so a string pointer array doesn't look like a vtable.
            if check_strings:
                if self._looks_like_ascii_or_utf16_string(tgt):
                    break
                ins = self._decode_one_uncached(tgt)
                if ins is None or ins.mnemonic in _FORBIDDEN_MNEMS:
                    break
                if ins.mnemonic == "add" and ins.op_str == "byte ptr [eax], al":
                    break
            slots.append(tgt)
            cur += 4

        if not slots:
            return

        if in_exec:
            self._record_blob(
                vtable_va, vtable_va + len(slots) * 4, "vtable", method_count=len(slots)
            )

        for tgt in slots:
            if tgt not in self.discovered_vtable_funcs:
                self.discovered_vtable_funcs[tgt] = src_tag

    def _harvest_insn_relocs(self, ins: Insn) -> None:
        """Inspect relocated operands in a confirmed instruction for vtables / data refs."""
        va = ins.va
        end = va + ins.size
        relocs = self.reloc_vas
        # Fast check: most instructions have no reloc; scan only when instruction
        # is >= 5 bytes (minimum size for an instruction with a 32-bit reloc).
        if end - va < 5:
            return

        found_ref: Optional[int] = None
        for r in range(va + 1, end - 3):
            if r in relocs:
                found_ref = self.reloc_map[r]
                break
        if found_ref is None:
            return

        # Classify whether this instruction used found_ref as an immediate or memory disp.
        is_imm = False
        is_mem = False
        for op in ins.operands:
            if op.kind == "imm" and (op.imm & 0xFFFFFFFF) == found_ref:
                is_imm = True
            elif op.kind == "mem" and (op.disp & 0xFFFFFFFF) == found_ref:
                if ins.mnemonic == "lea":
                    is_imm = True
                else:
                    is_mem = True

        if is_imm:
            self.code_imm_refs.add(found_ref)
            # Check if this immediate points to a C++ vtable (e.g. mov [esi], vtable_va).
            if found_ref in relocs:
                self._scan_vtable_at(found_ref)
        elif is_mem:
            if ins.mnemonic not in ("call", "jmp"):
                self.code_mem_data_refs.add(found_ref)

    # ------------------------------------------------------------------
    # Iterative recursive-descent exploration (Passes 1-3)
    # ------------------------------------------------------------------

    def _explore_functions(self, new_entries: List[int]) -> None:
        """Iteratively trace blocks, direct calls, and switch jump tables."""
        explored = self.explored_blocks
        visited = self.visited_insns
        insn_cache = self.insn_cache
        get_insn = self._get_insn
        iat_map = self.iat_map
        reloc_vas = self.reloc_vas

        # Worklist items: (block_start_va, predecessor_tail_insns)
        work: List[Tuple[int, List[Insn]]] = []
        for va in new_entries:
            if va not in explored:
                explored.add(va)
                work.append((va, []))

        while work:
            va, pred_hist = work.pop()
            hist: List[Insn] = list(pred_hist[-6:]) if pred_hist else []

            while va not in visited:
                ins = insn_cache.get(va)
                if ins is None:
                    ins = get_insn(va)
                    if ins is None:
                        break
                mnem = ins.mnemonic

                visited.add(va)
                hist.append(ins)
                if len(hist) > 16:
                    hist.pop(0)

                if ins.size >= 5:
                    self._harvest_insn_relocs(ins)

                if mnem in _BLOCK_TERMINATORS:
                    break

                if mnem == "call":
                    ops = ins.operands
                    if len(ops) == 1 and ops[0].kind == "imm":
                        tgt = ops[0].imm & 0xFFFFFFFF
                        if (
                            tgt not in reloc_vas
                            and (tgt - 1) not in reloc_vas
                            and (tgt - 2) not in reloc_vas
                            and (tgt - 3) not in reloc_vas
                            and self._is_valid_code_va(tgt)
                        ):
                            self._register_func(tgt, "call")
                            if tgt not in explored:
                                explored.add(tgt)
                                work.append((tgt, []))
                    va = ins.va + ins.size
                    continue

                if mnem == "jmp":
                    ops = ins.operands
                    if len(ops) == 1 and ops[0].kind == "imm":
                        tgt = ops[0].imm & 0xFFFFFFFF
                        if (
                            tgt not in explored
                            and tgt not in reloc_vas
                            and (tgt - 1) not in reloc_vas
                            and (tgt - 2) not in reloc_vas
                            and (tgt - 3) not in reloc_vas
                            and self._is_valid_code_va(tgt)
                        ):
                            explored.add(tgt)
                            work.append((tgt, hist[-6:]))
                    else:
                        # Skip direct IAT thunks (jmp dword ptr [iat_slot]).
                        is_iat = (
                            len(ops) == 1
                            and ops[0].kind == "mem"
                            and not ops[0].base
                            and not ops[0].index
                            and (ops[0].disp & 0xFFFFFFFF) in iat_map
                        )
                        if not is_iat:
                            resolved = self._resolve_jump_table(ins, hist)
                            if resolved is not None:
                                _, targets = resolved
                                for tgt in targets:
                                    if tgt not in explored:
                                        explored.add(tgt)
                                        work.append((tgt, []))
                    break

                if mnem in _COND_JCC:
                    ops = ins.operands
                    ft = ins.va + ins.size
                    if ft not in explored and (ft in insn_cache or self._is_valid_code_va(ft)):
                        explored.add(ft)
                        work.append((ft, hist[-6:]))
                    if len(ops) == 1 and ops[0].kind == "imm":
                        tgt = ops[0].imm & 0xFFFFFFFF
                        if (
                            tgt not in explored
                            and tgt not in reloc_vas
                            and (tgt - 1) not in reloc_vas
                            and (tgt - 2) not in reloc_vas
                            and (tgt - 3) not in reloc_vas
                            and self._is_valid_code_va(tgt)
                        ):
                            explored.add(tgt)
                            work.append((tgt, hist[-6:]))
                    break

                va = ins.va + ins.size

    # ------------------------------------------------------------------
    # Pass 1: High-confidence seeds
    # ------------------------------------------------------------------

    def _run_pass1(self) -> None:
        seeds: List[int] = []

        if self.pe.entry_va and self._register_func(self.pe.entry_va, "entry"):
            seeds.append(self.pe.entry_va)

        for va, _, _ in self.pe.exports:
            if self._register_func(va, "export"):
                seeds.append(va)

        for va in self.pe.tls_callbacks:
            if self._register_func(va, "tls"):
                seeds.append(va)

        for va in self.pe.seh_handlers:
            if self._register_func(va, "seh"):
                seeds.append(va)

        self._explore_functions(seeds)

    # ------------------------------------------------------------------
    # Pass 2: Validated relocation function pointers & vtables
    # ------------------------------------------------------------------

    def _accept_candidates(
        self, candidates: List[int], source: str, strict: bool
    ) -> List[int]:
        """Validate and explore a batch of candidate function VAs.

        Strong-prologue candidates are explored first so any switch jump tables
        inside them are resolved before non-prologue candidates are inspected.
        """
        strong: List[int] = []
        other: List[int] = []
        for va in candidates:
            if va in self.known_funcs or va in self.visited_insns:
                continue
            if self._has_strong_prologue(va):
                strong.append(va)
            else:
                other.append(va)

        accepted: List[int] = []
        for batch in (strong, other):
            batch_new: List[int] = []
            for va in batch:
                if va in self.known_funcs or va in self.visited_insns:
                    continue
                if self._is_valid_function_candidate(va, strict=strict):
                    if self._register_func(va, source):
                        batch_new.append(va)
            if batch_new:
                self._explore_functions(batch_new)
                accepted.extend(batch_new)
        return accepted

    def _run_pass2(self) -> None:
        reloc_ptrs = self.pe.scan_reloc_pointer_tables()
        from_data = sorted(reloc_ptrs["from_data"])
        from_exec_tables = sorted(reloc_ptrs["from_exec_tables"])
        from_exec_imm = sorted(reloc_ptrs["from_exec_imm"])

        # Precompute non-jump-table exec-table targets lazily per round.
        # On split-.rdata binaries (LEGOBatman3.exe), from_data is very high
        # confidence; on merged-.text DLLs, be strict across all exec-section ptrs.
        strict_data = not self.has_separate_rdata

        # Iterate to fixed point (typically 2-3 rounds).
        for _ in range(8):
            round_new = 0

            # 2a. Vtable methods directly discovered from code references.
            if self.discovered_vtable_funcs:
                vt_data = sorted(
                    va for va, src in self.discovered_vtable_funcs.items()
                    if src == "reloc_data" and va not in self.known_funcs and va not in self.visited_insns
                )
                vt_exec = sorted(
                    va for va, src in self.discovered_vtable_funcs.items()
                    if src == "reloc_exec" and va not in self.known_funcs and va not in self.visited_insns
                )
                if vt_data:
                    round_new += len(self._accept_candidates(vt_data, "reloc_data", strict=strict_data))
                if vt_exec:
                    round_new += len(self._accept_candidates(vt_exec, "reloc_exec", strict=True))

            # 2b. Pointers from non-exec sections (.rdata / .data).
            pending_data = [
                va for va in from_data
                if va not in self.known_funcs and va not in self.visited_insns
            ]
            if pending_data:
                round_new += len(self._accept_candidates(pending_data, "reloc_data", strict=strict_data))

            # 2c. Pointers from consecutive 4-byte tables inside .text (vtables in
            # merged-.text DLLs, minus already-identified jump table slots).
            pending_exec_tbl = [
                va for va in from_exec_tables
                if va not in self.known_funcs
                and va not in self.visited_insns
                and not self.data_blobs.contains(va)
            ]
            if pending_exec_tbl:
                round_new += len(self._accept_candidates(pending_exec_tbl, "reloc_exec", strict=True))

            # 2d. Immediate pointers inside .text (callbacks, ctor/dtor pointers,
            # CPU dispatch tables). Exclude addresses referenced ONLY as memory
            # table bases ([reg + table]).
            data_only = self.code_mem_data_refs - self.code_imm_refs
            pending_exec_imm = [
                va for va in from_exec_imm
                if va not in self.known_funcs
                and va not in self.visited_insns
                and va not in data_only
                and not self.data_blobs.contains(va)
            ]
            if pending_exec_imm:
                if not strict_data:
                    imm_confirmed = [va for va in pending_exec_imm if va in self.code_imm_refs]
                    imm_other = [va for va in pending_exec_imm if va not in self.code_imm_refs]
                    if imm_confirmed:
                        round_new += len(self._accept_candidates(imm_confirmed, "reloc_exec", strict=False))
                    if imm_other:
                        round_new += len(self._accept_candidates(imm_other, "reloc_exec", strict=True))
                else:
                    round_new += len(self._accept_candidates(pending_exec_imm, "reloc_exec", strict=True))

            if round_new == 0:
                break

        # 2e. Promote relocated function pointers that were already visited via a
        # tail-jmp from another function (e.g. a destructor/thunk sitting in both
        # a vtable or `push <fn>` immediate and a tail-jmp target) into standalone
        # registered function entries so indirect calls (`vm_icall`) resolve them.
        jt_targets: Set[int] = set()
        for tgts in self.jump_tables.values():
            jt_targets.update(tgts)
        data_only_final = self.code_mem_data_refs - self.code_imm_refs
        sec_starts = [s.va for s in self.pe.exec_sections]
        first_sec_start = sec_starts[0] if sec_starts else self._exec_start
        if not strict_data:
            for va in from_data:
                if (
                    va in self.visited_insns
                    and va not in self.known_funcs
                    and va not in jt_targets
                    and self._is_padded_boundary(va, first_sec_start)
                ):
                    self._register_func(va, "reloc_data")
        for va in from_exec_imm:
            if (
                va in self.visited_insns
                and va not in self.known_funcs
                and va not in jt_targets
                and va not in data_only_final
                and va in self.code_imm_refs
                and self._is_padded_boundary(va, first_sec_start)
            ):
                self._register_func(va, "reloc_exec")

    # ------------------------------------------------------------------
    # Pass 3: Prologue gap scanner
    # ------------------------------------------------------------------

    def _is_padded_boundary(self, va: int, sec_start: int) -> bool:
        if va == sec_start:
            return True
        rva = va - self.tbase
        prev_b = self.img_bytes[rva - 1]
        if prev_b in (0xCC, 0x90):
            return True
        if prev_b == 0xC3 and (va & 0xF) == 0:
            return True
        if (
            rva >= 3
            and self.img_bytes[rva - 3] == 0xC2
            and self.img_bytes[rva - 1] == 0x00
            and (self.img_bytes[rva - 2] & 3) == 0
        ):
            return True
        if (
            rva >= 2
            and self.img_bytes[rva - 2] == 0xFF
            and (self.img_bytes[rva - 1] & 0xF8) == 0xE0
            and (va & 0xF) == 0
        ):
            return True
        return False

    def _run_pass3(self) -> None:
        if not self.scan_prologues:
            return

        candidates: Set[int] = set()
        img_b = self.img_bytes
        tbase = self.tbase
        relocs = self.reloc_vas

        for sec in self.pe.exec_sections:
            sec_start = sec.va
            rva_start = sec_start - tbase
            rva_end = sec.end_va - tbase
            sec_bytes = img_b[rva_start:rva_end]

            # Pattern 1: 8B FF 55 8B EC (hotpatch prologue)
            pos = 0
            while True:
                idx = sec_bytes.find(b"\x8b\xff\x55\x8b\xec", pos)
                if idx < 0:
                    break
                va = sec_start + idx
                if (
                    va not in self.visited_insns
                    and va not in self.known_funcs
                    and self._is_padded_boundary(va, sec_start)
                ):
                    candidates.add(va)
                pos = idx + 5

            # Pattern 2: 55 8B EC (standard frame prologue)
            pos = 0
            while True:
                idx = sec_bytes.find(b"\x55\x8b\xec", pos)
                if idx < 0:
                    break
                va = sec_start + idx
                # Skip if part of 8B FF 55 8B EC
                if idx >= 2 and sec_bytes[idx - 2] == 0x8B and sec_bytes[idx - 1] == 0xFF:
                    pos = idx + 3
                    continue
                if (
                    va not in self.visited_insns
                    and va not in self.known_funcs
                    and self._is_padded_boundary(va, sec_start)
                ):
                    candidates.add(va)
                pos = idx + 3

            # Pattern 3: 6A ?? 68 ?? ?? ?? ?? 64 A1 00 00 00 00 (MSVC SEH prologue)
            pos = 0
            while True:
                idx = sec_bytes.find(b"\x64\xa1\x00\x00\x00\x00", pos)
                if idx < 0:
                    break
                if idx >= 7 and sec_bytes[idx - 7] == 0x6A and sec_bytes[idx - 5] == 0x68:
                    va = sec_start + idx - 7
                    if (
                        (va + 3) in relocs
                        and va not in self.visited_insns
                        and va not in self.known_funcs
                        and self._is_padded_boundary(va, sec_start)
                    ):
                        candidates.add(va)
                pos = idx + 6

        if candidates:
            found = self._accept_candidates(sorted(candidates), "prologue", strict=True)
            # If prologue functions exposed new vtables, pick them up cleanly.
            if found and self.discovered_vtable_funcs:
                vt_new = sorted(
                    va for va in self.discovered_vtable_funcs
                    if va not in self.known_funcs and va not in self.visited_insns
                )
                if vt_new:
                    self._accept_candidates(vt_new, "reloc_exec", strict=True)

    # ------------------------------------------------------------------
    # Pass 4: Final clean per-function basic block construction
    # ------------------------------------------------------------------

    def _build_function_cfg(self, entry_va: int, source: str) -> Optional[FunctionCFG]:
        known = self.known_funcs
        insn_cache = self.insn_cache
        get_insn = self._get_insn
        jmp_to_table = self.jmp_to_table
        jump_tables = self.jump_tables
        reloc_vas = self.reloc_vas
        leaders: Set[int] = {entry_va}
        work: List[int] = [entry_va]

        seen_insns: Dict[int, Insn] = {}
        succ_map: Dict[int, List[int]] = {}
        tail_call_map: Dict[int, List[int]] = {}
        jt_map: Dict[int, Dict[str, Any]] = {}

        # Phase 4.1: Trace reachable instructions and collect exact block leaders.
        # Keep the first block's instruction list directly to fast-path 1-block functions.
        first_block_insns: List[Insn] = []
        is_first_trace = True

        while work:
            va = work.pop()
            if va in seen_insns:
                continue

            while True:
                if va != entry_va and va in known:
                    break
                if va in seen_insns:
                    leaders.add(va)
                    break
                ins = insn_cache.get(va)
                if ins is None:
                    ins = get_insn(va)
                    if ins is None:
                        break

                seen_insns[va] = ins
                if is_first_trace:
                    first_block_insns.append(ins)
                m = ins.mnemonic
                nxt = va + ins.size

                if m in _BLOCK_TERMINATORS:
                    succ_map[va] = []
                    break

                if m == "jmp":
                    ops = ins.operands
                    if len(ops) == 1 and ops[0].kind == "imm":
                        tgt = ops[0].imm & 0xFFFFFFFF
                        if tgt in known and tgt != entry_va:
                            tail_call_map[va] = [tgt]
                            succ_map[va] = []
                        elif tgt in insn_cache or (
                            tgt not in reloc_vas
                            and (tgt - 1) not in reloc_vas
                            and (tgt - 2) not in reloc_vas
                            and (tgt - 3) not in reloc_vas
                            and self._is_valid_code_va(tgt)
                        ):
                            succ_map[va] = [tgt]
                            leaders.add(tgt)
                            if tgt not in seen_insns:
                                work.append(tgt)
                        else:
                            succ_map[va] = []
                    elif va in jmp_to_table:
                        tva = jmp_to_table[va]
                        raw_targets = jump_tables[tva]
                        succs: List[int] = []
                        tcs: List[int] = []
                        valid_targets: List[int] = []
                        for t in raw_targets:
                            if t in known and t != entry_va:
                                if t not in tcs:
                                    tcs.append(t)
                                valid_targets.append(t)
                            elif t in insn_cache or (
                                not self._overlaps_reloc_start(t) and self._is_valid_code_va(t)
                            ):
                                if t not in succs:
                                    succs.append(t)
                                valid_targets.append(t)
                                leaders.add(t)
                                if t not in seen_insns:
                                    work.append(t)
                        jt_map[va] = {"table_va": tva, "targets": valid_targets}
                        succ_map[va] = succs
                        if tcs:
                            tail_call_map[va] = tcs
                    else:
                        succ_map[va] = []
                    break

                if m in _COND_JCC:
                    ops = ins.operands
                    succs = []
                    tcs = []

                    if nxt != entry_va and nxt in known:
                        tcs.append(nxt)
                    elif nxt in insn_cache or self._is_valid_code_va(nxt):
                        succs.append(nxt)
                        leaders.add(nxt)
                        if nxt not in seen_insns:
                            work.append(nxt)

                    if len(ops) == 1 and ops[0].kind == "imm":
                        tgt = ops[0].imm & 0xFFFFFFFF
                        if tgt in known and tgt != entry_va:
                            if tgt not in tcs:
                                tcs.append(tgt)
                        elif tgt in insn_cache or (
                            tgt not in reloc_vas
                            and (tgt - 1) not in reloc_vas
                            and (tgt - 2) not in reloc_vas
                            and (tgt - 3) not in reloc_vas
                            and self._is_valid_code_va(tgt)
                        ):
                            if tgt not in succs:
                                succs.append(tgt)
                            leaders.add(tgt)
                            if tgt not in seen_insns:
                                work.append(tgt)

                    succ_map[va] = succs
                    if tcs:
                        tail_call_map[va] = tcs
                    break

                if nxt != entry_va and nxt in known:
                    tail_call_map[va] = [nxt]
                    succ_map[va] = []
                    break
                va = nxt

            is_first_trace = False

        if entry_va not in seen_insns:
            return None

        # Fast path for single-block functions (~50% of all functions).
        if len(leaders) == 1:
            last_ins = first_block_insns[-1]
            last_va = last_ins.va
            b_succs = [s for s in succ_map.get(last_va, ()) if s == entry_va]
            b_tcs = tail_call_map.get(last_va, [])
            b_jt = jt_map.get(last_va)
            if b_jt is not None:
                tc_set = set(b_tcs)
                b_jt = {
                    "table_va": b_jt["table_va"],
                    "targets": [
                        t for t in b_jt["targets"] if t == entry_va or t in tc_set
                    ],
                }
            exp_name = self.export_names.get(entry_va, "")
            return FunctionCFG(
                entry_va=entry_va,
                name=f"sub_{entry_va:08X}",
                blocks={
                    entry_va: BasicBlock(
                        start_va=entry_va,
                        end_va=last_va + last_ins.size,
                        insns=first_block_insns,
                        succs=b_succs,
                        jump_table=b_jt,
                        tail_calls=b_tcs,
                    )
                },
                source=source,
                is_export=bool(exp_name),
                export_name=exp_name,
            )

        # Phase 4.2: Construct sorted, properly split BasicBlocks.
        valid_leaders = {l for l in leaders if l in seen_insns}
        blocks: Dict[int, BasicBlock] = {}

        for bstart in sorted(valid_leaders):
            binsns: List[Insn] = []
            b_succs = []
            b_tcs = []
            b_jt = None

            cur = bstart
            while True:
                ins = seen_insns.get(cur)
                if ins is None:
                    break
                binsns.append(ins)

                if cur in succ_map or cur in tail_call_map or cur in jt_map:
                    b_succs = [s for s in succ_map.get(cur, []) if s in valid_leaders]
                    b_tcs = list(tail_call_map.get(cur, []))
                    b_jt = jt_map.get(cur)
                    if b_jt is not None:
                        # Filter targets to those that actually exist as blocks or tail calls.
                        tc_set = set(b_tcs)
                        b_jt = {
                            "table_va": b_jt["table_va"],
                            "targets": [
                                t for t in b_jt["targets"]
                                if t in valid_leaders or t in tc_set
                            ],
                        }
                    break

                nxt = cur + ins.size
                if nxt in valid_leaders:
                    b_succs = [nxt]
                    break
                if nxt != entry_va and nxt in known:
                    b_tcs = [nxt]
                    break
                if nxt not in seen_insns:
                    break
                cur = nxt

            if binsns:
                last_i = binsns[-1]
                blocks[bstart] = BasicBlock(
                    start_va=bstart,
                    end_va=last_i.va + last_i.size,
                    insns=binsns,
                    succs=b_succs,
                    jump_table=b_jt,
                    tail_calls=b_tcs,
                )

        if not blocks:
            return None

        exp_name = self.export_names.get(entry_va, "")
        return FunctionCFG(
            entry_va=entry_va,
            name=f"sub_{entry_va:08X}",
            blocks=blocks,
            source=source,
            is_export=bool(exp_name),
            export_name=exp_name,
        )

    def _run_pass4(self) -> Dict[int, FunctionCFG]:
        # Remove any function whose entry instruction somehow became invalid/forbidden
        # BEFORE constructing blocks so every tail_call target is guaranteed present.
        valid_entries: Dict[int, str] = {}
        insn_cache = self.insn_cache
        for va, src in self.known_funcs.items():
            ins = insn_cache.get(va)
            if ins is None:
                if not self._is_valid_code_va(va):
                    continue
                ins = self._get_insn(va)
                if ins is None or ins.mnemonic in _FORBIDDEN_MNEMS:
                    continue
            valid_entries[va] = src
        self.known_funcs = valid_entries

        functions: Dict[int, FunctionCFG] = {}
        for entry_va in sorted(self.known_funcs):
            fcfg = self._build_function_cfg(entry_va, self.known_funcs[entry_va])
            if fcfg is not None:
                functions[entry_va] = fcfg

        # Final sanity pass on tail_calls in case any edge pointed to a pruned entry.
        if len(functions) != len(self.known_funcs):
            for fcfg in functions.values():
                for blk in fcfg.blocks.values():
                    if blk.tail_calls:
                        blk.tail_calls = [tc for tc in blk.tail_calls if tc in functions]

        return functions

    def build(self) -> ModuleCFG:
        self._run_pass1()
        self._run_pass2()
        self._run_pass3()
        functions = self._run_pass4()
        self.skipped_blobs.sort(key=lambda b: b["start_va"])
        return ModuleCFG(
            pe=self.pe,
            functions=functions,
            jump_tables=dict(sorted(self.jump_tables.items())),
            skipped_blobs=self.skipped_blobs,
        )


def build_cfg(
    pe: PEBinary,
    decoder: Optional[X86Decoder] = None,
    scan_prologues: bool = True,
) -> ModuleCFG:
    """Discover all reachable functions, basic blocks, and jump tables in pe."""
    dec = decoder if decoder is not None else X86Decoder()
    builder = _CFGBuilder(pe, dec, scan_prologues=scan_prologues)
    return builder.build()


def save_cfg_json(cfg: ModuleCFG, path: str) -> None:
    """Serialize ModuleCFG summary, functions, basic blocks, and skipped blobs to JSON."""
    out_dir = os.path.dirname(os.path.abspath(path))
    if out_dir:
        os.makedirs(out_dir, exist_ok=True)

    by_source: Dict[str, int] = {}
    total_blocks = 0
    total_insns = 0
    unique_mnems: Set[str] = set()
    func_list: List[Dict[str, Any]] = []

    for fcfg in cfg.functions.values():
        by_source[fcfg.source] = by_source.get(fcfg.source, 0) + 1
        b_count = len(fcfg.blocks)
        i_count = 0
        blocks_json: List[Dict[str, Any]] = []
        for blk in fcfg.blocks.values():
            i_count += len(blk.insns)
            for ins in blk.insns:
                unique_mnems.add(ins.mnemonic)
            blocks_json.append(
                {
                    "start_va": blk.start_va,
                    "end_va": blk.end_va,
                    "succs": blk.succs,
                    "tail_calls": blk.tail_calls,
                    "jump_table": blk.jump_table,
                }
            )
        total_blocks += b_count
        total_insns += i_count
        entry_obj: Dict[str, Any] = {
            "entry_va": fcfg.entry_va,
            "name": fcfg.name,
            "source": fcfg.source,
            "block_count": b_count,
            "insn_count": i_count,
            "blocks": blocks_json,
        }
        if fcfg.is_export:
            entry_obj["is_export"] = True
            entry_obj["export_name"] = fcfg.export_name
        func_list.append(entry_obj)

    payload: Dict[str, Any] = {
        "summary": {
            "module": cfg.pe.name,
            "target_base": cfg.pe.target_base,
            "entry_va": cfg.pe.entry_va,
            "function_count": len(cfg.functions),
            "block_count": total_blocks,
            "insn_count": total_insns,
            "jump_table_count": len(cfg.jump_tables),
            "skipped_blob_count": len(cfg.skipped_blobs),
            "functions_by_source": dict(sorted(by_source.items())),
            "unique_mnemonic_count": len(unique_mnems),
            "unique_mnemonics": sorted(unique_mnems),
        },
        "functions": func_list,
        "skipped_blobs": cfg.skipped_blobs,
    }

    with open(path, "w", encoding="utf-8") as f:
        json.dump(payload, f, separators=(",", ":"))
