"""Fast, exact intra-function backward EFLAGS liveness analysis for x86-32.

Computes which of the six arithmetic/status flags (CF, PF, AF, ZF, SF, OF)
are live immediately after each instruction so C code generation can elide
dead flag computations soundly.
"""

from __future__ import annotations

from collections import deque
from typing import Dict, List, Mapping, Optional, Protocol, Sequence, Tuple

FLAG_CF = 1 << 0
FLAG_PF = 1 << 1
FLAG_AF = 1 << 2
FLAG_ZF = 1 << 3
FLAG_SF = 1 << 4
FLAG_OF = 1 << 5
ALL_FLAGS = FLAG_CF | FLAG_PF | FLAG_AF | FLAG_ZF | FLAG_SF | FLAG_OF

_FLAGS_NO_CF = ALL_FLAGS & ~FLAG_CF
_FLAGS_NO_ZF = ALL_FLAGS & ~FLAG_ZF
_FLAGS_NO_OF = ALL_FLAGS & ~FLAG_OF
_FLAGS_CF_OF = FLAG_CF | FLAG_OF
_FLAGS_CF_AF = FLAG_CF | FLAG_AF


class OperandLike(Protocol):
    kind: str
    size: int
    reg: str
    reg_class: str
    imm: int


class InsnLike(Protocol):
    va: int
    mnemonic: str
    prefix: str
    operands: Sequence[OperandLike]


class BasicBlockLike(Protocol):
    start_va: int
    insns: Sequence[InsnLike]
    succs: Sequence[int]


class FunctionCFGLike(Protocol):
    blocks: Mapping[int, BasicBlockLike]


_REP_PREFIXES = frozenset({"rep", "repe", "repne", "repz", "repnz"})

_SHIFT_ALL_2OP = frozenset({"shl", "sal", "shr", "sar"})
_SHIFT_ALL_3OP = frozenset({"shld", "shrd"})
_ROT_NO_CF = frozenset({"rol", "ror"})
_ROT_WITH_CF = frozenset({"rcl", "rcr"})
_STRING_CMP_MNEMS = frozenset({"cmpsb", "cmpsw", "cmpsd_str", "scasb", "scasw", "scasd"})
_EXIT_MNEMS = frozenset({"ret", "retf", "iret", "iretd"})
_TRAP_MNEMS = frozenset({"int3", "ud2"})

_CC_READS: Dict[str, int] = {
    "o": FLAG_OF,
    "no": FLAG_OF,
    "b": FLAG_CF,
    "nae": FLAG_CF,
    "c": FLAG_CF,
    "nb": FLAG_CF,
    "ae": FLAG_CF,
    "nc": FLAG_CF,
    "e": FLAG_ZF,
    "z": FLAG_ZF,
    "ne": FLAG_ZF,
    "nz": FLAG_ZF,
    "be": FLAG_CF | FLAG_ZF,
    "na": FLAG_CF | FLAG_ZF,
    "a": FLAG_CF | FLAG_ZF,
    "nbe": FLAG_CF | FLAG_ZF,
    "s": FLAG_SF,
    "ns": FLAG_SF,
    "p": FLAG_PF,
    "pe": FLAG_PF,
    "np": FLAG_PF,
    "po": FLAG_PF,
    "l": FLAG_SF | FLAG_OF,
    "nge": FLAG_SF | FLAG_OF,
    "ge": FLAG_SF | FLAG_OF,
    "nl": FLAG_SF | FLAG_OF,
    "le": FLAG_ZF | FLAG_SF | FLAG_OF,
    "ng": FLAG_ZF | FLAG_SF | FLAG_OF,
    "g": FLAG_ZF | FLAG_SF | FLAG_OF,
    "nle": FLAG_ZF | FLAG_SF | FLAG_OF,
}


