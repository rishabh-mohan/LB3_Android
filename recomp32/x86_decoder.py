"""Fast x86-32 instruction & operand IR decoder built on Capstone disasm_lite."""

from __future__ import annotations

import re
from dataclasses import dataclass
from typing import Dict, List, Optional, Tuple

import capstone

# Register lookup tables: name -> (reg_class, reg_index, size_bytes)
_GPR32 = {
    "eax": 0, "ecx": 1, "edx": 2, "ebx": 3,
    "esp": 4, "ebp": 5, "esi": 6, "edi": 7,
}
_GPR16 = {
    "ax": 0, "cx": 1, "dx": 2, "bx": 3,
    "sp": 4, "bp": 5, "si": 6, "di": 7,
}
_GPR8L = {"al": 0, "cl": 1, "dl": 2, "bl": 3}
_GPR8H = {"ah": 0, "ch": 1, "dh": 2, "bh": 3}
_SEG_REGS = {"es": 0, "cs": 1, "ss": 2, "ds": 3, "fs": 4, "gs": 5}

REG_INFO: Dict[str, Tuple[str, int, int]] = {}
for _r, _i in _GPR32.items():
    REG_INFO[_r] = ("gpr32", _i, 4)
for _r, _i in _GPR16.items():
    REG_INFO[_r] = ("gpr16", _i, 2)
for _r, _i in _GPR8L.items():
    REG_INFO[_r] = ("gpr8l", _i, 1)
for _r, _i in _GPR8H.items():
    REG_INFO[_r] = ("gpr8h", _i, 1)
for _r, _i in _SEG_REGS.items():
    REG_INFO[_r] = ("seg", _i, 2)
for _i in range(8):
    REG_INFO[f"st({_i})"] = ("x87", _i, 10)
    REG_INFO[f"st{_i}"] = ("x87", _i, 10)
    REG_INFO[f"mm{_i}"] = ("mm", _i, 8)
    REG_INFO[f"xmm{_i}"] = ("xmm", _i, 16)
REG_INFO["st"] = ("x87", 0, 10)

_PTR_SIZES: Dict[str, int] = {
    "byte ptr": 1,
    "word ptr": 2,
    "dword ptr": 4,
    "qword ptr": 8,
    "tbyte ptr": 10,
    "xword ptr": 10,
    "fword ptr": 6,
    "xmmword ptr": 16,
    "oword ptr": 16,
    "ptr": 0,
}

_MEM_RE = re.compile(
    r"^(?:(byte|word|dword|qword|tbyte|xword|fword|xmmword|oword)\s+ptr\s+)?"
    r"(?:(cs|ds|es|fs|gs|ss):)?\[(.+)\]$"
)

_PREFIX_TOKENS = {
    "lock": "lock",
    "rep": "rep",
    "repe": "repe",
    "repz": "repe",
    "repne": "repne",
    "repnz": "repne",
    "notrack": "",
    "bnd": "",
    "data16": "",
    "addr16": "",
}

_MNEM_ALIASES = {
    "sal": "shl",
    "fcompi": "fcomip",
    "fucompi": "fucomip",
    "pushal": "pushad",
    "popal": "popad",
    "pushfl": "pushfd",
    "popfl": "popfd",
    "xlat": "xlatb",
    "fwait": "wait",
    "jz": "je",
    "jnz": "jne",
    "jc": "jb",
    "jnc": "jae",
    "jnae": "jb",
    "jnb": "jae",
    "jna": "jbe",
    "jnbe": "ja",
    "jnge": "jl",
    "jnl": "jge",
    "jng": "jle",
    "jnle": "jg",
    "jpe": "jp",
    "jpo": "jnp",
    "setz": "sete",
    "setnz": "setne",
    "setc": "setb",
    "setnc": "setae",
    "setnae": "setb",
    "setnb": "setae",
    "setna": "setbe",
    "setnbe": "seta",
    "setnge": "setl",
    "setnl": "setge",
    "setng": "setle",
    "setnle": "setg",
    "setpe": "setp",
    "setpo": "setnp",
    "cmovz": "cmove",
    "cmovnz": "cmovne",
    "cmovc": "cmovb",
    "cmovnc": "cmovae",
    "cmovnae": "cmovb",
    "cmovnb": "cmovae",
    "cmovna": "cmovbe",
    "cmovnbe": "cmova",
    "cmovnge": "cmovl",
    "cmovnl": "cmovge",
    "cmovng": "cmovle",
    "cmovnle": "cmovg",
    "cmovpe": "cmovp",
    "cmovpo": "cmovnp",
    "loopz": "loope",
    "loopnz": "loopne",
    "int3": "int3",
    "movntdq": "movdqa",
    "movntps": "movaps",
    "movntpd": "movapd",
    "movntq": "movq",
}

_STRING_OPS = frozenset({
    "movsb", "movsw", "movsd_str",
    "stosb", "stosw", "stosd",
    "lodsb", "lodsw", "lodsd",
    "cmpsb", "cmpsw", "cmpsd_str",
    "scasb", "scasw", "scasd",
})


@dataclass(frozen=True, slots=True)
class Operand:
    kind: str  # 'reg', 'imm', 'mem'
    size: int = 0
    reg: str = ""
    reg_class: str = ""
    reg_index: int = -1
    imm: int = 0
    seg: str = ""
    base: str = ""
    index: str = ""
    scale: int = 1
    disp: int = 0


@dataclass(slots=True)
class Insn:
    va: int
    size: int
    raw_mnemonic: str
    mnemonic: str
    prefix: str
    operands: Tuple[Operand, ...]
    op_str: str

    @property
    def next_va(self) -> int:
        return self.va + self.size