def _build_static_effects() -> Dict[str, Tuple[int, int]]:
    """Build O(1) lookup table of (reads_mask, writes_mask) for static mnemonics."""
    eff: Dict[str, Tuple[int, int]] = {}

    # 1. ALU / compare / multiply / divide / bit-scan / ABI call: reads 0, writes ALL_FLAGS
    for m in (
        "add", "sub", "cmp", "neg", "cmpxchg", "xadd",
        "and", "or", "xor", "test",
        "mul", "imul", "div", "idiv",
        "bsf", "bsr",
        "comiss", "ucomiss", "comisd", "ucomisd",
        "fcomi", "fcomip", "fcompi", "fucomi", "fucomip", "fucompi",
        "popfd", "popf", "popfl", "popfw",
        "aam", "aad",
        "ptest", "pcmpestri", "pcmpestrm", "pcmpistri", "pcmpistrm",
        "call",
    ):
        eff[m] = (0, ALL_FLAGS)

    # 2. Carry-in ALU: reads CF, writes ALL_FLAGS
    eff["adc"] = (FLAG_CF, ALL_FLAGS)
    eff["sbb"] = (FLAG_CF, ALL_FLAGS)

    # 3. BCD adjust instructions
    eff["daa"] = (_FLAGS_CF_AF, ALL_FLAGS)
    eff["das"] = (_FLAGS_CF_AF, ALL_FLAGS)
    eff["aaa"] = (FLAG_AF, ALL_FLAGS)
    eff["aas"] = (FLAG_AF, ALL_FLAGS)

    # 4. Partial flag writers
    eff["inc"] = (0, _FLAGS_NO_CF)
    eff["dec"] = (0, _FLAGS_NO_CF)
    for m in ("bt", "bts", "btr", "btc"):
        eff[m] = (0, _FLAGS_NO_ZF)
    eff["cmpxchg8b"] = (0, FLAG_ZF)
    eff["clc"] = (0, FLAG_CF)
    eff["stc"] = (0, FLAG_CF)
    eff["cmc"] = (FLAG_CF, FLAG_CF)
    eff["sahf"] = (0, _FLAGS_NO_OF)
    for m in ("arpl", "lar", "lsl", "verr", "verw"):
        eff[m] = (0, FLAG_ZF)

    # 5. Pure flag readers (writes = 0)
    eff["lahf"] = (_FLAGS_NO_OF, 0)
    for m in ("pushfd", "pushf", "pushfl", "pushfw"):
        eff[m] = (ALL_FLAGS, 0)
    for m in ("loope", "loopz", "loopne", "loopnz"):
        eff[m] = (FLAG_ZF, 0)
    eff["salc"] = (FLAG_CF, 0)
    eff["setalc"] = (FLAG_CF, 0)
    eff["into"] = (FLAG_OF, 0)

    # Win32 x86-32 ABI: status flags are caller-clobbered across function returns.
    for m in ("ret", "retf"):
        eff[m] = (0, ALL_FLAGS)

    # Conditional branches, setcc, cmovcc
    for cc, mask in _CC_READS.items():
        eff[f"j{cc}"] = (mask, 0)
        eff[f"set{cc}"] = (mask, 0)
        eff[f"cmov{cc}"] = (mask, 0)

    # x87 conditional moves
    eff["fcmovb"] = (FLAG_CF, 0)
    eff["fcmovnb"] = (FLAG_CF, 0)
    eff["fcmove"] = (FLAG_ZF, 0)
    eff["fcmovne"] = (FLAG_ZF, 0)
    eff["fcmovbe"] = (FLAG_CF | FLAG_ZF, 0)
    eff["fcmovnbe"] = (FLAG_CF | FLAG_ZF, 0)
    eff["fcmovu"] = (FLAG_PF, 0)
    eff["fcmovnu"] = (FLAG_PF, 0)

    # 6. Instructions that neither read nor write status flags (CF/PF/AF/ZF/SF/OF)
    no_flag = [
        # Integer moves, stack, address, misc
        "not", "mov", "movzx", "movsx", "lea", "xchg", "bswap",
        "push", "pop", "pushad", "popad", "pushal", "popal",
        "pusha", "popa", "pushaw", "popaw",
        "leave", "enter", "cbw", "cwde", "cwd", "cdq",
        "nop", "xlatb", "xlat",
        "jmp", "ljmp", "loop", "jecxz", "jcxz",
        "int3", "ud2",
        "cld", "std", "cli", "sti", "wait", "fwait",
        "cpuid", "rdtsc", "rdtscp", "pause",
        "emms", "femms", "stmxcsr", "ldmxcsr",
        "lfence", "sfence", "mfence", "clflush",
        "prefetch", "prefetchw", "prefetchnta",
        "prefetcht0", "prefetcht1", "prefetcht2",
        "lds", "les", "lfs", "lgs", "lss", "bound",
        "in", "out", "insb", "insw", "insd", "outsb", "outsw", "outsd",
        "sgdt", "sidt", "sldt", "smsw", "str",
        "lgdt", "lidt", "lldt", "clts", "invd", "wbinvd", "hlt",
        "wrmsr", "rdmsr", "bndldx", "bndstx",
        # String moves / stores / loads (touch DF only, never status flags)
        "movsb", "movsw", "movsd_str",
        "stosb", "stosw", "stosd",
        "lodsb", "lodsw", "lodsd",
        # x87 FPU (all except fcomi*/fucomi* and fcmov*)
        "fld", "fild", "fbld",
        "fld1", "fldz", "fldpi", "fldl2e", "fldl2t", "fldlg2", "fldln2",
        "fst", "fstp", "fstpnce", "fist", "fistp", "fisttp", "fbstp", "fxch",
        "fadd", "faddp", "fiadd",
        "fsub", "fsubp", "fsubr", "fsubrp", "fisub", "fisubr",
        "fmul", "fmulp", "fimul",
        "fdiv", "fdivp", "fdivr", "fdivrp", "fidiv", "fidivr",
        "fcom", "fcomp", "fcompp", "fucom", "fucomp", "fucompp",
        "ficom", "ficomp", "ftst", "fxam",
        "fnstsw", "fstsw", "fnstcw", "fstcw", "fldcw",
        "fnclex", "fclex", "fninit", "finit",
        "fnsave", "fsave", "frstor", "fnstenv", "fstenv", "fldenv",
        "fxsave", "fxrstor",
        "fchs", "fabs", "fsqrt", "fsin", "fcos", "fsincos",
        "fptan", "fpatan", "f2xm1", "fyl2x", "fyl2xp1",
        "fscale", "frndint", "fprem", "fprem1",
        "ffree", "ffreep", "fdecstp", "fincstp", "fnop",
        "fdisi", "feni", "fsetpm",
        # SSE / SSE2 / SSE3 moves, shuffles, unpacks, masks
        "movaps", "movups", "movapd", "movupd", "movss", "movsd",
        "movlps", "movhps", "movlpd", "movhpd", "movhlps", "movlhps",
        "movmskps", "movmskpd",
        "movd", "movq", "movdqa", "movdqu", "movdq2q", "movq2dq",
        "movntps", "movntpd", "movntdq", "movntq", "movnti",
        "movsldup", "movshdup", "movddup", "lddqu",
        "maskmovq", "maskmovdqu",
        "unpcklps", "unpckhps", "unpcklpd", "unpckhpd",
        "shufps", "shufpd",
        # SSE / SSE2 conversions
        "cvtpi2ps", "cvtps2pi", "cvttps2pi",
        "cvtpi2pd", "cvtpd2pi", "cvttpd2pi",
        "cvtsi2ss", "cvtss2si", "cvttss2si",
        "cvtsi2sd", "cvtsd2si", "cvttsd2si",
        "cvtps2pd", "cvtpd2ps", "cvtss2sd", "cvtsd2ss",
        "cvtdq2ps", "cvtps2dq", "cvttps2dq",
        "cvtdq2pd", "cvtpd2dq", "cvttpd2dq",
        # MMX / SSE2 / SSSE3 packed integer
        "paddb", "paddw", "paddd", "paddq",
        "paddsb", "paddsw", "paddusb", "paddusw",
        "psubb", "psubw", "psubd", "psubq",
        "psubsb", "psubsw", "psubusb", "psubusw",
        "pmullw", "pmulhw", "pmulhuw", "pmuludq",
        "pmaddwd", "pmulhrsw", "pmaddubsw",
        "pavgb", "pavgw", "psadbw",
        "pminub", "pmaxub", "pminsw", "pmaxsw",
        "pand", "pandn", "por", "pxor",
        "pcmpeqb", "pcmpeqw", "pcmpeqd",
        "pcmpgtb", "pcmpgtw", "pcmpgtd",
        "packsswb", "packssdw", "packuswb",
        "punpcklbw", "punpcklwd", "punpckldq", "punpcklqdq",
        "punpckhbw", "punpckhwd", "punpckhdq", "punpckhqdq",
        "pshufw", "pshufd", "pshuflw", "pshufhw", "pshufb",
        "psllw", "pslld", "psllq", "pslldq",
        "psrlw", "psrld", "psrlq", "psrldq",
        "psraw", "psrad",
        "pextrw", "pinsrw", "pmovmskb",
        "phaddw", "phaddd", "phaddsw", "phsubw", "phsubd", "phsubsw",
        "psignb", "psignw", "psignd", "pabsb", "pabsw", "pabsd", "palignr",
        # 3DNow! / 3DNow!+
        "pfadd", "pfsub", "pfsubr", "pfmul", "pfacc", "pfnacc", "pfpnacc",
        "pfmin", "pfmax", "pfrcp", "pfrcpit1", "pfrcpit2", "pfrsqrt", "pfrsqit1",
        "pfcmpge", "pfcmpgt", "pfcmpeq",
        "pf2id", "pf2iw", "pi2fd", "pi2fw",
        "pavgusb", "pmulhrw", "pswapd",
    ]

    # SSE / SSE2 / SSE3 floating-point arithmetic, bitwise & non-EFLAGS compares
    for op in ("add", "sub", "mul", "div", "sqrt", "min", "max"):
        for suf in ("ps", "pd", "ss", "sd"):
            no_flag.append(f"{op}{suf}")
    for op in ("rcp", "rsqrt"):
        for suf in ("ps", "ss"):
            no_flag.append(f"{op}{suf}")
    for op in ("and", "andn", "or", "xor", "hadd", "hsub", "addsub"):
        for suf in ("ps", "pd"):
            no_flag.append(f"{op}{suf}")
    for pred in ("", "eq", "lt", "le", "unord", "neq", "nlt", "nle", "ord"):
        for suf in ("ps", "pd", "ss", "sd"):
            name = f"cmp{pred}{suf}"
            # Keep bare "cmpsd" out so unnormalized string cmpsd is disambiguated dynamically.
            if name != "cmpsd":
                no_flag.append(name)

    for m in no_flag:
        eff[m] = (0, 0)

    return eff


_STATIC_EFFECTS: Dict[str, Tuple[int, int]] = _build_static_effects()


def _imm_shift_count_nonzero(
    insn: InsnLike,
    *,
    is_3op: bool = False,
    is_rcl_rcr: bool = False,
) -> bool:
    """Return True iff the shift/rotate count is a guaranteed non-zero effective immediate."""
    ops = insn.operands
    if is_3op:
        if len(ops) < 3:
            return False
        cnt_op = ops[2]
    else:
        if len(ops) == 1:
            # Implicit shift-by-1 form
            return True
        if len(ops) < 2:
            return False
        cnt_op = ops[1]

    if cnt_op.kind != "imm":
        # Register count (cl): could be 0 at runtime, leaving all flags unchanged!
        return False

    c = cnt_op.imm & 0x1F
    if c == 0:
        return False

    if is_rcl_rcr:
        # Intel SDM: for 8-bit/16-bit RCL/RCR, masked count is reduced mod 9 / mod 17;
        # if reduced count is 0, CF and OF are not affected.
        dst_size = getattr(ops[0], "size", 0) if ops else 0
        if dst_size == 1:
            return (c % 9) != 0
        if dst_size == 2:
            return (c % 17) != 0
        if dst_size == 4:
            return True
        return (c % 9) != 0 and (c % 17) != 0

    return True