# Fast cache for parsed operands (most operand strings repeat tens of thousands of times!)
_OP_CACHE: Dict[str, Operand] = {}
_OPS_CACHE: Dict[str, Tuple[Operand, ...]] = {}


def _parse_int(tok: str) -> int:
    tok = tok.strip()
    if tok.startswith("-0x") or tok.startswith("+0x") or tok.startswith("0x"):
        return int(tok, 16)
    return int(tok, 0)


def parse_operand(text: str) -> Operand:
    cached = _OP_CACHE.get(text)
    if cached is not None:
        return cached

    s = text.strip()
    # 1. Register?
    rinfo = REG_INFO.get(s)
    if rinfo is not None:
        rc, ri, sz = rinfo
        cname = f"st{ri}" if rc == "x87" else s
        op = Operand(kind="reg", size=sz, reg=cname, reg_class=rc, reg_index=ri)
        _OP_CACHE[text] = op
        return op

    # 2. Memory operand?
    m = _MEM_RE.match(s)
    if m is not None:
        sz_word, seg, inner = m.group(1), m.group(2) or "", m.group(3).strip()
        sz = _PTR_SIZES.get(f"{sz_word} ptr", 0) if sz_word else 0
        base = ""
        index = ""
        scale = 1
        disp = 0

        # Split inner expression into signed terms: e.g. "eax + ecx*4 - 0x10"
        # Normalize "- " and "+ " into explicit signed tokens.
        pos = 0
        n = len(inner)
        sign = 1
        while pos < n:
            while pos < n and inner[pos] == " ":
                pos += 1
            if pos >= n:
                break
            ch = inner[pos]
            if ch == "+":
                sign = 1
                pos += 1
                continue
            if ch == "-":
                sign = -1
                pos += 1
                continue
            start = pos
            while pos < n and inner[pos] not in "+-":
                pos += 1
            term = inner[start:pos].strip()
            if not term:
                continue
            if "*" in term:
                lhs, rhs = term.split("*", 1)
                lhs = lhs.strip()
                rhs = rhs.strip()
                if lhs in REG_INFO:
                    index = lhs
                    scale = _parse_int(rhs)
                else:
                    index = rhs
                    scale = _parse_int(lhs)
            elif term in REG_INFO:
                if not base:
                    base = term
                elif not index:
                    index = term
                    scale = 1
                else:
                    raise ValueError(f"Unexpected 3rd register in mem operand: {s!r}")
            else:
                disp += sign * _parse_int(term)
            sign = 1

        op = Operand(
            kind="mem",
            size=sz,
            seg=seg,
            base=base,
            index=index,
            scale=scale,
            disp=disp,
        )
        _OP_CACHE[text] = op
        return op

    # 3. Immediate (or far ptr like "0x1b:0x401000" if ever encountered)
    if ":" in s:
        # Rare seg:off immediate — keep offset
        _, off = s.split(":", 1)
        val = _parse_int(off)
    else:
        val = _parse_int(s)
    op = Operand(kind="imm", size=0, imm=val)
    _OP_CACHE[text] = op
    return op


def parse_operands(op_str: str) -> Tuple[Operand, ...]:
    if not op_str:
        return ()
    cached = _OPS_CACHE.get(op_str)
    if cached is not None:
        return cached
    parts = op_str.split(", ")
    ops = tuple(parse_operand(p) for p in parts)
    if len(_OPS_CACHE) < 131072:
        _OPS_CACHE[op_str] = ops
    return ops


def normalize_mnemonic(raw_mnem: str, ops: Tuple[Operand, ...]) -> Tuple[str, str]:
    """Return (canonical_mnemonic, prefix)."""
    prefix = ""
    mnem = raw_mnem
    if " " in mnem:
        parts = mnem.split()
        while len(parts) > 1 and parts[0] in _PREFIX_TOKENS:
            p = _PREFIX_TOKENS[parts[0]]
            if p:
                prefix = p
            parts.pop(0)
        mnem = " ".join(parts)

    # AMD/MSVC "repz ret" (F3 C3) is a plain ret.
    if mnem == "ret" and prefix in ("rep", "repe"):
        prefix = ""

    # Disambiguate string movsd/cmpsd vs SSE2 movsd/cmpsd.
    if mnem == "movsd":
        has_xmm = any(o.kind == "reg" and o.reg_class == "xmm" for o in ops)
        if not has_xmm:
            mnem = "movsd_str"
    elif mnem == "cmpsd":
        has_xmm = any(o.kind == "reg" and o.reg_class == "xmm" for o in ops)
        if not has_xmm:
            mnem = "cmpsd_str"

    mnem = _MNEM_ALIASES.get(mnem, mnem)
    return mnem, prefix


class X86Decoder:
    """Thin fast wrapper over Capstone x86-32 disasm_lite -> Insn IR."""

    def __init__(self) -> None:
        self._cs = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
        self._cs.detail = False

    def decode_one(self, code: bytes, va: int) -> Optional[Insn]:
        for addr, size, raw_mnem, op_str in self._cs.disasm_lite(code, va, count=1):
            ops = parse_operands(op_str)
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

    def decode_chunk(self, code: bytes, start_va: int) -> List[Insn]:
        out: List[Insn] = []
        for addr, size, raw_mnem, op_str in self._cs.disasm_lite(code, start_va):
            ops = parse_operands(op_str)
            mnem, prefix = normalize_mnemonic(raw_mnem, ops)
            out.append(
                Insn(
                    va=addr,
                    size=size,
                    raw_mnemonic=raw_mnem,
                    mnemonic=mnem,
                    prefix=prefix,
                    operands=ops,
                    op_str=op_str,
                )
            )
        return out

    def disasm_lite(self, code: bytes, start_va: int):
        return self._cs.disasm_lite(code, start_va)


def is_string_op(mnem: str) -> bool:
    return mnem in _STRING_OPS