def insn_flag_effects(insn: InsnLike) -> Tuple[int, int]:
    """Return (reads_mask, writes_mask) for a single decoded x86-32 instruction.

    - ``reads_mask``: bitmask of status flags the instruction may read.
    - ``writes_mask``: bitmask of status flags unconditionally overwritten (or
      rendered architecturally undefined) on every execution of the instruction.
    """
    mnem = insn.mnemonic
    static = _STATIC_EFFECTS.get(mnem)
    if static is not None:
        return static

    # Shifts (shl/sal/shr/sar/shld/shrd): only kill flags if immediate count & 31 != 0
    if mnem in _SHIFT_ALL_2OP:
        return (0, ALL_FLAGS) if _imm_shift_count_nonzero(insn) else (0, 0)
    if mnem in _SHIFT_ALL_3OP:
        return (0, ALL_FLAGS) if _imm_shift_count_nonzero(insn, is_3op=True) else (0, 0)

    # Rotates without carry (rol/ror): only touch CF and OF if immediate count & 31 != 0
    if mnem in _ROT_NO_CF:
        return (0, _FLAGS_CF_OF) if _imm_shift_count_nonzero(insn) else (0, 0)

    # Rotates through carry (rcl/rcr): always read CF; touch CF and OF iff effective imm != 0
    if mnem in _ROT_WITH_CF:
        if _imm_shift_count_nonzero(insn, is_rcl_rcr=True):
            return (FLAG_CF, _FLAGS_CF_OF)
        return (FLAG_CF, 0)

    # String comparisons (cmps*/scas*): rep-prefixed may run 0 iterations if ECX == 0!
    if mnem in _STRING_CMP_MNEMS:
        if insn.prefix in _REP_PREFIXES:
            return (0, 0)
        return (0, ALL_FLAGS)

    # Disambiguate unnormalized "cmpsd" (SSE2 xmm compare vs string cmpsd)
    if mnem == "cmpsd":
        ops = insn.operands
        if any(op.kind == "reg" and getattr(op, "reg_class", "") == "xmm" for op in ops):
            return (0, 0)
        if insn.prefix in _REP_PREFIXES:
            return (0, 0)
        return (0, ALL_FLAGS)

    # Conservative fallback for unknown / system / trap instructions
    return (ALL_FLAGS, 0)


def compute_block_flag_liveness(
    insns: Sequence[InsnLike],
    live_out: int = ALL_FLAGS,
) -> List[int]:
    """Compute live-after flag bitmasks for a single sequence of instructions."""
    n = len(insns)
    if n == 0:
        return []
    result = [0] * n
    live = live_out & ALL_FLAGS
    for i in range(n - 1, -1, -1):
        result[i] = live
        reads, writes = insn_flag_effects(insns[i])
        live = (live & ~writes) | reads
    return result


def _block_base_live_out(
    block: BasicBlockLike,
    intra_succs: List[int],
    has_external_succ: bool,
) -> int:
    """Compute exit-path flags conservatively live on exit from ``block``."""
    base_out = 0

    # Any successor outside the function (e.g., tail-call target listed in succs)
    if has_external_succ:
        base_out |= ALL_FLAGS

    if getattr(block, "tail_calls", None):
        base_out |= ALL_FLAGS

    # Switch tables include a default indirect-call/jump fallback
    if getattr(block, "jump_table", None):
        base_out |= ALL_FLAGS

    insns = block.insns
    if insns:
        last = insns[-1]
        lm = last.mnemonic
        if lm in ("ret", "retf"):
            pass
        elif lm in _EXIT_MNEMS:
            base_out |= ALL_FLAGS
        elif lm in ("jmp", "ljmp"):
            # Indirect jmp (reg/mem operand) or unresolved/tail-call jmp
            if not intra_succs:
                base_out |= ALL_FLAGS
            elif last.operands and last.operands[0].kind != "imm":
                base_out |= ALL_FLAGS
        elif not intra_succs:
            # Trap/padding terminator (int3/ud2) never returns; anything else is conservative
            if lm not in _TRAP_MNEMS:
                base_out |= ALL_FLAGS
    elif not intra_succs:
        base_out |= ALL_FLAGS

    return base_out


def _compute_postorder(
    blocks: Mapping[int, BasicBlockLike],
    intra_succs: Dict[int, List[int]],
    entry_va: Optional[int],
) -> List[int]:
    """Iterative DFS postorder over ``blocks`` (optimal seed order for backward flow)."""
    visited = set()
    postorder: List[int] = []

    roots: List[int] = []
    if entry_va is not None and entry_va in blocks:
        roots.append(entry_va)
    for va in blocks:
        if va != entry_va:
            roots.append(va)

    for root in roots:
        if root in visited:
            continue
        visited.add(root)
        stack: List[Tuple[int, int]] = [(root, 0)]
        while stack:
            va, idx = stack[-1]
            succs = intra_succs[va]
            if idx < len(succs):
                stack[-1] = (va, idx + 1)
                s = succs[idx]
                if s not in visited:
                    visited.add(s)
                    stack.append((s, 0))
            else:
                stack.pop()
                postorder.append(va)

    return postorder


def compute_function_flag_liveness(func_cfg: FunctionCFGLike) -> Dict[int, int]:
    """Compute exact intra-function EFLAGS liveness across a function CFG.

    Returns ``live_after: Dict[int, int]`` mapping each ``insn.va`` to the
    bitmask of status flags live immediately AFTER that instruction executes.
    """
    blocks = func_cfg.blocks
    if not blocks:
        return {}

    intra_succs: Dict[int, List[int]] = {}
    preds: Dict[int, List[int]] = {va: [] for va in blocks}
    block_use: Dict[int, int] = {}
    block_kill: Dict[int, int] = {}
    block_base_out: Dict[int, int] = {}
    block_effects: Dict[int, List[Tuple[int, int]]] = {}

    # Pass 1: per-block transfer summaries (use, kill), exit flags, and CFG edges
    for va, b in blocks.items():
        succ_list: List[int] = []
        seen_succ = set()
        for s in b.succs:
            if s in blocks and s not in seen_succ:
                seen_succ.add(s)
                succ_list.append(s)
                preds[s].append(va)
        intra_succs[va] = succ_list

        has_external_succ = any(s not in blocks for s in b.succs)
        block_base_out[va] = _block_base_live_out(b, succ_list, has_external_succ)

        use = 0
        kill = 0
        effs: List[Tuple[int, int]] = []
        for insn in b.insns:
            reads, writes = insn_flag_effects(insn)
            effs.append((reads, writes))
            use |= reads & ~kill
            kill |= writes
        block_use[va] = use
        block_kill[va] = kill
        block_effects[va] = effs

    # Pass 2: monotonic worklist fixed-point seeded in DFS postorder.
    # Each block's 6-bit live_in only increases monotonically (<= 6 updates/block).
    entry_va = getattr(func_cfg, "entry_va", None)
    postorder = _compute_postorder(blocks, intra_succs, entry_va)

    live_in: Dict[int, int] = {va: 0 for va in blocks}
    worklist: deque[int] = deque(postorder)
    in_worklist = set(postorder)

    while worklist:
        va = worklist.popleft()
        in_worklist.discard(va)

        live_out = block_base_out[va]
        for s in intra_succs[va]:
            live_out |= live_in[s]

        new_in = (live_out & ~block_kill[va]) | block_use[va]
        if new_in != live_in[va]:
            live_in[va] = new_in
            for p in preds[va]:
                if p not in in_worklist:
                    in_worklist.add(p)
                    worklist.append(p)

    # Pass 3: materialize per-instruction live_after bitmasks
    live_after: Dict[int, int] = {}
    for va, b in blocks.items():
        insns = b.insns
        if not insns:
            continue
        live = block_base_out[va]
        for s in intra_succs[va]:
            live |= live_in[s]

        effs = block_effects[va]
        for i in range(len(insns) - 1, -1, -1):
            iva = insns[i].va
            prev = live_after.get(iva)
            live_after[iva] = live if prev is None else (prev | live)
            reads, writes = effs[i]
            live = (live & ~writes) | reads

    return live_after
