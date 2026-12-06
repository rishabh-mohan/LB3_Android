"""Clean-room x86-32 to C11 code generator targeting include/recomp_abi.h."""

from __future__ import annotations

import os
from collections import Counter
from typing import Dict, List, Optional, Sequence, Set, Tuple

from recomp32.c_helpers import write_recomp_helpers_h
from recomp32.cfg_builder import BasicBlock, FunctionCFG, ModuleCFG
from recomp32.flag_liveness import (
    ALL_FLAGS,
    FLAG_AF,
    FLAG_CF,
    FLAG_OF,
    FLAG_PF,
    FLAG_SF,
    FLAG_ZF,
    compute_function_flag_liveness,
)
from recomp32.x86_decoder import Insn, Operand

_GPR32_NAMES = ("eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi")
_UTYPE = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t", 8: "uint64_t"}
_STYPE = {1: "int8_t", 2: "int16_t", 4: "int32_t", 8: "int64_t"}
_SBIT = {1: 7, 2: 15, 4: 31}
_SMASK = {1: "0x80u", 2: "0x8000u", 4: "0x80000000u"}
_UMASK = {1: "0xFFu", 2: "0xFFFFu", 4: "0xFFFFFFFFu"}

_SEG_SELECTORS = {"cs": "0x1Bu", "ds": "0x23u", "es": "0x23u", "ss": "0x23u", "fs": "0x3Bu", "gs": "0x00u"}

_CC_EXPR = {
    "o": "ctx->of",
    "no": "!ctx->of",
    "b": "ctx->cf",
    "ae": "!ctx->cf",
    "e": "ctx->zf",
    "ne": "!ctx->zf",
    "be": "ctx->cf || ctx->zf",
    "a": "!ctx->cf && !ctx->zf",
    "s": "ctx->sf",
    "ns": "!ctx->sf",
    "p": "ctx->pf",
    "np": "!ctx->pf",
    "l": "ctx->sf != ctx->of",
    "ge": "ctx->sf == ctx->of",
    "le": "ctx->zf || (ctx->sf != ctx->of)",
    "g": "!ctx->zf && (ctx->sf == ctx->of)",
}

_FCMOV_COND = {
    "fcmovb": "ctx->cf",
    "fcmove": "ctx->zf",
    "fcmovbe": "ctx->cf || ctx->zf",
    "fcmovu": "ctx->pf",
    "fcmovnb": "!ctx->cf",
    "fcmovne": "!ctx->zf",
    "fcmovnbe": "!ctx->cf && !ctx->zf",
    "fcmovnu": "!ctx->pf",
}

_X87_CONSTS = {
    "fldz": "0.0",
    "fld1": "1.0",
    "fldpi": "3.14159265358979323846",
    "fldl2e": "1.44269504088896340736",
    "fldl2t": "3.32192809488736234787",
    "fldlg2": "0.30102999566398119521",
    "fldln2": "0.69314718055994530942",
}

_CMP_PREDS = {
    "eq": 0, "lt": 1, "le": 2, "unord": 3,
    "neq": 4, "nlt": 5, "nle": 6, "ord": 7,
}

_FP_BINOP_MAP = {
    "add": "+",
    "sub": "-",
    "mul": "*",
    "div": "/",
}


class CodeGenStats:
    def __init__(self) -> None:
        self.funcs_emitted = 0
        self.insns_emitted = 0
        self.unhandled: Counter[str] = Counter()


class CCodeGen:
    """Translates decoded x86-32 FunctionCFG / ModuleCFG into clean C11."""

    def __init__(self, known_funcs: Optional[Set[int]] = None, emit_comments: bool = False) -> None:
        self.known_funcs: Set[int] = known_funcs or set()
        self.emit_comments = emit_comments
        self.stats = CodeGenStats()

    # ------------------------------------------------------------------
    # Operand helpers
    # ------------------------------------------------------------------
    @staticmethod
    def _ea(op: Operand) -> str:
        parts: List[str] = []
        if op.seg == "fs":
            parts.append("ctx->teb_va")
        if op.base:
            parts.append(f"ctx->{op.base}")
        if op.index:
            if op.scale == 1:
                parts.append(f"ctx->{op.index}")
            elif op.scale == 2:
                parts.append(f"(ctx->{op.index} << 1)")
            elif op.scale == 4:
                parts.append(f"(ctx->{op.index} << 2)")
            elif op.scale == 8:
                parts.append(f"(ctx->{op.index} << 3)")
            else:
                parts.append(f"(ctx->{op.index} * {op.scale}u)")
        if op.disp:
            if op.disp < 0 and parts:
                neg = (-op.disp) & 0xFFFFFFFF
                return "(" + " + ".join(parts) + f" - 0x{neg:X}u)"
            parts.append(f"0x{op.disp & 0xFFFFFFFF:X}u")
        if not parts:
            return "0u"
        if len(parts) == 1:
            return parts[0]
        return "(" + " + ".join(parts) + ")"

    @staticmethod
    def _mem_read(ea: str, size: int) -> str:
        if size == 1:
            return f"vm_r8({ea})"
        if size == 2:
            return f"vm_r16({ea})"
        if size == 4:
            return f"vm_r32({ea})"
        if size == 8:
            return f"vm_r64({ea})"
        if size == 16:
            return f"vm_r128({ea})"
        raise ValueError(f"Unsupported mem read size {size}")

    @staticmethod
    def _mem_write(ea: str, val: str, size: int) -> str:
        if size == 1:
            return f"vm_w8({ea}, (uint8_t)({val}));"
        if size == 2:
            return f"vm_w16({ea}, (uint16_t)({val}));"
        if size == 4:
            return f"vm_w32({ea}, (uint32_t)({val}));"
        if size == 8:
            return f"vm_w64({ea}, (uint64_t)({val}));"
        if size == 16:
            return f"vm_w128({ea}, ({val}));"
        raise ValueError(f"Unsupported mem write size {size}")

    def _read_int(self, op: Operand, size: int, ea_var: Optional[str] = None) -> str:
        if op.kind == "imm":
            mask = (1 << (size * 8)) - 1
            v = op.imm & mask
            if size == 8:
                return f"0x{v:X}ull"
            return f"(({_UTYPE[size]})0x{v:X}u)"
        if op.kind == "reg":
            rc = op.reg_class
            if rc == "gpr32":
                return f"ctx->{op.reg}"
            if rc == "gpr16":
                return f"vm_lo16(ctx->{_GPR32_NAMES[op.reg_index]})"
            if rc == "gpr8l":
                return f"vm_lo8(ctx->{_GPR32_NAMES[op.reg_index]})"
            if rc == "gpr8h":
                return f"vm_hi8(ctx->{_GPR32_NAMES[op.reg_index]})"
            if rc == "seg":
                return f"(({_UTYPE[size]}){_SEG_SELECTORS.get(op.reg, '0u')})"
            raise ValueError(f"Unexpected int reg class: {op}")
        ea = ea_var if ea_var is not None else self._ea(op)
        return self._mem_read(ea, size)

    def _write_int(self, op: Operand, val: str, size: int, ea_var: Optional[str] = None) -> str:
        if op.kind == "reg":
            rc = op.reg_class
            if rc == "gpr32":
                return f"ctx->{op.reg} = (uint32_t)({val});"
            if rc == "gpr16":
                r32 = _GPR32_NAMES[op.reg_index]
                return f"ctx->{r32} = vm_set_lo16(ctx->{r32}, (uint16_t)({val}));"
            if rc == "gpr8l":
                r32 = _GPR32_NAMES[op.reg_index]
                return f"ctx->{r32} = vm_set_lo8(ctx->{r32}, (uint8_t)({val}));"
            if rc == "gpr8h":
                r32 = _GPR32_NAMES[op.reg_index]
                return f"ctx->{r32} = vm_set_hi8(ctx->{r32}, (uint8_t)({val}));"
            if rc == "seg":
                return f"(void)({val});"
            raise ValueError(f"Unexpected int write reg class: {op}")
        ea = ea_var if ea_var is not None else self._ea(op)
        return self._mem_write(ea, val, size)

    @staticmethod
    def _infer_size(ops: Sequence[Operand], default: int = 4) -> int:
        for o in ops:
            if o.size in (1, 2, 4, 8, 10, 16):
                return o.size
        return default

    # ------------------------------------------------------------------
    # Flag emission helpers
    # ------------------------------------------------------------------
    @staticmethod
    def _emit_zsp(out: List[str], rvar: str, size: int, live: int) -> None:
        if live & FLAG_ZF:
            out.append(f"ctx->zf = ({rvar} == 0u);")
        if live & FLAG_SF:
            out.append(f"ctx->sf = (uint8_t)(({rvar} >> {_SBIT[size]}) & 1u);")
        if live & FLAG_PF:
            out.append(f"ctx->pf = vm_parity8((uint8_t){rvar});")

    def _emit_add_flags(self, out: List[str], avar: str, bvar: str, rvar: str, size: int, live: int) -> None:
        if not live:
            return
        if live & FLAG_CF:
            out.append(f"ctx->cf = ({rvar} < {avar});")
        if live & FLAG_OF:
            out.append(f"ctx->of = (uint8_t)((((~({avar} ^ {bvar})) & ({avar} ^ {rvar})) >> {_SBIT[size]}) & 1u);")
        if live & FLAG_AF:
            out.append(f"ctx->af = (uint8_t)((({avar} ^ {bvar} ^ {rvar}) >> 4) & 1u);")
        self._emit_zsp(out, rvar, size, live)

    def _emit_sub_flags(self, out: List[str], avar: str, bvar: str, rvar: str, size: int, live: int) -> None:
        if not live:
            return
        if live & FLAG_CF:
            out.append(f"ctx->cf = ({avar} < {bvar});")
        if live & FLAG_OF:
            out.append(f"ctx->of = (uint8_t)(((({avar} ^ {bvar}) & ({avar} ^ {rvar})) >> {_SBIT[size]}) & 1u);")
        if live & FLAG_AF:
            out.append(f"ctx->af = (uint8_t)((({avar} ^ {bvar} ^ {rvar}) >> 4) & 1u);")
        self._emit_zsp(out, rvar, size, live)

    def _emit_logic_flags(self, out: List[str], rvar: str, size: int, live: int) -> None:
        if not live:
            return
        if live & FLAG_CF:
            out.append("ctx->cf = 0u;")
        if live & FLAG_OF:
            out.append("ctx->of = 0u;")
        if live & FLAG_AF:
            out.append("ctx->af = 0u;")
        self._emit_zsp(out, rvar, size, live)

    # ------------------------------------------------------------------
    # Vector (XMM / MMX) operand helpers
    # ------------------------------------------------------------------
    def _read_vec128(self, op: Operand) -> str:
        if op.kind == "reg" and op.reg_class == "xmm":
            return f"ctx->xmm[{op.reg_index}]"
        return f"vm_r128({self._ea(op)})"

    def _read_vec64(self, op: Operand) -> str:
        if op.kind == "reg" and op.reg_class == "mm":
            return f"vm_mm_as_xmm(ctx, {op.reg_index})"
        if op.kind == "reg" and op.reg_class == "xmm":
            return f"ctx->xmm[{op.reg_index}]"
        return f"(XmmReg){{.u64 = {{vm_r64({self._ea(op)}), 0ull}}}}"

    def _read_u64_vec(self, op: Operand) -> str:
        if op.kind == "reg":
            if op.reg_class == "mm":
                return f"vm_mm_get(ctx, {op.reg_index})"
            if op.reg_class == "xmm":
                return f"ctx->xmm[{op.reg_index}].u64[0]"
        return f"vm_r64({self._ea(op)})"

    def _emit_branch_target(
        self,
        tgt: int,
        func_entry: int,
        func_blocks: Dict[int, BasicBlock],
        used_labels: Set[int],
    ) -> str:
        if tgt in self.known_funcs and tgt != func_entry:
            return f"{{ VM_MUSTTAIL return sub_{tgt:08X}(ctx); }}"
        if tgt in func_blocks:
            used_labels.add(tgt)
            return f"goto L_{tgt:08X};"
        return f"{{ vm_icall(ctx, 0x{tgt:08X}u); return; }}"

    # ------------------------------------------------------------------
    # Single-instruction translator
    # ------------------------------------------------------------------
    def emit_insn(
        self,
        ins: Insn,
        live: int,
        func_entry: int,
        func_blocks: Dict[int, BasicBlock],
        block: BasicBlock,
        used_labels: Optional[Set[int]] = None,
    ) -> List[str]:
        if used_labels is None:
            used_labels = set()
        self.stats.insns_emitted += 1
        m = ins.mnemonic
        ops = ins.operands
        out: List[str] = []

        # ---- No-ops / hints / breakpoints ----
        if m in ("nop", "fnop", "wait", "ffree", "sfence", "lfence", "mfence", "pause",
                 "prefetchnta", "prefetcht0", "prefetcht1", "prefetcht2", "prefetchw", "clflush"):
            return []
        if m == "int3":
            return [f"vm_panic(\"int3 at 0x{ins.va:08X}\");"]
        if m == "ud2":
            return [f"vm_panic(\"ud2 at 0x{ins.va:08X}\");"]

        # ---- Control Flow ----
        if m == "ret":
            adj = 4 + (ops[0].imm & 0xFFFF if ops and ops[0].kind == "imm" else 0)
            return [f"ctx->esp += {adj}u; return;"]

        if m == "call":
            op0 = ops[0]
            if op0.kind == "imm":
                tgt = op0.imm & 0xFFFFFFFF
                if tgt in self.known_funcs:
                    return [f"vm_push32(ctx, 0x{ins.next_va:08X}u); sub_{tgt:08X}(ctx);"]
                return [f"vm_push32(ctx, 0x{ins.next_va:08X}u); vm_icall(ctx, 0x{tgt:08X}u);"]
            # Indirect call: read target BEFORE pushing return VA!
            sz = op0.size or 4
            expr = self._read_int(op0, sz)
            return [f"{{ uint32_t _t = (uint32_t)({expr}); vm_push32(ctx, 0x{ins.next_va:08X}u); vm_icall(ctx, _t); }}"]

        if m == "jmp":
            op0 = ops[0]
            if op0.kind == "imm":
                tgt = op0.imm & 0xFFFFFFFF
                if tgt in self.known_funcs and tgt != func_entry:
                    return [f"VM_MUSTTAIL return sub_{tgt:08X}(ctx);"]
                if tgt in func_blocks:
                    used_labels.add(tgt)
                    return [f"goto L_{tgt:08X};"]
                return [f"vm_icall(ctx, 0x{tgt:08X}u); return;"]
            sz = op0.size or 4
            expr = self._read_int(op0, sz)
            if block.jump_table and block.jump_table.get("targets"):
                lines = [f"{{ uint32_t _jt = (uint32_t)({expr}); switch (_jt) {{"]
                for tgt in block.jump_table["targets"]:
                    if tgt in self.known_funcs and tgt != func_entry:
                        lines.append(f"  case 0x{tgt:08X}u: VM_MUSTTAIL return sub_{tgt:08X}(ctx);")
                    elif tgt in func_blocks:
                        used_labels.add(tgt)
                        lines.append(f"  case 0x{tgt:08X}u: goto L_{tgt:08X};")
                    else:
                        lines.append(f"  case 0x{tgt:08X}u: vm_icall(ctx, 0x{tgt:08X}u); return;")
                lines.append("  default: vm_icall(ctx, _jt); return; } }")
                return lines
            return [f"vm_icall(ctx, (uint32_t)({expr})); return;"]

        if m.startswith("j") and m[1:] in _CC_EXPR:
            cond = _CC_EXPR[m[1:]]
            tgt = ops[0].imm & 0xFFFFFFFF
            action = self._emit_branch_target(tgt, func_entry, func_blocks, used_labels)
            return [f"if ({cond}) {action}"]

        if m == "jecxz":
            tgt = ops[0].imm & 0xFFFFFFFF
            action = self._emit_branch_target(tgt, func_entry, func_blocks, used_labels)
            return [f"if (ctx->ecx == 0u) {action}"]

        if m == "jcxz":
            tgt = ops[0].imm & 0xFFFFFFFF
            action = self._emit_branch_target(tgt, func_entry, func_blocks, used_labels)
            return [f"if (vm_lo16(ctx->ecx) == 0u) {action}"]

        if m in ("loop", "loope", "loopne"):
            tgt = ops[0].imm & 0xFFFFFFFF
            action = self._emit_branch_target(tgt, func_entry, func_blocks, used_labels)
            if m == "loop":
                return [f"if (--ctx->ecx != 0u) {action}"]
            if m == "loope":
                return [f"if (--ctx->ecx != 0u && ctx->zf) {action}"]
            return [f"if (--ctx->ecx != 0u && !ctx->zf) {action}"]

        # ---- Data movement & Stack ----
        if m == "mov":
            sz = self._infer_size(ops, 4)
            return [self._write_int(ops[0], self._read_int(ops[1], sz), sz)]

        if m == "movzx":
            dsz = ops[0].size or 4
            ssz = ops[1].size or 1
            return [self._write_int(ops[0], f"(uint32_t)({self._read_int(ops[1], ssz)})", dsz)]

        if m == "movsx":
            dsz = ops[0].size or 4
            ssz = ops[1].size or 1
            return [self._write_int(ops[0], f"(uint32_t)(int32_t)({_STYPE[ssz]})({self._read_int(ops[1], ssz)})", dsz)]

        if m == "lea":
            dsz = ops[0].size or 4
            return [self._write_int(ops[0], self._ea(ops[1]), dsz)]

        if m.startswith("cmov") and m[4:] in _CC_EXPR:
            cond = _CC_EXPR[m[4:]]
            sz = self._infer_size(ops, 4)
            return [f"if ({cond}) {{ {self._write_int(ops[0], self._read_int(ops[1], sz), sz)} }}"]

        if m.startswith("set") and m[3:] in _CC_EXPR:
            cond = _CC_EXPR[m[3:]]
            return [self._write_int(ops[0], f"(uint8_t)(({cond}) ? 1u : 0u)", 1)]

        if m == "push":
            op0 = ops[0]
            sz = op0.size or 4
            if sz == 2:
                val = self._read_int(op0, 2)
                return [f"{{ uint16_t _v = (uint16_t)({val}); ctx->esp -= 2u; vm_w16(ctx->esp, _v); }}"]
            val = self._read_int(op0, 4)
            return [f"vm_push32(ctx, (uint32_t)({val}));"]

        if m == "pop":
            op0 = ops[0]
            sz = op0.size or 4
            if sz == 2:
                if op0.kind == "mem":
                    return [f"{{ uint16_t _v = vm_r16(ctx->esp); ctx->esp += 2u; {self._write_int(op0, '_v', 2)} }}"]
                return [f"{{ uint16_t _v = vm_r16(ctx->esp); ctx->esp += 2u; {self._write_int(op0, '_v', 2)} }}"]
            # Pop updates ESP BEFORE calculating [esp+...] address per Intel spec!
            return [f"{{ uint32_t _v = vm_pop32(ctx); {self._write_int(op0, '_v', 4)} }}"]

        if m == "pushad":
            return [
                "{ uint32_t _sp = ctx->esp;"
                " vm_push32(ctx, ctx->eax); vm_push32(ctx, ctx->ecx);"
                " vm_push32(ctx, ctx->edx); vm_push32(ctx, ctx->ebx);"
                " vm_push32(ctx, _sp); vm_push32(ctx, ctx->ebp);"
                " vm_push32(ctx, ctx->esi); vm_push32(ctx, ctx->edi); }"
            ]

        if m == "popad":
            return [
                "{ ctx->edi = vm_pop32(ctx); ctx->esi = vm_pop32(ctx);"
                " ctx->ebp = vm_pop32(ctx); (void)vm_pop32(ctx);"
                " ctx->ebx = vm_pop32(ctx); ctx->edx = vm_pop32(ctx);"
                " ctx->ecx = vm_pop32(ctx); ctx->eax = vm_pop32(ctx); }"
            ]

        if m == "pushfd":
            return ["vm_push32(ctx, vm_eflags_pack(ctx));"]

        if m == "popfd":
            return ["vm_eflags_unpack(ctx, vm_pop32(ctx));"]

        if m == "leave":
            return ["ctx->esp = ctx->ebp; ctx->ebp = vm_pop32(ctx);"]

        if m == "enter":
            frame_sz = ops[0].imm & 0xFFFF
            return [f"vm_push32(ctx, ctx->ebp); ctx->ebp = ctx->esp; ctx->esp -= {frame_sz}u;"]

        if m == "cbw":
            return ["ctx->eax = vm_set_lo16(ctx->eax, (uint16_t)(int16_t)(int8_t)vm_lo8(ctx->eax));"]

        if m == "cwde":
            return ["ctx->eax = (uint32_t)(int32_t)(int16_t)vm_lo16(ctx->eax);"]

        if m == "cwd":
            return ["ctx->edx = vm_set_lo16(ctx->edx, ((int16_t)vm_lo16(ctx->eax) < 0) ? 0xFFFFu : 0u);"]

        if m == "cdq":
            return ["ctx->edx = ((int32_t)ctx->eax < 0) ? 0xFFFFFFFFu : 0u;"]

        if m == "xlatb":
            return ["ctx->eax = vm_set_lo8(ctx->eax, vm_r8(ctx->ebx + (uint32_t)vm_lo8(ctx->eax)));"]

        if m == "bswap":
            return [f"ctx->{ops[0].reg} = vm_bswap32(ctx->{ops[0].reg});"]

        if m == "xchg":
            sz = self._infer_size(ops, 4)
            ut = _UTYPE[sz]
            if ops[0].kind == "mem":
                return [
                    f"{{ uint32_t _ea = {self._ea(ops[0])}; {ut} _a = {self._mem_read('_ea', sz)}; "
                    f"{ut} _b = {self._read_int(ops[1], sz)}; "
                    f"{self._mem_write('_ea', '_b', sz)} {self._write_int(ops[1], '_a', sz)} }}"
                ]
            if ops[1].kind == "mem":
                return [
                    f"{{ uint32_t _ea = {self._ea(ops[1])}; {ut} _b = {self._mem_read('_ea', sz)}; "
                    f"{ut} _a = {self._read_int(ops[0], sz)}; "
                    f"{self._write_int(ops[0], '_b', sz)} {self._mem_write('_ea', '_a', sz)} }}"
                ]
            return [
                f"{{ {ut} _t = {self._read_int(ops[0], sz)}; "
                f"{self._write_int(ops[0], self._read_int(ops[1], sz), sz)} "
                f"{self._write_int(ops[1], '_t', sz)} }}"
            ]

        if m == "xadd":
            sz = self._infer_size(ops, 4)
            ut = _UTYPE[sz]
            lines = ["{"]
            ea_var = None
            if ops[0].kind == "mem":
                lines.append(f"uint32_t _ea = {self._ea(ops[0])};")
                ea_var = "_ea"
            lines.append(f"{ut} _a = {self._read_int(ops[0], sz, ea_var)};")
            lines.append(f"{ut} _b = {self._read_int(ops[1], sz)};")
            lines.append(f"{ut} _r = ({ut})(_a + _b);")
            lines.append(self._write_int(ops[1], "_a", sz))
            lines.append(self._write_int(ops[0], "_r", sz, ea_var))
            self._emit_add_flags(lines, "_a", "_b", "_r", sz, live)
            lines.append("}")
            return [" ".join(lines)]

        if m == "cmpxchg":
            sz = self._infer_size(ops, 4)
            ut = _UTYPE[sz]
            acc_read = {1: "vm_lo8(ctx->eax)", 2: "vm_lo16(ctx->eax)", 4: "ctx->eax"}[sz]
            acc_write = {
                1: "ctx->eax = vm_set_lo8(ctx->eax, _d);",
                2: "ctx->eax = vm_set_lo16(ctx->eax, _d);",
                4: "ctx->eax = _d;",
            }[sz]
            lines = ["{"]
            ea_var = None
            if ops[0].kind == "mem":
                lines.append(f"uint32_t _ea = {self._ea(ops[0])};")
                ea_var = "_ea"
            lines.append(f"{ut} _acc = {acc_read};")
            lines.append(f"{ut} _d = {self._read_int(ops[0], sz, ea_var)};")
            lines.append(f"{ut} _s = {self._read_int(ops[1], sz)};")
            if live & ~FLAG_CF:
                lines.append(f"{ut} _r = ({ut})(_acc - _d);")
            self._emit_sub_flags(lines, "_acc", "_d", "_r", sz, live)
            lines.append(f"if (_acc == _d) {{ {self._write_int(ops[0], '_s', sz, ea_var)} }} else {{ {acc_write} }}")
            lines.append("}")
            return [" ".join(lines)]

        if m == "cmpxchg8b":
            return [
                f"{{ uint32_t _ea = {self._ea(ops[0])}; uint64_t _m = vm_r64(_ea); "
                f"uint64_t _acc = ((uint64_t)ctx->edx << 32) | (uint64_t)ctx->eax; "
                f"if (_acc == _m) {{ vm_w64(_ea, ((uint64_t)ctx->ecx << 32) | (uint64_t)ctx->ebx); ctx->zf = 1u; }} "
                f"else {{ ctx->eax = (uint32_t)_m; ctx->edx = (uint32_t)(_m >> 32); ctx->zf = 0u; }} }}"
            ]

        # ---- Flag ops ----
        if m == "clc":
            return ["ctx->cf = 0u;"]
        if m == "stc":
            return ["ctx->cf = 1u;"]
        if m == "cmc":
            return ["ctx->cf ^= 1u;"]
        if m == "cld":
            return ["ctx->df = 0u;"]
        if m == "std":
            return ["ctx->df = 1u;"]
        if m == "sahf":
            return [
                "{ uint8_t _ah = vm_hi8(ctx->eax); "
                "ctx->cf = _ah & 1u; ctx->pf = (_ah >> 2) & 1u; "
                "ctx->af = (_ah >> 4) & 1u; ctx->zf = (_ah >> 6) & 1u; "
                "ctx->sf = (_ah >> 7) & 1u; }"
            ]
        if m == "lahf":
            return [
                "{ uint8_t _ah = (uint8_t)(0x02u | (ctx->cf & 1u) | ((ctx->pf & 1u) << 2) | "
                "((ctx->af & 1u) << 4) | ((ctx->zf & 1u) << 6) | ((ctx->sf & 1u) << 7)); "
                "ctx->eax = vm_set_hi8(ctx->eax, _ah); }"
            ]

        # ---- Integer ALU ----
        if m in ("add", "sub", "cmp"):
            if m == "cmp" and not live:
                return []
            sz = self._infer_size(ops, 4)
            ut = _UTYPE[sz]
            lines = ["{"]
            ea_var = None
            if m != "cmp" and ops[0].kind == "mem":
                lines.append(f"uint32_t _ea = {self._ea(ops[0])};")
                ea_var = "_ea"
            lines.append(f"{ut} _a = {self._read_int(ops[0], sz, ea_var)};")
            lines.append(f"{ut} _b = {self._read_int(ops[1], sz)};")
            if m == "add":
                lines.append(f"{ut} _r = ({ut})(_a + _b);")
                lines.append(self._write_int(ops[0], "_r", sz, ea_var))
                self._emit_add_flags(lines, "_a", "_b", "_r", sz, live)
            else:
                if m == "sub" or (live & ~FLAG_CF):
                    lines.append(f"{ut} _r = ({ut})(_a - _b);")
                if m == "sub":
                    lines.append(self._write_int(ops[0], "_r", sz, ea_var))
                self._emit_sub_flags(lines, "_a", "_b", "_r", sz, live)
            lines.append("}")
            return [" ".join(lines)]

        if m in ("adc", "sbb"):
            sz = self._infer_size(ops, 4)
            ut = _UTYPE[sz]
            lines = ["{"]
            ea_var = None
            if ops[0].kind == "mem":
                lines.append(f"uint32_t _ea = {self._ea(ops[0])};")
                ea_var = "_ea"
            lines.append(f"{ut} _a = {self._read_int(ops[0], sz, ea_var)};")
            lines.append(f"{ut} _b = {self._read_int(ops[1], sz)};")
            lines.append("uint64_t _c = (uint64_t)ctx->cf;")
            if m == "adc":
                lines.append("uint64_t _w = (uint64_t)_a + (uint64_t)_b + _c;")
                lines.append(f"{ut} _r = ({ut})_w;")
                lines.append(self._write_int(ops[0], "_r", sz, ea_var))
                if live & FLAG_CF:
                    lines.append(f"ctx->cf = (_w > {_UMASK[sz]});")
                if live & FLAG_OF:
                    lines.append(f"ctx->of = (uint8_t)((((~(_a ^ _b)) & (_a ^ _r)) >> {_SBIT[sz]}) & 1u);")
                if live & FLAG_AF:
                    lines.append("ctx->af = (uint8_t)(((_a ^ _b ^ _r) >> 4) & 1u);")
                self._emit_zsp(lines, "_r", sz, live)
            else:
                lines.append("uint64_t _sub = (uint64_t)_b + _c;")
                lines.append(f"{ut} _r = ({ut})((uint64_t)_a - _sub);")
                lines.append(self._write_int(ops[0], "_r", sz, ea_var))
                if live & FLAG_CF:
                    lines.append("ctx->cf = ((uint64_t)_a < _sub);")
                if live & FLAG_OF:
                    lines.append(f"ctx->of = (uint8_t)((((_a ^ _b) & (_a ^ _r)) >> {_SBIT[sz]}) & 1u);")
                if live & FLAG_AF:
                    lines.append("ctx->af = (uint8_t)(((_a ^ _b ^ _r) >> 4) & 1u);")
                self._emit_zsp(lines, "_r", sz, live)
            lines.append("}")
            return [" ".join(lines)]

        if m in ("and", "or", "xor", "test"):
            if m == "test":
                if not live:
                    return []
                if not (live & (FLAG_ZF | FLAG_SF | FLAG_PF)):
                    fl_only: List[str] = []
                    self._emit_logic_flags(fl_only, "0u", 4, live)
                    return [" ".join(fl_only)]
            sz = self._infer_size(ops, 4)
            ut = _UTYPE[sz]
            # Fast idiom: xor reg, reg
            if m == "xor" and ops[0] == ops[1] and ops[0].kind == "reg":
                lines = [self._write_int(ops[0], "0u", sz)]
                if live & FLAG_CF:
                    lines.append("ctx->cf = 0u;")
                if live & FLAG_OF:
                    lines.append("ctx->of = 0u;")
                if live & FLAG_AF:
                    lines.append("ctx->af = 0u;")
                if live & FLAG_SF:
                    lines.append("ctx->sf = 0u;")
                if live & FLAG_ZF:
                    lines.append("ctx->zf = 1u;")
                if live & FLAG_PF:
                    lines.append("ctx->pf = 1u;")
                return [" ".join(lines)]
            c_op = {"and": "&", "test": "&", "or": "|", "xor": "^"}[m]
            lines = ["{"]
            ea_var = None
            if m != "test" and ops[0].kind == "mem":
                lines.append(f"uint32_t _ea = {self._ea(ops[0])};")
                ea_var = "_ea"
            lines.append(f"{ut} _a = {self._read_int(ops[0], sz, ea_var)};")
            lines.append(f"{ut} _b = {self._read_int(ops[1], sz)};")
            lines.append(f"{ut} _r = ({ut})(_a {c_op} _b);")
            if m != "test":
                lines.append(self._write_int(ops[0], "_r", sz, ea_var))
            self._emit_logic_flags(lines, "_r", sz, live)
            lines.append("}")
            return [" ".join(lines)]

        if m in ("inc", "dec"):
            sz = self._infer_size(ops, 4)
            ut = _UTYPE[sz]
            lines = ["{"]
            ea_var = None
            if ops[0].kind == "mem":
                lines.append(f"uint32_t _ea = {self._ea(ops[0])};")
                ea_var = "_ea"
            lines.append(f"{ut} _a = {self._read_int(ops[0], sz, ea_var)};")
            if m == "inc":
                lines.append(f"{ut} _r = ({ut})(_a + 1u);")
                lines.append(self._write_int(ops[0], "_r", sz, ea_var))
                if live & FLAG_OF:
                    lines.append(f"ctx->of = (_r == {_SMASK[sz]});")
                if live & FLAG_AF:
                    lines.append("ctx->af = ((_r & 0xFu) == 0u);")
            else:
                lines.append(f"{ut} _r = ({ut})(_a - 1u);")
                lines.append(self._write_int(ops[0], "_r", sz, ea_var))
                if live & FLAG_OF:
                    lines.append(f"ctx->of = (_a == {_SMASK[sz]});")
                if live & FLAG_AF:
                    lines.append("ctx->af = ((_a & 0xFu) == 0u);")
            self._emit_zsp(lines, "_r", sz, live)
            lines.append("}")
            return [" ".join(lines)]

        if m == "neg":
            sz = self._infer_size(ops, 4)
            ut = _UTYPE[sz]
            lines = ["{"]
            ea_var = None
            if ops[0].kind == "mem":
                lines.append(f"uint32_t _ea = {self._ea(ops[0])};")
                ea_var = "_ea"
            lines.append(f"{ut} _a = {self._read_int(ops[0], sz, ea_var)};")
            lines.append(f"{ut} _r = ({ut})(0u - _a);")
            lines.append(self._write_int(ops[0], "_r", sz, ea_var))
            if live & FLAG_CF:
                lines.append("ctx->cf = (_a != 0u);")
            if live & FLAG_OF:
                lines.append(f"ctx->of = (_a == {_SMASK[sz]});")
            if live & FLAG_AF:
                lines.append("ctx->af = ((_a & 0xFu) != 0u);")
            self._emit_zsp(lines, "_r", sz, live)
            lines.append("}")
            return [" ".join(lines)]

        if m == "not":
            sz = self._infer_size(ops, 4)
            ut = _UTYPE[sz]
            if ops[0].kind == "mem":
                rd = self._mem_read("_ea", sz)
                wr = self._mem_write("_ea", f"({ut})(~{rd})", sz)
                return [f"{{ uint32_t _ea = {self._ea(ops[0])}; {wr} }}"]
            return [self._write_int(ops[0], f"({ut})(~{self._read_int(ops[0], sz)})", sz)]

        # ---- Multiply / Divide ----
        if m == "mul":
            sz = self._infer_size(ops, 4)
            if sz == 1:
                lines = [
                    f"{{ uint16_t _p = (uint16_t)vm_lo8(ctx->eax) * (uint16_t){self._read_int(ops[0], 1)};",
                    "ctx->eax = vm_set_lo16(ctx->eax, _p);",
                ]
                if live & (FLAG_CF | FLAG_OF):
                    lines.append("ctx->cf = ctx->of = ((_p >> 8) != 0u);")
                lines.append("}")
                return [" ".join(lines)]
            if sz == 2:
                lines = [
                    f"{{ uint32_t _p = (uint32_t)vm_lo16(ctx->eax) * (uint32_t){self._read_int(ops[0], 2)};",
                    "ctx->eax = vm_set_lo16(ctx->eax, (uint16_t)_p);",
                    "ctx->edx = vm_set_lo16(ctx->edx, (uint16_t)(_p >> 16));",
                ]
                if live & (FLAG_CF | FLAG_OF):
                    lines.append("ctx->cf = ctx->of = ((_p >> 16) != 0u);")
                lines.append("}")
                return [" ".join(lines)]
            lines = [
                f"{{ uint64_t _p = (uint64_t)ctx->eax * (uint64_t){self._read_int(ops[0], 4)};",
                "ctx->eax = (uint32_t)_p; ctx->edx = (uint32_t)(_p >> 32);",
            ]
            if live & (FLAG_CF | FLAG_OF):
                lines.append("ctx->cf = ctx->of = ((_p >> 32) != 0ull);")
            lines.append("}")
            return [" ".join(lines)]

        if m == "imul":
            if len(ops) == 1:
                sz = self._infer_size(ops, 4)
                if sz == 1:
                    lines = [
                        f"{{ int16_t _p = (int16_t)(int8_t)vm_lo8(ctx->eax) * (int16_t)(int8_t){self._read_int(ops[0], 1)};",
                        "ctx->eax = vm_set_lo16(ctx->eax, (uint16_t)_p);",
                    ]
                    if live & (FLAG_CF | FLAG_OF):
                        lines.append("ctx->cf = ctx->of = (_p != (int16_t)(int8_t)_p);")
                    lines.append("}")
                    return [" ".join(lines)]
                if sz == 2:
                    lines = [
                        f"{{ int32_t _p = (int32_t)(int16_t)vm_lo16(ctx->eax) * (int32_t)(int16_t){self._read_int(ops[0], 2)};",
                        "ctx->eax = vm_set_lo16(ctx->eax, (uint16_t)_p);",
                        "ctx->edx = vm_set_lo16(ctx->edx, (uint16_t)((uint32_t)_p >> 16));",
                    ]
                    if live & (FLAG_CF | FLAG_OF):
                        lines.append("ctx->cf = ctx->of = (_p != (int32_t)(int16_t)_p);")
                    lines.append("}")
                    return [" ".join(lines)]
                lines = [
                    f"{{ int64_t _p = (int64_t)(int32_t)ctx->eax * (int64_t)(int32_t){self._read_int(ops[0], 4)};",
                    "ctx->eax = (uint32_t)_p; ctx->edx = (uint32_t)((uint64_t)_p >> 32);",
                ]
                if live & (FLAG_CF | FLAG_OF):
                    lines.append("ctx->cf = ctx->of = (_p != (int64_t)(int32_t)_p);")
                lines.append("}")
                return [" ".join(lines)]
            sz = ops[0].size or 4
            st = _STYPE[sz]
            ut = _UTYPE[sz]
            if len(ops) == 2:
                a_expr = self._read_int(ops[0], sz)
                b_expr = self._read_int(ops[1], sz)
            else:
                a_expr = self._read_int(ops[1], sz)
                b_expr = self._read_int(ops[2], sz)
            lines = [
                f"{{ int64_t _p = (int64_t)({st}){a_expr} * (int64_t)({st}){b_expr};",
                f"{st} _r = ({st})_p;",
                self._write_int(ops[0], f"({ut})_r", sz),
            ]
            if live & (FLAG_CF | FLAG_OF):
                lines.append("ctx->cf = ctx->of = (_p != (int64_t)_r);")
            lines.append("}")
            return [" ".join(lines)]

        if m == "div":
            sz = self._infer_size(ops, 4)
            return [f"vm_div{sz * 8}(ctx, {self._read_int(ops[0], sz)});"]

        if m == "idiv":
            sz = self._infer_size(ops, 4)
            return [f"vm_idiv{sz * 8}(ctx, ({_STYPE[sz]}){self._read_int(ops[0], sz)});"]

        # ---- Shifts & Rotates ----
        if m in ("shl", "shr", "sar"):
            sz = self._infer_size(ops[:1], 4)
            ut = _UTYPE[sz]
            st = _STYPE[sz]
            cnt_expr = "1u" if len(ops) == 1 else f"(uint8_t)({self._read_int(ops[1], 1)} & 31u)"
            lines = ["{"]
            ea_var = None
            if ops[0].kind == "mem":
                lines.append(f"uint32_t _ea = {self._ea(ops[0])};")
                ea_var = "_ea"
            lines.append(f"uint8_t _c = {cnt_expr};")
            lines.append("if (_c != 0u) {")
            lines.append(f"{ut} _a = {self._read_int(ops[0], sz, ea_var)};")
            if m == "shl":
                lines.append(f"{ut} _r = ({ut})((uint64_t)_a << _c);")
                lines.append(self._write_int(ops[0], "_r", sz, ea_var))
                if live & (FLAG_CF | FLAG_OF):
                    lines.append(f"uint8_t _cf = (uint8_t)((((uint64_t)_a << (_c - 1u)) >> {_SBIT[sz]}) & 1u);")
                    if live & FLAG_CF:
                        lines.append("ctx->cf = _cf;")
                    if live & FLAG_OF:
                        lines.append(f"ctx->of = (uint8_t)(((_r >> {_SBIT[sz]}) ^ _cf) & 1u);")
                self._emit_zsp(lines, "_r", sz, live)
            elif m == "shr":
                lines.append(f"{ut} _r = ({ut})((uint32_t)_a >> _c);")
                lines.append(self._write_int(ops[0], "_r", sz, ea_var))
                if live & FLAG_CF:
                    lines.append("ctx->cf = (uint8_t)(((uint32_t)_a >> (_c - 1u)) & 1u);")
                if live & FLAG_OF:
                    lines.append(f"ctx->of = (uint8_t)((_a >> {_SBIT[sz]}) & 1u);")
                self._emit_zsp(lines, "_r", sz, live)
            else:  # sar
                lines.append(f"int64_t _sa = (int64_t)({st})_a;")
                lines.append(f"uint64_t _ua = (_sa < 0) ? ~((~(uint64_t)_sa) >> _c) : ((uint64_t)_sa >> _c);")
                lines.append(f"{ut} _r = ({ut})_ua;")
                lines.append(self._write_int(ops[0], "_r", sz, ea_var))
                if live & FLAG_CF:
                    lines.append("uint64_t _um1 = (_sa < 0) ? ~((~(uint64_t)_sa) >> (_c - 1u)) : ((uint64_t)_sa >> (_c - 1u));")
                    lines.append("ctx->cf = (uint8_t)(_um1 & 1u);")
                if live & FLAG_OF:
                    lines.append("ctx->of = 0u;")
                self._emit_zsp(lines, "_r", sz, live)
            lines.append("} }")
            return [" ".join(lines)]

        if m in ("rol", "ror", "rcl", "rcr"):
            sz = self._infer_size(ops[:1], 4)
            cnt_expr = "1u" if len(ops) == 1 else f"(uint8_t){self._read_int(ops[1], 1)}"
            sf = "true" if (live & (FLAG_CF | FLAG_OF)) else "false"
            if ops[0].kind == "mem":
                return [
                    f"{{ uint32_t _ea = {self._ea(ops[0])}; "
                    f"{_UTYPE[sz]} _r = vm_{m}{sz * 8}(ctx, {self._mem_read('_ea', sz)}, {cnt_expr}, {sf}); "
                    f"{self._mem_write('_ea', '_r', sz)} }}"
                ]
            return [
                self._write_int(
                    ops[0],
                    f"vm_{m}{sz * 8}(ctx, {self._read_int(ops[0], sz)}, {cnt_expr}, {sf})",
                    sz,
                )
            ]

        if m in ("shld", "shrd"):
            sz = self._infer_size(ops[:2], 4)
            cnt_expr = f"(uint8_t){self._read_int(ops[2], 1)}"
            sf = "true" if live else "false"
            if ops[0].kind == "mem":
                return [
                    f"{{ uint32_t _ea = {self._ea(ops[0])}; "
                    f"{_UTYPE[sz]} _r = vm_{m}{sz * 8}(ctx, {self._mem_read('_ea', sz)}, {self._read_int(ops[1], sz)}, {cnt_expr}, {sf}); "
                    f"{self._mem_write('_ea', '_r', sz)} }}"
                ]
            return [
                self._write_int(
                    ops[0],
                    f"vm_{m}{sz * 8}(ctx, {self._read_int(ops[0], sz)}, {self._read_int(ops[1], sz)}, {cnt_expr}, {sf})",
                    sz,
                )
            ]

        # ---- Bit manipulation ----
        if m in ("bt", "bts", "btr", "btc"):
            sz = self._infer_size(ops[:1], 4)
            bits = sz * 8
            ut = _UTYPE[sz]
            if ops[0].kind == "reg":
                b_expr = f"((uint32_t)({self._read_int(ops[1], sz)}) & {bits - 1}u)"
                lines = [
                    f"{{ {ut} _v = {self._read_int(ops[0], sz)}; uint32_t _b = {b_expr};",
                    "ctx->cf = (uint8_t)((_v >> _b) & 1u);",
                ]
                if m == "bts":
                    lines.append(self._write_int(ops[0], f"({ut})(_v | (({ut})1u << _b))", sz))
                elif m == "btr":
                    lines.append(self._write_int(ops[0], f"({ut})(_v & ~(({ut})1u << _b))", sz))
                elif m == "btc":
                    lines.append(self._write_int(ops[0], f"({ut})(_v ^ (({ut})1u << _b))", sz))
                lines.append("}")
                return [" ".join(lines)]
            # Memory operand
            if ops[1].kind == "imm":
                lines = [
                    f"{{ uint32_t _ea = {self._ea(ops[0])}; uint32_t _b = {ops[1].imm & (bits - 1)}u;",
                    f"{ut} _v = {self._mem_read('_ea', sz)};",
                    "ctx->cf = (uint8_t)((_v >> _b) & 1u);",
                ]
            else:
                lines = [
                    f"{{ int32_t _bo = (int32_t)({_STYPE[sz]}){self._read_int(ops[1], sz)};",
                    f"int32_t _wo = (_bo >= 0) ? (_bo / {bits}) : -((-_bo + {bits - 1}) / {bits});",
                    f"uint32_t _ea = {self._ea(ops[0])} + (uint32_t)(_wo * {sz});",
                    f"uint32_t _b = (uint32_t)(_bo - _wo * {bits});",
                    f"{ut} _v = {self._mem_read('_ea', sz)};",
                    "ctx->cf = (uint8_t)((_v >> _b) & 1u);",
                ]
            if m == "bts":
                lines.append(self._mem_write("_ea", f"({ut})(_v | (({ut})1u << _b))", sz))
            elif m == "btr":
                lines.append(self._mem_write("_ea", f"({ut})(_v & ~(({ut})1u << _b))", sz))
            elif m == "btc":
                lines.append(self._mem_write("_ea", f"({ut})(_v ^ (({ut})1u << _b))", sz))
            lines.append("}")
            return [" ".join(lines)]

        if m in ("bsf", "bsr"):
            sz = self._infer_size(ops, 4)
            return [
                self._write_int(
                    ops[0],
                    f"vm_{m}{sz * 8}(ctx, {self._read_int(ops[0], sz)}, {self._read_int(ops[1], sz)})",
                    sz,
                )
            ]

        # ---- String operations ----
        if m in ("movsb", "movsw", "movsd_str"):
            sz = {"movsb": 1, "movsw": 2, "movsd_str": 4}[m]
            body = f"{self._mem_write('ctx->edi', self._mem_read('ctx->esi', sz), sz)} ctx->esi += _st; ctx->edi += _st;"
            if ins.prefix in ("rep", "repe", "repne"):
                return [f"{{ uint32_t _st = ctx->df ? (uint32_t)-{sz} : {sz}u; while (ctx->ecx) {{ {body} ctx->ecx--; }} }}"]
            return [f"{{ uint32_t _st = ctx->df ? (uint32_t)-{sz} : {sz}u; {body} }}"]

        if m in ("stosb", "stosw", "stosd"):
            sz = {"stosb": 1, "stosw": 2, "stosd": 4}[m]
            val = {1: "vm_lo8(ctx->eax)", 2: "vm_lo16(ctx->eax)", 4: "ctx->eax"}[sz]
            body = f"{self._mem_write('ctx->edi', val, sz)} ctx->edi += _st;"
            if ins.prefix in ("rep", "repe", "repne"):
                return [f"{{ uint32_t _st = ctx->df ? (uint32_t)-{sz} : {sz}u; while (ctx->ecx) {{ {body} ctx->ecx--; }} }}"]
            return [f"{{ uint32_t _st = ctx->df ? (uint32_t)-{sz} : {sz}u; {body} }}"]

        if m in ("lodsb", "lodsw", "lodsd"):
            sz = {"lodsb": 1, "lodsw": 2, "lodsd": 4}[m]
            wr = {
                1: "ctx->eax = vm_set_lo8(ctx->eax, vm_r8(ctx->esi));",
                2: "ctx->eax = vm_set_lo16(ctx->eax, vm_r16(ctx->esi));",
                4: "ctx->eax = vm_r32(ctx->esi);",
            }[sz]
            body = f"{wr} ctx->esi += _st;"
            if ins.prefix in ("rep", "repe", "repne"):
                return [f"{{ uint32_t _st = ctx->df ? (uint32_t)-{sz} : {sz}u; while (ctx->ecx) {{ {body} ctx->ecx--; }} }}"]
            return [f"{{ uint32_t _st = ctx->df ? (uint32_t)-{sz} : {sz}u; {body} }}"]

        if m in ("cmpsb", "cmpsw", "cmpsd_str"):
            sz = {"cmpsb": 1, "cmpsw": 2, "cmpsd_str": 4}[m]
            ut = _UTYPE[sz]
            fl: List[str] = []
            # If prefixed, ZF is needed for the loop termination itself!
            eff_live = (live | FLAG_ZF) if ins.prefix else live
            self._emit_sub_flags(fl, "_a", "_b", "_r", sz, eff_live)
            if eff_live:
                r_decl = f"{ut} _r = ({ut})(_a - _b); " if (eff_live & ~FLAG_CF) else ""
                step_code = (
                    f"{ut} _a = {self._mem_read('ctx->esi', sz)}; {ut} _b = {self._mem_read('ctx->edi', sz)}; "
                    f"{r_decl}{' '.join(fl)} ctx->esi += _st; ctx->edi += _st;"
                )
            else:
                step_code = "ctx->esi += _st; ctx->edi += _st;"
            if ins.prefix in ("rep", "repe"):
                return [f"{{ uint32_t _st = ctx->df ? (uint32_t)-{sz} : {sz}u; while (ctx->ecx) {{ {step_code} ctx->ecx--; if (!ctx->zf) break; }} }}"]
            if ins.prefix == "repne":
                return [f"{{ uint32_t _st = ctx->df ? (uint32_t)-{sz} : {sz}u; while (ctx->ecx) {{ {step_code} ctx->ecx--; if (ctx->zf) break; }} }}"]
            return [f"{{ uint32_t _st = ctx->df ? (uint32_t)-{sz} : {sz}u; {step_code} }}"]

        if m in ("scasb", "scasw", "scasd"):
            sz = {"scasb": 1, "scasw": 2, "scasd": 4}[m]
            ut = _UTYPE[sz]
            acc = {1: "vm_lo8(ctx->eax)", 2: "vm_lo16(ctx->eax)", 4: "ctx->eax"}[sz]
            fl = []
            eff_live = (live | FLAG_ZF) if ins.prefix else live
            self._emit_sub_flags(fl, "_a", "_b", "_r", sz, eff_live)
            if eff_live:
                r_decl = f"{ut} _r = ({ut})(_a - _b); " if (eff_live & ~FLAG_CF) else ""
                step_code = (
                    f"{ut} _a = {acc}; {ut} _b = {self._mem_read('ctx->edi', sz)}; "
                    f"{r_decl}{' '.join(fl)} ctx->edi += _st;"
                )
            else:
                step_code = "ctx->edi += _st;"
            if ins.prefix in ("rep", "repe"):
                return [f"{{ uint32_t _st = ctx->df ? (uint32_t)-{sz} : {sz}u; while (ctx->ecx) {{ {step_code} ctx->ecx--; if (!ctx->zf) break; }} }}"]
            if ins.prefix == "repne":
                return [f"{{ uint32_t _st = ctx->df ? (uint32_t)-{sz} : {sz}u; while (ctx->ecx) {{ {step_code} ctx->ecx--; if (ctx->zf) break; }} }}"]
            return [f"{{ uint32_t _st = ctx->df ? (uint32_t)-{sz} : {sz}u; {step_code} }}"]

        # ---- System ----
        if m == "cpuid":
            return ["vm_cpuid(ctx);"]
        if m == "rdtsc":
            return ["vm_rdtsc(ctx);"]

        # ---- x87 FPU ----
        x87_res = self._try_emit_x87(m, ops)
        if x87_res is not None:
            return x87_res

        # ---- MMX / SSE / SSE2 ----
        simd_res = self._try_emit_simd(m, ops)
        if simd_res is not None:
            return simd_res

        # Unhandled fallback!
        self.stats.unhandled[m] += 1
        return [f"vm_panic(\"unhandled insn {m} at 0x{ins.va:08X}\");"]

    # ------------------------------------------------------------------
    # x87 FPU translator
    # ------------------------------------------------------------------
    def _try_emit_x87(self, m: str, ops: Tuple[Operand, ...]) -> Optional[List[str]]:
        if m in _X87_CONSTS:
            return [f"vm_fpu_push(ctx, {_X87_CONSTS[m]});"]

        if m == "fld":
            op0 = ops[0]
            if op0.kind == "reg":
                return [f"{{ double _v = vm_fpu_get(ctx, {op0.reg_index}); vm_fpu_push(ctx, _v); }}"]
            ea = self._ea(op0)
            if op0.size == 4:
                return [f"vm_fpu_push(ctx, (double)vm_rf32({ea}));"]
            if op0.size == 8:
                return [f"vm_fpu_push(ctx, vm_rf64({ea}));"]
            if op0.size == 10:
                return [f"vm_fpu_push(ctx, vm_rf80({ea}));"]
            return [f"vm_fpu_push(ctx, vm_rf64({ea}));"]

        if m == "fild":
            op0 = ops[0]
            ea = self._ea(op0)
            if op0.size == 2:
                return [f"vm_fpu_push(ctx, (double)(int16_t)vm_r16({ea}));"]
            if op0.size == 8:
                return [f"vm_fpu_push(ctx, (double)(int64_t)vm_r64({ea}));"]
            return [f"vm_fpu_push(ctx, (double)(int32_t)vm_r32({ea}));"]

        if m in ("fst", "fstp"):
            pop = (m == "fstp")
            op0 = ops[0]
            if op0.kind == "reg":
                if pop and op0.reg_index == 0:
                    return ["(void)vm_fpu_pop(ctx);"]
                if pop:
                    return [f"{{ double _v = vm_fpu_get(ctx, 0); vm_fpu_set(ctx, {op0.reg_index}, _v); (void)vm_fpu_pop(ctx); }}"]
                return [f"vm_fpu_set(ctx, {op0.reg_index}, vm_fpu_get(ctx, 0));"]
            ea = self._ea(op0)
            val = "vm_fpu_pop(ctx)" if pop else "vm_fpu_get(ctx, 0)"
            if op0.size == 4:
                return [f"vm_wf32({ea}, (float){val});"]
            if op0.size == 10:
                return [f"vm_wf80({ea}, {val});"]
            return [f"vm_wf64({ea}, {val});"]

        if m in ("fist", "fistp", "fisttp"):
            pop = (m != "fist")
            trunc = (m == "fisttp")
            op0 = ops[0]
            ea = self._ea(op0)
            val = "vm_fpu_pop(ctx)" if pop else "vm_fpu_get(ctx, 0)"
            fn = "vm_fpu_trunc" if trunc else "vm_fpu_round"
            if op0.size == 2:
                call = f"{fn}_i16({val})" if trunc else f"{fn}_i16(ctx, {val})"
                return [f"vm_w16({ea}, (uint16_t){call});"]
            if op0.size == 8:
                call = f"{fn}_i64({val})" if trunc else f"{fn}_i64(ctx, {val})"
                return [f"vm_w64({ea}, (uint64_t){call});"]
            call = f"{fn}_i32({val})" if trunc else f"{fn}_i32(ctx, {val})"
            return [f"vm_w32({ea}, (uint32_t){call});"]

        # x87 arithmetic
        if m in (
            "fadd", "faddp", "fiadd",
            "fsub", "fsubp", "fsubr", "fsubrp", "fisub", "fisubr",
            "fmul", "fmulp", "fimul",
            "fdiv", "fdivp", "fdivr", "fdivrp", "fidiv", "fidivr",
        ):
            is_int = m.startswith("fi")
            pop = m.endswith("p")
            rev = m.endswith("r") or m.endswith("rp")
            if "add" in m:
                cop = "+"
            elif "sub" in m:
                cop = "-"
            elif "mul" in m:
                cop = "*"
            else:
                cop = "/"

            if is_int:
                op0 = ops[0]
                ea = self._ea(op0)
                rhs = f"(double)(int16_t)vm_r16({ea})" if op0.size == 2 else f"(double)(int32_t)vm_r32({ea})"
                expr = f"({rhs} {cop} vm_fpu_get(ctx, 0))" if rev else f"(vm_fpu_get(ctx, 0) {cop} {rhs})"
                return [f"vm_fpu_set(ctx, 0, {expr});"]

            if ops and ops[0].kind == "mem":
                op0 = ops[0]
                ea = self._ea(op0)
                rhs = f"(double)vm_rf32({ea})" if op0.size == 4 else f"vm_rf64({ea})"
                expr = f"({rhs} {cop} vm_fpu_get(ctx, 0))" if rev else f"(vm_fpu_get(ctx, 0) {cop} {rhs})"
                return [f"vm_fpu_set(ctx, 0, {expr});"]

            # Register form (Capstone Intel syntax):
            # - 0 ops (e.g. faddp): dst = st(1), src = st(0), pop
            # - 1 op st(i): if pop -> dst = st(i), src = st(0); else -> dst = st(0), src = st(i)
            # - 2 ops st(d), st(s): dst = st(d), src = st(s)
            if len(ops) == 0:
                dst_i, src_i = 1, 0
            elif len(ops) == 1:
                if pop:
                    dst_i, src_i = ops[0].reg_index, 0
                else:
                    dst_i, src_i = 0, ops[0].reg_index
            else:
                dst_i, src_i = ops[0].reg_index, ops[1].reg_index

            expr = (
                f"(vm_fpu_get(ctx, {src_i}) {cop} vm_fpu_get(ctx, {dst_i}))"
                if rev
                else f"(vm_fpu_get(ctx, {dst_i}) {cop} vm_fpu_get(ctx, {src_i}))"
            )
            if pop:
                return [f"{{ double _r = {expr}; vm_fpu_set(ctx, {dst_i}, _r); (void)vm_fpu_pop(ctx); }}"]
            return [f"vm_fpu_set(ctx, {dst_i}, {expr});"]

        if m == "fchs":
            return ["vm_fpu_set(ctx, 0, -vm_fpu_get(ctx, 0));"]
        if m == "fabs":
            return ["vm_fpu_set(ctx, 0, fabs(vm_fpu_get(ctx, 0)));"]
        if m == "fsqrt":
            return ["vm_fpu_set(ctx, 0, sqrt(vm_fpu_get(ctx, 0)));"]
        if m == "fsin":
            return ["vm_fpu_set(ctx, 0, sin(vm_fpu_get(ctx, 0)));"]
        if m == "fcos":
            return ["vm_fpu_set(ctx, 0, cos(vm_fpu_get(ctx, 0)));"]
        if m == "fsincos":
            return ["{ double _x = vm_fpu_get(ctx, 0); vm_fpu_set(ctx, 0, sin(_x)); vm_fpu_push(ctx, cos(_x)); }"]
        if m == "fptan":
            return ["{ double _x = vm_fpu_get(ctx, 0); vm_fpu_set(ctx, 0, tan(_x)); vm_fpu_push(ctx, 1.0); ctx->fpu_sw &= (uint16_t)~0x0400u; }"]
        if m == "fpatan":
            return ["{ double _x = vm_fpu_pop(ctx); vm_fpu_set(ctx, 0, atan2(vm_fpu_get(ctx, 0), _x)); }"]
        if m == "f2xm1":
            return ["vm_fpu_set(ctx, 0, vm_fpu_f2xm1(vm_fpu_get(ctx, 0)));"]
        if m == "fyl2x":
            return ["{ double _x = vm_fpu_pop(ctx); vm_fpu_set(ctx, 0, vm_fpu_fyl2x(vm_fpu_get(ctx, 0), _x)); }"]
        if m == "fyl2xp1":
            return ["{ double _x = vm_fpu_pop(ctx); vm_fpu_set(ctx, 0, vm_fpu_fyl2x(vm_fpu_get(ctx, 0), _x + 1.0)); }"]
        if m == "fscale":
            return ["vm_fpu_set(ctx, 0, vm_fpu_fscale(vm_fpu_get(ctx, 0), vm_fpu_get(ctx, 1)));"]
        if m == "frndint":
            return ["vm_fpu_set(ctx, 0, vm_fpu_rndint(ctx, vm_fpu_get(ctx, 0)));"]
        if m == "fprem":
            return ["vm_fpu_fprem_op(ctx, false);"]
        if m == "fprem1":
            return ["vm_fpu_fprem_op(ctx, true);"]
        if m == "fxch":
            idx = ops[0].reg_index if ops else 1
            if idx == 0:
                return []
            return [f"{{ double _t = vm_fpu_get(ctx, 0); vm_fpu_set(ctx, 0, vm_fpu_get(ctx, {idx})); vm_fpu_set(ctx, {idx}, _t); }}"]

        if m in _FCMOV_COND:
            src_i = ops[-1].reg_index if ops else 1
            return [f"if ({_FCMOV_COND[m]}) vm_fpu_set(ctx, 0, vm_fpu_get(ctx, {src_i}));"]

        # x87 comparisons
        if m in ("fcom", "fcomp", "fucom", "fucomp"):
            pop = m.endswith("p")
            if not ops:
                rhs = "vm_fpu_get(ctx, 1)"
            elif ops[0].kind == "reg":
                rhs = f"vm_fpu_get(ctx, {ops[0].reg_index})"
            else:
                ea = self._ea(ops[0])
                rhs = f"(double)vm_rf32({ea})" if ops[0].size == 4 else f"vm_rf64({ea})"
            if pop:
                return [f"{{ vm_fpu_cmp(ctx, vm_fpu_get(ctx, 0), {rhs}); (void)vm_fpu_pop(ctx); }}"]
            return [f"vm_fpu_cmp(ctx, vm_fpu_get(ctx, 0), {rhs});"]

        if m in ("fcompp", "fucompp"):
            return ["{ vm_fpu_cmp(ctx, vm_fpu_get(ctx, 0), vm_fpu_get(ctx, 1)); (void)vm_fpu_pop(ctx); (void)vm_fpu_pop(ctx); }"]

        if m in ("ficom", "ficomp"):
            pop = m.endswith("p")
            op0 = ops[0]
            ea = self._ea(op0)
            rhs = f"(double)(int16_t)vm_r16({ea})" if op0.size == 2 else f"(double)(int32_t)vm_r32({ea})"
            if pop:
                return [f"{{ vm_fpu_cmp(ctx, vm_fpu_get(ctx, 0), {rhs}); (void)vm_fpu_pop(ctx); }}"]
            return [f"vm_fpu_cmp(ctx, vm_fpu_get(ctx, 0), {rhs});"]

        if m == "ftst":
            return ["vm_fpu_cmp(ctx, vm_fpu_get(ctx, 0), 0.0);"]
        if m == "fxam":
            return ["vm_fpu_fxam(ctx, vm_fpu_get(ctx, 0));"]

        if m in ("fcomi", "fcomip", "fucomi", "fucomip"):
            pop = m.endswith("p")
            idx = ops[-1].reg_index if ops else 1
            if pop:
                return [f"{{ vm_fpu_cmpi(ctx, vm_fpu_get(ctx, 0), vm_fpu_get(ctx, {idx})); (void)vm_fpu_pop(ctx); }}"]
            return [f"vm_fpu_cmpi(ctx, vm_fpu_get(ctx, 0), vm_fpu_get(ctx, {idx}));"]

        # x87 control/status/env
        if m in ("fnstsw", "fstsw"):
            sw_expr = "(uint16_t)((ctx->fpu_sw & ~0x3800u) | ((uint16_t)(ctx->fpu_top & 7u) << 11))"
            if ops and ops[0].kind == "mem":
                return [f"vm_w16({self._ea(ops[0])}, {sw_expr});"]
            return [f"ctx->eax = vm_set_lo16(ctx->eax, {sw_expr});"]
        if m in ("fnstcw", "fstcw"):
            return [f"vm_w16({self._ea(ops[0])}, ctx->fpu_cw);"]
        if m == "fldcw":
            return [f"ctx->fpu_cw = vm_r16({self._ea(ops[0])});"]
        if m in ("fnclex", "fclex"):
            return ["ctx->fpu_sw &= 0x7F00u;"]
        if m in ("fninit", "finit"):
            return ["vm_fpu_init(ctx);"]
        if m in ("fnsave", "fsave"):
            return [f"vm_fpu_fnsave(ctx, {self._ea(ops[0])});"]
        if m == "frstor":
            return [f"vm_fpu_frstor(ctx, {self._ea(ops[0])});"]
        if m in ("fnstenv", "fstenv"):
            return [f"vm_fpu_fnstenv(ctx, {self._ea(ops[0])});"]
        if m == "fldenv":
            return [f"vm_fpu_fldenv(ctx, {self._ea(ops[0])});"]
        if m == "fincstp":
            return ["ctx->fpu_top = (uint8_t)((ctx->fpu_top + 1u) & 7u);"]
        if m == "fdecstp":
            return ["ctx->fpu_top = (uint8_t)((ctx->fpu_top - 1u) & 7u);"]

        return None

    # ------------------------------------------------------------------
    # MMX / SSE / SSE2 translator
    # ------------------------------------------------------------------
    def _try_emit_simd(self, m: str, ops: Tuple[Operand, ...]) -> Optional[List[str]]:
        if m in ("emms", "femms"):
            return ["vm_emms(ctx);"]
        if m == "ldmxcsr":
            return [f"ctx->mxcsr = vm_r32({self._ea(ops[0])});"]
        if m == "stmxcsr":
            return [f"vm_w32({self._ea(ops[0])}, ctx->mxcsr);"]

        # ---- 128-bit moves ----
        if m in ("movaps", "movups", "movapd", "movupd", "movdqa", "movdqu"):
            if ops[0].kind == "reg":
                return [f"ctx->xmm[{ops[0].reg_index}] = {self._read_vec128(ops[1])};"]
            return [f"vm_w128({self._ea(ops[0])}, ctx->xmm[{ops[1].reg_index}]);"]

        if m == "movss":
            if ops[0].kind == "mem":
                return [f"vm_w32({self._ea(ops[0])}, ctx->xmm[{ops[1].reg_index}].u32[0]);"]
            if ops[1].kind == "mem":
                d = ops[0].reg_index
                return [f"{{ XmmReg _r = {{0}}; _r.u32[0] = vm_r32({self._ea(ops[1])}); ctx->xmm[{d}] = _r; }}"]
            return [f"ctx->xmm[{ops[0].reg_index}].u32[0] = ctx->xmm[{ops[1].reg_index}].u32[0];"]

        if m == "movsd":
            if ops[0].kind == "mem":
                return [f"vm_w64({self._ea(ops[0])}, ctx->xmm[{ops[1].reg_index}].u64[0]);"]
            if ops[1].kind == "mem":
                d = ops[0].reg_index
                return [f"{{ XmmReg _r = {{0}}; _r.u64[0] = vm_r64({self._ea(ops[1])}); ctx->xmm[{d}] = _r; }}"]
            return [f"ctx->xmm[{ops[0].reg_index}].u64[0] = ctx->xmm[{ops[1].reg_index}].u64[0];"]

        if m == "movd":
            if ops[0].kind == "reg" and ops[0].reg_class == "xmm":
                d = ops[0].reg_index
                return [f"{{ XmmReg _r = {{0}}; _r.u32[0] = {self._read_int(ops[1], 4)}; ctx->xmm[{d}] = _r; }}"]
            if ops[0].kind == "reg" and ops[0].reg_class == "mm":
                return [f"vm_mm_set(ctx, {ops[0].reg_index}, (uint64_t)(uint32_t){self._read_int(ops[1], 4)});"]
            if ops[1].kind == "reg" and ops[1].reg_class == "xmm":
                return [self._write_int(ops[0], f"ctx->xmm[{ops[1].reg_index}].u32[0]", 4)]
            return [self._write_int(ops[0], f"(uint32_t)vm_mm_get(ctx, {ops[1].reg_index})", 4)]

        if m == "movq":
            if ops[0].kind == "reg" and ops[0].reg_class == "xmm":
                d = ops[0].reg_index
                return [f"{{ XmmReg _r = {{0}}; _r.u64[0] = {self._read_u64_vec(ops[1])}; ctx->xmm[{d}] = _r; }}"]
            if ops[0].kind == "reg" and ops[0].reg_class == "mm":
                return [f"vm_mm_set(ctx, {ops[0].reg_index}, {self._read_u64_vec(ops[1])});"]
            return [f"vm_w64({self._ea(ops[0])}, {self._read_u64_vec(ops[1])});"]

        if m == "movq2dq":
            return [f"{{ XmmReg _r = {{0}}; _r.u64[0] = vm_mm_get(ctx, {ops[1].reg_index}); ctx->xmm[{ops[0].reg_index}] = _r; }}"]
        if m == "movdq2q":
            return [f"vm_mm_set(ctx, {ops[0].reg_index}, ctx->xmm[{ops[1].reg_index}].u64[0]);"]

        if m in ("movlps", "movlpd"):
            if ops[0].kind == "reg":
                return [f"ctx->xmm[{ops[0].reg_index}].u64[0] = vm_r64({self._ea(ops[1])});"]
            return [f"vm_w64({self._ea(ops[0])}, ctx->xmm[{ops[1].reg_index}].u64[0]);"]

        if m in ("movhps", "movhpd"):
            if ops[0].kind == "reg":
                return [f"ctx->xmm[{ops[0].reg_index}].u64[1] = vm_r64({self._ea(ops[1])});"]
            return [f"vm_w64({self._ea(ops[0])}, ctx->xmm[{ops[1].reg_index}].u64[1]);"]

        if m == "movhlps":
            return [f"ctx->xmm[{ops[0].reg_index}].u64[0] = ctx->xmm[{ops[1].reg_index}].u64[1];"]
        if m == "movlhps":
            return [f"ctx->xmm[{ops[0].reg_index}].u64[1] = ctx->xmm[{ops[1].reg_index}].u64[0];"]

        if m == "movmskps":
            s = ops[1].reg_index
            expr = (
                f"(((ctx->xmm[{s}].u32[0] >> 31) & 1u) | (((ctx->xmm[{s}].u32[1] >> 31) & 1u) << 1) | "
                f"(((ctx->xmm[{s}].u32[2] >> 31) & 1u) << 2) | (((ctx->xmm[{s}].u32[3] >> 31) & 1u) << 3))"
            )
            return [self._write_int(ops[0], expr, 4)]

        if m == "movmskpd":
            s = ops[1].reg_index
            expr = f"((uint32_t)((ctx->xmm[{s}].u64[0] >> 63) & 1ull) | ((uint32_t)((ctx->xmm[{s}].u64[1] >> 63) & 1ull) << 1))"
            return [self._write_int(ops[0], expr, 4)]

        if m == "pmovmskb":
            if ops[1].reg_class == "mm":
                return [
                    f"{{ XmmReg _s = vm_mm_as_xmm(ctx, {ops[1].reg_index}); uint32_t _m = 0u; "
                    f"for (int _i = 0; _i < 8; _i++) _m |= ((uint32_t)(_s.u8[_i] >> 7) << _i); "
                    f"{self._write_int(ops[0], '_m', 4)} }}"
                ]
            s = ops[1].reg_index
            return [
                f"{{ uint32_t _m = 0u; "
                f"for (int _i = 0; _i < 16; _i++) _m |= ((uint32_t)(ctx->xmm[{s}].u8[_i] >> 7) << _i); "
                f"{self._write_int(ops[0], '_m', 4)} }}"
            ]

        if m == "maskmovdqu":
            s0, s1 = ops[0].reg_index, ops[1].reg_index
            return [
                f"for (uint32_t _i = 0; _i < 16u; _i++) "
                f"if (ctx->xmm[{s1}].u8[_i] & 0x80u) vm_w8(ctx->edi + _i, ctx->xmm[{s0}].u8[_i]);"
            ]

        if m == "maskmovq":
            s0, s1 = ops[0].reg_index, ops[1].reg_index
            return [
                f"{{ XmmReg _a = vm_mm_as_xmm(ctx, {s0}); XmmReg _b = vm_mm_as_xmm(ctx, {s1}); "
                f"for (uint32_t _i = 0; _i < 8u; _i++) if (_b.u8[_i] & 0x80u) vm_w8(ctx->edi + _i, _a.u8[_i]); }}"
            ]

        # ---- Scalar/Packed FP arithmetic ----
        for suffix in ("ss", "sd", "ps", "pd"):
            if m.endswith(suffix):
                base = m[:-2]
                if base in _FP_BINOP_MAP:
                    cop = _FP_BINOP_MAP[base]
                    d = ops[0].reg_index
                    if suffix == "ss":
                        rhs = f"ctx->xmm[{ops[1].reg_index}].f32[0]" if ops[1].kind == "reg" else f"vm_rf32({self._ea(ops[1])})"
                        return [f"ctx->xmm[{d}].f32[0] = ctx->xmm[{d}].f32[0] {cop} {rhs};"]
                    if suffix == "sd":
                        rhs = f"ctx->xmm[{ops[1].reg_index}].f64[0]" if ops[1].kind == "reg" else f"vm_rf64({self._ea(ops[1])})"
                        return [f"ctx->xmm[{d}].f64[0] = ctx->xmm[{d}].f64[0] {cop} {rhs};"]
                    if suffix == "ps":
                        return [
                            f"{{ XmmReg _b = {self._read_vec128(ops[1])}; "
                            f"for (int _i = 0; _i < 4; _i++) ctx->xmm[{d}].f32[_i] = ctx->xmm[{d}].f32[_i] {cop} _b.f32[_i]; }}"
                        ]
                    return [
                        f"{{ XmmReg _b = {self._read_vec128(ops[1])}; "
                        f"ctx->xmm[{d}].f64[0] = ctx->xmm[{d}].f64[0] {cop} _b.f64[0]; "
                        f"ctx->xmm[{d}].f64[1] = ctx->xmm[{d}].f64[1] {cop} _b.f64[1]; }}"
                    ]

                if base in ("min", "max"):
                    d = ops[0].reg_index
                    if suffix == "ss":
                        rhs = f"ctx->xmm[{ops[1].reg_index}].f32[0]" if ops[1].kind == "reg" else f"vm_rf32({self._ea(ops[1])})"
                        return [f"ctx->xmm[{d}].f32[0] = vm_sse_{base}f32(ctx->xmm[{d}].f32[0], {rhs});"]
                    if suffix == "sd":
                        rhs = f"ctx->xmm[{ops[1].reg_index}].f64[0]" if ops[1].kind == "reg" else f"vm_rf64({self._ea(ops[1])})"
                        return [f"ctx->xmm[{d}].f64[0] = vm_sse_{base}f64(ctx->xmm[{d}].f64[0], {rhs});"]
                    if suffix == "ps":
                        return [
                            f"{{ XmmReg _b = {self._read_vec128(ops[1])}; "
                            f"for (int _i = 0; _i < 4; _i++) ctx->xmm[{d}].f32[_i] = vm_sse_{base}f32(ctx->xmm[{d}].f32[_i], _b.f32[_i]); }}"
                        ]
                    return [
                        f"{{ XmmReg _b = {self._read_vec128(ops[1])}; "
                        f"ctx->xmm[{d}].f64[0] = vm_sse_{base}f64(ctx->xmm[{d}].f64[0], _b.f64[0]); "
                        f"ctx->xmm[{d}].f64[1] = vm_sse_{base}f64(ctx->xmm[{d}].f64[1], _b.f64[1]); }}"
                    ]

                if base == "sqrt":
                    d = ops[0].reg_index
                    if suffix == "ss":
                        rhs = f"ctx->xmm[{ops[1].reg_index}].f32[0]" if ops[1].kind == "reg" else f"vm_rf32({self._ea(ops[1])})"
                        return [f"ctx->xmm[{d}].f32[0] = sqrtf({rhs});"]
                    if suffix == "sd":
                        rhs = f"ctx->xmm[{ops[1].reg_index}].f64[0]" if ops[1].kind == "reg" else f"vm_rf64({self._ea(ops[1])})"
                        return [f"ctx->xmm[{d}].f64[0] = sqrt({rhs});"]
                    if suffix == "ps":
                        return [
                            f"{{ XmmReg _b = {self._read_vec128(ops[1])}; "
                            f"for (int _i = 0; _i < 4; _i++) ctx->xmm[{d}].f32[_i] = sqrtf(_b.f32[_i]); }}"
                        ]
                    return [
                        f"{{ XmmReg _b = {self._read_vec128(ops[1])}; "
                        f"ctx->xmm[{d}].f64[0] = sqrt(_b.f64[0]); ctx->xmm[{d}].f64[1] = sqrt(_b.f64[1]); }}"
                    ]

                if base in ("rcp", "rsqrt") and suffix in ("ss", "ps"):
                    d = ops[0].reg_index
                    fn = "(1.0f / ({x}))" if base == "rcp" else "(1.0f / sqrtf({x}))"
                    if suffix == "ss":
                        rhs = f"ctx->xmm[{ops[1].reg_index}].f32[0]" if ops[1].kind == "reg" else f"vm_rf32({self._ea(ops[1])})"
                        return [f"ctx->xmm[{d}].f32[0] = {fn.format(x=rhs)};"]
                    return [
                        f"{{ XmmReg _b = {self._read_vec128(ops[1])}; "
                        f"for (int _i = 0; _i < 4; _i++) ctx->xmm[{d}].f32[_i] = {fn.format(x='_b.f32[_i]')}; }}"
                    ]

        # ---- Bitwise FP ----
        if m in ("andps", "andpd", "andnps", "andnpd", "orps", "orpd", "xorps", "xorpd"):
            d = ops[0].reg_index
            if m.startswith("andn"):
                return [
                    f"{{ XmmReg _b = {self._read_vec128(ops[1])}; "
                    f"ctx->xmm[{d}].u64[0] = (~ctx->xmm[{d}].u64[0]) & _b.u64[0]; "
                    f"ctx->xmm[{d}].u64[1] = (~ctx->xmm[{d}].u64[1]) & _b.u64[1]; }}"
                ]
            cop = "&" if m.startswith("and") else ("|" if m.startswith("or") else "^")
            if cop == "^" and ops[0] == ops[1]:
                return [f"ctx->xmm[{d}].u64[0] = 0ull; ctx->xmm[{d}].u64[1] = 0ull;"]
            return [
                f"{{ XmmReg _b = {self._read_vec128(ops[1])}; "
                f"ctx->xmm[{d}].u64[0] {cop}= _b.u64[0]; ctx->xmm[{d}].u64[1] {cop}= _b.u64[1]; }}"
            ]

        # ---- FP Comparisons ----
        if m in ("comiss", "ucomiss"):
            rhs = f"ctx->xmm[{ops[1].reg_index}].f32[0]" if ops[1].kind == "reg" else f"vm_rf32({self._ea(ops[1])})"
            return [f"vm_sse_comiss(ctx, ctx->xmm[{ops[0].reg_index}].f32[0], {rhs});"]

        if m in ("comisd", "ucomisd"):
            rhs = f"ctx->xmm[{ops[1].reg_index}].f64[0]" if ops[1].kind == "reg" else f"vm_rf64({self._ea(ops[1])})"
            return [f"vm_sse_comisd(ctx, ctx->xmm[{ops[0].reg_index}].f64[0], {rhs});"]

        if m.startswith("cmp") and m[-2:] in ("ps", "pd", "ss", "sd"):
            suffix = m[-2:]
            pred_name = m[3:-2]
            if pred_name == "" and len(ops) == 3:
                pred = ops[2].imm & 7
            elif pred_name in _CMP_PREDS:
                pred = _CMP_PREDS[pred_name]
            else:
                pred = -1
            if pred >= 0:
                d = ops[0].reg_index
                if suffix == "ss":
                    rhs = f"ctx->xmm[{ops[1].reg_index}].f32[0]" if ops[1].kind == "reg" else f"vm_rf32({self._ea(ops[1])})"
                    return [f"ctx->xmm[{d}].u32[0] = vm_sse_cmpf32(ctx->xmm[{d}].f32[0], {rhs}, {pred});"]
                if suffix == "sd":
                    rhs = f"ctx->xmm[{ops[1].reg_index}].f64[0]" if ops[1].kind == "reg" else f"vm_rf64({self._ea(ops[1])})"
                    return [f"ctx->xmm[{d}].u64[0] = vm_sse_cmpf64(ctx->xmm[{d}].f64[0], {rhs}, {pred});"]
                if suffix == "ps":
                    return [
                        f"{{ XmmReg _b = {self._read_vec128(ops[1])}; "
                        f"for (int _i = 0; _i < 4; _i++) ctx->xmm[{d}].u32[_i] = vm_sse_cmpf32(ctx->xmm[{d}].f32[_i], _b.f32[_i], {pred}); }}"
                    ]
                return [
                    f"{{ XmmReg _b = {self._read_vec128(ops[1])}; "
                    f"ctx->xmm[{d}].u64[0] = vm_sse_cmpf64(ctx->xmm[{d}].f64[0], _b.f64[0], {pred}); "
                    f"ctx->xmm[{d}].u64[1] = vm_sse_cmpf64(ctx->xmm[{d}].f64[1], _b.f64[1], {pred}); }}"
                ]

        # ---- Shuffles & Unpacks (FP) ----
        if m == "shufps":
            d = ops[0].reg_index
            imm = ops[2].imm & 0xFF
            return [
                f"{{ XmmReg _a = ctx->xmm[{d}]; XmmReg _b = {self._read_vec128(ops[1])}; XmmReg _r; "
                f"_r.u32[0] = _a.u32[{imm & 3}]; _r.u32[1] = _a.u32[{(imm >> 2) & 3}]; "
                f"_r.u32[2] = _b.u32[{(imm >> 4) & 3}]; _r.u32[3] = _b.u32[{(imm >> 6) & 3}]; "
                f"ctx->xmm[{d}] = _r; }}"
            ]

        if m == "shufpd":
            d = ops[0].reg_index
            imm = ops[2].imm & 0xFF
            return [
                f"{{ XmmReg _a = ctx->xmm[{d}]; XmmReg _b = {self._read_vec128(ops[1])}; XmmReg _r; "
                f"_r.u64[0] = _a.u64[{imm & 1}]; _r.u64[1] = _b.u64[{(imm >> 1) & 1}]; "
                f"ctx->xmm[{d}] = _r; }}"
            ]

        if m == "pshufd":
            d = ops[0].reg_index
            imm = ops[2].imm & 0xFF
            return [
                f"{{ XmmReg _b = {self._read_vec128(ops[1])}; XmmReg _r; "
                f"_r.u32[0] = _b.u32[{imm & 3}]; _r.u32[1] = _b.u32[{(imm >> 2) & 3}]; "
                f"_r.u32[2] = _b.u32[{(imm >> 4) & 3}]; _r.u32[3] = _b.u32[{(imm >> 6) & 3}]; "
                f"ctx->xmm[{d}] = _r; }}"
            ]

        if m == "pshuflw":
            d = ops[0].reg_index
            imm = ops[2].imm & 0xFF
            return [
                f"{{ XmmReg _b = {self._read_vec128(ops[1])}; XmmReg _r = _b; "
                f"_r.u16[0] = _b.u16[{imm & 3}]; _r.u16[1] = _b.u16[{(imm >> 2) & 3}]; "
                f"_r.u16[2] = _b.u16[{(imm >> 4) & 3}]; _r.u16[3] = _b.u16[{(imm >> 6) & 3}]; "
                f"ctx->xmm[{d}] = _r; }}"
            ]

        if m == "pshufhw":
            d = ops[0].reg_index
            imm = ops[2].imm & 0xFF
            return [
                f"{{ XmmReg _b = {self._read_vec128(ops[1])}; XmmReg _r = _b; "
                f"_r.u16[4] = _b.u16[{4 + (imm & 3)}]; _r.u16[5] = _b.u16[{4 + ((imm >> 2) & 3)}]; "
                f"_r.u16[6] = _b.u16[{4 + ((imm >> 4) & 3)}]; _r.u16[7] = _b.u16[{4 + ((imm >> 6) & 3)}]; "
                f"ctx->xmm[{d}] = _r; }}"
            ]

        if m == "pshufw":
            d = ops[0].reg_index
            imm = ops[2].imm & 0xFF
            return [
                f"{{ XmmReg _b = {self._read_vec64(ops[1])}; XmmReg _r = {{0}}; "
                f"_r.u16[0] = _b.u16[{imm & 3}]; _r.u16[1] = _b.u16[{(imm >> 2) & 3}]; "
                f"_r.u16[2] = _b.u16[{(imm >> 4) & 3}]; _r.u16[3] = _b.u16[{(imm >> 6) & 3}]; "
                f"vm_mm_from_xmm(ctx, {d}, _r); }}"
            ]

        if m == "unpcklps":
            d = ops[0].reg_index
            return [
                f"{{ XmmReg _a = ctx->xmm[{d}]; XmmReg _b = {self._read_vec128(ops[1])}; XmmReg _r; "
                f"_r.u32[0] = _a.u32[0]; _r.u32[1] = _b.u32[0]; _r.u32[2] = _a.u32[1]; _r.u32[3] = _b.u32[1]; "
                f"ctx->xmm[{d}] = _r; }}"
            ]
        if m == "unpckhps":
            d = ops[0].reg_index
            return [
                f"{{ XmmReg _a = ctx->xmm[{d}]; XmmReg _b = {self._read_vec128(ops[1])}; XmmReg _r; "
                f"_r.u32[0] = _a.u32[2]; _r.u32[1] = _b.u32[2]; _r.u32[2] = _a.u32[3]; _r.u32[3] = _b.u32[3]; "
                f"ctx->xmm[{d}] = _r; }}"
            ]
        if m == "unpcklpd":
            d = ops[0].reg_index
            return [
                f"{{ XmmReg _a = ctx->xmm[{d}]; XmmReg _b = {self._read_vec128(ops[1])}; "
                f"ctx->xmm[{d}].u64[0] = _a.u64[0]; ctx->xmm[{d}].u64[1] = _b.u64[0]; }}"
            ]
        if m == "unpckhpd":
            d = ops[0].reg_index
            return [
                f"{{ XmmReg _a = ctx->xmm[{d}]; XmmReg _b = {self._read_vec128(ops[1])}; "
                f"ctx->xmm[{d}].u64[0] = _a.u64[1]; ctx->xmm[{d}].u64[1] = _b.u64[1]; }}"
            ]

        # ---- Conversions ----
        if m == "cvtsi2ss":
            return [f"ctx->xmm[{ops[0].reg_index}].f32[0] = (float)(int32_t){self._read_int(ops[1], 4)};"]
        if m == "cvtsi2sd":
            return [f"ctx->xmm[{ops[0].reg_index}].f64[0] = (double)(int32_t){self._read_int(ops[1], 4)};"]
        if m == "cvtss2si":
            rhs = f"(double)ctx->xmm[{ops[1].reg_index}].f32[0]" if ops[1].kind == "reg" else f"(double)vm_rf32({self._ea(ops[1])})"
            return [self._write_int(ops[0], f"(uint32_t)vm_sse_round_i32(ctx, {rhs})", 4)]
        if m == "cvttss2si":
            rhs = f"(double)ctx->xmm[{ops[1].reg_index}].f32[0]" if ops[1].kind == "reg" else f"(double)vm_rf32({self._ea(ops[1])})"
            return [self._write_int(ops[0], f"(uint32_t)vm_sse_trunc_i32({rhs})", 4)]
        if m == "cvtsd2si":
            rhs = f"ctx->xmm[{ops[1].reg_index}].f64[0]" if ops[1].kind == "reg" else f"vm_rf64({self._ea(ops[1])})"
            return [self._write_int(ops[0], f"(uint32_t)vm_sse_round_i32(ctx, {rhs})", 4)]
        if m == "cvttsd2si":
            rhs = f"ctx->xmm[{ops[1].reg_index}].f64[0]" if ops[1].kind == "reg" else f"vm_rf64({self._ea(ops[1])})"
            return [self._write_int(ops[0], f"(uint32_t)vm_sse_trunc_i32({rhs})", 4)]
        if m == "cvtss2sd":
            rhs = f"ctx->xmm[{ops[1].reg_index}].f32[0]" if ops[1].kind == "reg" else f"vm_rf32({self._ea(ops[1])})"
            return [f"ctx->xmm[{ops[0].reg_index}].f64[0] = (double)({rhs});"]
        if m == "cvtsd2ss":
            rhs = f"ctx->xmm[{ops[1].reg_index}].f64[0]" if ops[1].kind == "reg" else f"vm_rf64({self._ea(ops[1])})"
            return [f"ctx->xmm[{ops[0].reg_index}].f32[0] = (float)({rhs});"]
        if m == "cvtps2pd":
            d = ops[0].reg_index
            rhs = f"ctx->xmm[{ops[1].reg_index}]" if ops[1].kind == "reg" else f"(XmmReg){{.u64 = {{vm_r64({self._ea(ops[1])}), 0ull}}}}"
            return [f"{{ XmmReg _s = {rhs}; XmmReg _r; _r.f64[0] = (double)_s.f32[0]; _r.f64[1] = (double)_s.f32[1]; ctx->xmm[{d}] = _r; }}"]
        if m == "cvtpd2ps":
            d = ops[0].reg_index
            return [
                f"{{ XmmReg _s = {self._read_vec128(ops[1])}; XmmReg _r = {{0}}; "
                f"_r.f32[0] = (float)_s.f64[0]; _r.f32[1] = (float)_s.f64[1]; ctx->xmm[{d}] = _r; }}"
            ]
        if m == "cvtdq2ps":
            d = ops[0].reg_index
            return [
                f"{{ XmmReg _s = {self._read_vec128(ops[1])}; XmmReg _r; "
                f"for (int _i = 0; _i < 4; _i++) _r.f32[_i] = (float)_s.i32[_i]; ctx->xmm[{d}] = _r; }}"
            ]
        if m == "cvtdq2pd":
            d = ops[0].reg_index
            rhs = f"ctx->xmm[{ops[1].reg_index}]" if ops[1].kind == "reg" else f"(XmmReg){{.u64 = {{vm_r64({self._ea(ops[1])}), 0ull}}}}"
            return [
                f"{{ XmmReg _s = {rhs}; XmmReg _r; "
                f"_r.f64[0] = (double)_s.i32[0]; _r.f64[1] = (double)_s.i32[1]; ctx->xmm[{d}] = _r; }}"
            ]
        if m in ("cvtps2dq", "cvttps2dq"):
            d = ops[0].reg_index
            fn = "vm_sse_trunc_i32((double)_s.f32[_i])" if m == "cvttps2dq" else "vm_sse_round_i32(ctx, (double)_s.f32[_i])"
            return [
                f"{{ XmmReg _s = {self._read_vec128(ops[1])}; XmmReg _r; "
                f"for (int _i = 0; _i < 4; _i++) _r.i32[_i] = {fn}; ctx->xmm[{d}] = _r; }}"
            ]
        if m in ("cvtpd2dq", "cvttpd2dq"):
            d = ops[0].reg_index
            fn0 = "vm_sse_trunc_i32(_s.f64[0])" if m == "cvttpd2dq" else "vm_sse_round_i32(ctx, _s.f64[0])"
            fn1 = "vm_sse_trunc_i32(_s.f64[1])" if m == "cvttpd2dq" else "vm_sse_round_i32(ctx, _s.f64[1])"
            return [
                f"{{ XmmReg _s = {self._read_vec128(ops[1])}; XmmReg _r = {{0}}; "
                f"_r.i32[0] = {fn0}; _r.i32[1] = {fn1}; ctx->xmm[{d}] = _r; }}"
            ]
        if m == "cvtpi2ps":
            d = ops[0].reg_index
            return [
                f"{{ XmmReg _s = {self._read_vec64(ops[1])}; "
                f"ctx->xmm[{d}].f32[0] = (float)_s.i32[0]; ctx->xmm[{d}].f32[1] = (float)_s.i32[1]; }}"
            ]
        if m == "cvtpi2pd":
            d = ops[0].reg_index
            return [
                f"{{ XmmReg _s = {self._read_vec64(ops[1])}; "
                f"ctx->xmm[{d}].f64[0] = (double)_s.i32[0]; ctx->xmm[{d}].f64[1] = (double)_s.i32[1]; }}"
            ]
        if m in ("cvtps2pi", "cvttps2pi"):
            d = ops[0].reg_index
            rhs = f"ctx->xmm[{ops[1].reg_index}]" if ops[1].kind == "reg" else f"(XmmReg){{.u64 = {{vm_r64({self._ea(ops[1])}), 0ull}}}}"
            fn0 = "vm_sse_trunc_i32((double)_s.f32[0])" if m == "cvttps2pi" else "vm_sse_round_i32(ctx, (double)_s.f32[0])"
            fn1 = "vm_sse_trunc_i32((double)_s.f32[1])" if m == "cvttps2pi" else "vm_sse_round_i32(ctx, (double)_s.f32[1])"
            return [
                f"{{ XmmReg _s = {rhs}; XmmReg _r = {{0}}; "
                f"_r.i32[0] = {fn0}; _r.i32[1] = {fn1}; vm_mm_from_xmm(ctx, {d}, _r); }}"
            ]
        if m in ("cvtpd2pi", "cvttpd2pi"):
            d = ops[0].reg_index
            fn0 = "vm_sse_trunc_i32(_s.f64[0])" if m == "cvttpd2pi" else "vm_sse_round_i32(ctx, _s.f64[0])"
            fn1 = "vm_sse_trunc_i32(_s.f64[1])" if m == "cvttpd2pi" else "vm_sse_round_i32(ctx, _s.f64[1])"
            return [
                f"{{ XmmReg _s = {self._read_vec128(ops[1])}; XmmReg _r = {{0}}; "
                f"_r.i32[0] = {fn0}; _r.i32[1] = {fn1}; vm_mm_from_xmm(ctx, {d}, _r); }}"
            ]

        # ---- Packed Integer MMX / SSE2 ----
        return self._try_emit_packed_int(m, ops)

    def _try_emit_packed_int(self, m: str, ops: Tuple[Operand, ...]) -> Optional[List[str]]:
        if not ops:
            return None
        # pextrw / pinsrw
        if m == "pextrw":
            imm = ops[2].imm & 7
            if ops[1].reg_class == "mm":
                return [f"{{ XmmReg _s = vm_mm_as_xmm(ctx, {ops[1].reg_index}); {self._write_int(ops[0], f'(uint32_t)_s.u16[{imm & 3}]', 4)} }}"]
            return [self._write_int(ops[0], f"(uint32_t)ctx->xmm[{ops[1].reg_index}].u16[{imm}]", 4)]

        if m == "pinsrw":
            imm = ops[2].imm & 7
            val = self._read_int(ops[1], 2 if ops[1].kind == "mem" else 4)
            if ops[0].reg_class == "mm":
                return [
                    f"{{ XmmReg _r = vm_mm_as_xmm(ctx, {ops[0].reg_index}); "
                    f"_r.u16[{imm & 3}] = (uint16_t)({val}); vm_mm_from_xmm(ctx, {ops[0].reg_index}, _r); }}"
                ]
            return [f"ctx->xmm[{ops[0].reg_index}].u16[{imm}] = (uint16_t)({val});"]

        if ops[0].kind != "reg" or ops[0].reg_class not in ("xmm", "mm"):
            return None

        is_mm = (ops[0].reg_class == "mm")
        d = ops[0].reg_index
        nbytes = 8 if is_mm else 16

        def load_ab() -> str:
            if is_mm:
                return f"XmmReg _a = vm_mm_as_xmm(ctx, {d}); XmmReg _b = {self._read_vec64(ops[1])}; XmmReg _r = {{0}};"
            return f"XmmReg _a = ctx->xmm[{d}]; XmmReg _b = {self._read_vec128(ops[1])}; XmmReg _r = {{0}};"

        def store_r() -> str:
            if is_mm:
                return f"vm_mm_from_xmm(ctx, {d}, _r);"
            return f"ctx->xmm[{d}] = _r;"

        # Bitwise packed
        if m in ("pand", "pandn", "por", "pxor"):
            if m == "pxor" and ops[0] == ops[1]:
                return [f"vm_mm_set(ctx, {d}, 0ull);" if is_mm else f"ctx->xmm[{d}].u64[0] = 0ull; ctx->xmm[{d}].u64[1] = 0ull;"]
            if m == "pandn":
                op_e = "(~_a.u64[_i]) & _b.u64[_i]"
            else:
                cop = {"pand": "&", "por": "|", "pxor": "^"}[m]
                op_e = f"_a.u64[_i] {cop} _b.u64[_i]"
            nq = 1 if is_mm else 2
            return [f"{{ {load_ab()} for (int _i = 0; _i < {nq}; _i++) _r.u64[_i] = {op_e}; {store_r()} }}"]

        # Wrapping add/sub
        if m in ("paddb", "paddw", "paddd", "paddq", "psubb", "psubw", "psubd", "psubq"):
            cop = "+" if m.startswith("padd") else "-"
            suf = m[-1]
            fld, cnt = {"b": ("u8", nbytes), "w": ("u16", nbytes // 2), "d": ("u32", nbytes // 4), "q": ("u64", nbytes // 8)}[suf]
            return [f"{{ {load_ab()} for (int _i = 0; _i < {cnt}; _i++) _r.{fld}[_i] = _a.{fld}[_i] {cop} _b.{fld}[_i]; {store_r()} }}"]

        # Saturating add/sub
        if m in ("paddsb", "paddsw", "paddusb", "paddusw", "psubsb", "psubsw", "psubusb", "psubusw"):
            cop = "+" if m.startswith("padd") else "-"
            uns = "u" in m[4:]
            is_w = m.endswith("w")
            cnt = nbytes // 2 if is_w else nbytes
            if is_w:
                fld = "u16" if uns else "i16"
                sat = "vm_sat_u16" if uns else "vm_sat_i16"
            else:
                fld = "u8" if uns else "i8"
                sat = "vm_sat_u8" if uns else "vm_sat_i8"
            return [f"{{ {load_ab()} for (int _i = 0; _i < {cnt}; _i++) _r.{fld}[_i] = {sat}((int32_t)_a.{fld}[_i] {cop} (int32_t)_b.{fld}[_i]); {store_r()} }}"]

        # Multiply / average / min / max / sad
        if m == "pmullw":
            cnt = nbytes // 2
            return [f"{{ {load_ab()} for (int _i = 0; _i < {cnt}; _i++) _r.i16[_i] = (int16_t)((int32_t)_a.i16[_i] * (int32_t)_b.i16[_i]); {store_r()} }}"]
        if m == "pmulhw":
            cnt = nbytes // 2
            return [f"{{ {load_ab()} for (int _i = 0; _i < {cnt}; _i++) _r.i16[_i] = (int16_t)(((int32_t)_a.i16[_i] * (int32_t)_b.i16[_i]) >> 16); {store_r()} }}"]
        if m == "pmulhuw":
            cnt = nbytes // 2
            return [f"{{ {load_ab()} for (int _i = 0; _i < {cnt}; _i++) _r.u16[_i] = (uint16_t)(((uint32_t)_a.u16[_i] * (uint32_t)_b.u16[_i]) >> 16); {store_r()} }}"]
        if m == "pmuludq":
            cnt = nbytes // 8
            return [f"{{ {load_ab()} for (int _i = 0; _i < {cnt}; _i++) _r.u64[_i] = (uint64_t)_a.u32[_i * 2] * (uint64_t)_b.u32[_i * 2]; {store_r()} }}"]
        if m == "pmaddwd":
            cnt = nbytes // 4
            return [
                f"{{ {load_ab()} for (int _i = 0; _i < {cnt}; _i++) "
                f"_r.i32[_i] = (int32_t)_a.i16[2*_i]*(int32_t)_b.i16[2*_i] + (int32_t)_a.i16[2*_i+1]*(int32_t)_b.i16[2*_i+1]; {store_r()} }}"
            ]
        if m == "pavgb":
            return [f"{{ {load_ab()} for (int _i = 0; _i < {nbytes}; _i++) _r.u8[_i] = (uint8_t)(((uint32_t)_a.u8[_i] + (uint32_t)_b.u8[_i] + 1u) >> 1); {store_r()} }}"]
        if m == "pavgw":
            cnt = nbytes // 2
            return [f"{{ {load_ab()} for (int _i = 0; _i < {cnt}; _i++) _r.u16[_i] = (uint16_t)(((uint32_t)_a.u16[_i] + (uint32_t)_b.u16[_i] + 1u) >> 1); {store_r()} }}"]
        if m == "pminsw":
            cnt = nbytes // 2
            return [f"{{ {load_ab()} for (int _i = 0; _i < {cnt}; _i++) _r.i16[_i] = (_a.i16[_i] < _b.i16[_i]) ? _a.i16[_i] : _b.i16[_i]; {store_r()} }}"]
        if m == "pmaxsw":
            cnt = nbytes // 2
            return [f"{{ {load_ab()} for (int _i = 0; _i < {cnt}; _i++) _r.i16[_i] = (_a.i16[_i] > _b.i16[_i]) ? _a.i16[_i] : _b.i16[_i]; {store_r()} }}"]
        if m == "pminub":
            return [f"{{ {load_ab()} for (int _i = 0; _i < {nbytes}; _i++) _r.u8[_i] = (_a.u8[_i] < _b.u8[_i]) ? _a.u8[_i] : _b.u8[_i]; {store_r()} }}"]
        if m == "pmaxub":
            return [f"{{ {load_ab()} for (int _i = 0; _i < {nbytes}; _i++) _r.u8[_i] = (_a.u8[_i] > _b.u8[_i]) ? _a.u8[_i] : _b.u8[_i]; {store_r()} }}"]
        if m == "psadbw":
            nq = nbytes // 8
            return [
                f"{{ {load_ab()} for (int _q = 0; _q < {nq}; _q++) {{ uint32_t _s = 0; "
                f"for (int _i = 0; _i < 8; _i++) {{ int32_t _df = (int32_t)_a.u8[_q*8+_i] - (int32_t)_b.u8[_q*8+_i]; _s += (uint32_t)(_df < 0 ? -_df : _df); }} "
                f"_r.u64[_q] = (uint64_t)_s; }} {store_r()} }}"
            ]

        # Packed comparisons
        if m in ("pcmpeqb", "pcmpeqw", "pcmpeqd", "pcmpgtb", "pcmpgtw", "pcmpgtd"):
            is_eq = m.startswith("pcmpeq")
            suf = m[-1]
            fld, ufld, cnt, ones = {
                "b": ("i8", "u8", nbytes, "0xFFu"),
                "w": ("i16", "u16", nbytes // 2, "0xFFFFu"),
                "d": ("i32", "u32", nbytes // 4, "0xFFFFFFFFu"),
            }[suf]
            cmp_op = "==" if is_eq else ">"
            return [f"{{ {load_ab()} for (int _i = 0; _i < {cnt}; _i++) _r.{ufld}[_i] = (_a.{fld}[_i] {cmp_op} _b.{fld}[_i]) ? {ones} : 0u; {store_r()} }}"]

        # Packed shifts
        if m in ("psllw", "pslld", "psllq", "psrlw", "psrld", "psrlq", "psraw", "psrad"):
            kind = m[1:4]  # sll, srl, sra
            suf = m[4]
            bits, fld, cnt = {"w": (16, "u16", nbytes // 2), "d": (32, "u32", nbytes // 4), "q": (64, "u64", nbytes // 8)}[suf]
            if ops[1].kind == "imm":
                cnt_expr = f"(uint64_t){ops[1].imm & 0xFF}ull"
            else:
                cnt_expr = self._read_u64_vec(ops[1])
            load_a = f"XmmReg _a = vm_mm_as_xmm(ctx, {d});" if is_mm else f"XmmReg _a = ctx->xmm[{d}];"
            if kind == "sll":
                body = f"(_c >= {bits}ull) ? 0u : ({_UTYPE[bits // 8]})(_a.{fld}[_i] << _c)"
            elif kind == "srl":
                body = f"(_c >= {bits}ull) ? 0u : ({_UTYPE[bits // 8]})(_a.{fld}[_i] >> _c)"
            else:
                sfld = "i16" if suf == "w" else "i32"
                st = _STYPE[bits // 8]
                ut = _UTYPE[bits // 8]
                body = (
                    f"({ut})((_c >= {bits}ull) ? ((_a.{sfld}[_i] < 0) ? ({st})-1 : 0) : "
                    f"((_a.{sfld}[_i] < 0) ? ({st})~((~({ut})_a.{sfld}[_i]) >> _c) : ({st})((({ut})_a.{sfld}[_i]) >> _c)))"
                )
            return [
                f"{{ {load_a} uint64_t _c = {cnt_expr}; XmmReg _r = {{0}}; "
                f"for (int _i = 0; _i < {cnt}; _i++) _r.{fld}[_i] = {body}; {store_r()} }}"
            ]

        if m in ("pslldq", "psrldq"):
            sh = min(16, ops[1].imm & 0xFF)
            if sh >= 16:
                return [f"ctx->xmm[{d}].u64[0] = 0ull; ctx->xmm[{d}].u64[1] = 0ull;"]
            if m == "pslldq":
                return [
                    f"{{ XmmReg _a = ctx->xmm[{d}]; XmmReg _r = {{0}}; "
                    f"for (int _i = {sh}; _i < 16; _i++) _r.u8[_i] = _a.u8[_i - {sh}]; ctx->xmm[{d}] = _r; }}"
                ]
            return [
                f"{{ XmmReg _a = ctx->xmm[{d}]; XmmReg _r = {{0}}; "
                f"for (int _i = 0; _i < {16 - sh}; _i++) _r.u8[_i] = _a.u8[_i + {sh}]; ctx->xmm[{d}] = _r; }}"
            ]

        # Packed unpacks
        if m in ("punpcklbw", "punpcklwd", "punpckldq", "punpcklqdq",
                 "punpckhbw", "punpckhwd", "punpckhdq", "punpckhqdq"):
            is_hi = (m[6] == "h")
            suf = m[7:]
            fld, total = {
                "bw": ("u8", nbytes),
                "wd": ("u16", nbytes // 2),
                "dq": ("u32", nbytes // 4),
                "qdq": ("u64", nbytes // 8),
            }[suf]
            half = total // 2
            off = half if is_hi else 0
            return [
                f"{{ {load_ab()} for (int _i = 0; _i < {half}; _i++) {{ "
                f"_r.{fld}[2*_i] = _a.{fld}[{off} + _i]; _r.{fld}[2*_i + 1] = _b.{fld}[{off} + _i]; }} {store_r()} }}"
            ]

        # Packs
        if m in ("packsswb", "packuswb"):
            half = nbytes // 2
            sat = "vm_sat_u8" if m == "packuswb" else "vm_sat_i8"
            dfld = "u8" if m == "packuswb" else "i8"
            return [
                f"{{ {load_ab()} "
                f"for (int _i = 0; _i < {half}; _i++) _r.{dfld}[_i] = {sat}((int32_t)_a.i16[_i]); "
                f"for (int _i = 0; _i < {half}; _i++) _r.{dfld}[{half} + _i] = {sat}((int32_t)_b.i16[_i]); "
                f"{store_r()} }}"
            ]

        if m == "packssdw":
            half = nbytes // 4
            return [
                f"{{ {load_ab()} "
                f"for (int _i = 0; _i < {half}; _i++) _r.i16[_i] = vm_sat_i16(_a.i32[_i]); "
                f"for (int _i = 0; _i < {half}; _i++) _r.i16[{half} + _i] = vm_sat_i16(_b.i32[_i]); "
                f"{store_r()} }}"
            ]

        # 3DNow! / 3DNow!+ (64-bit MMX 2xfloat32 used in d3dx9_43.dll CPUID dispatch)
        if is_mm and m in ("pfrcp", "pfrsqrt", "pf2id", "pi2fd", "pi2fw", "pswapd"):
            load_b = f"XmmReg _b = {self._read_vec64(ops[1])}; XmmReg _r = {{0}};"
            if m == "pfrcp":
                body = "float _x = 1.0f / _b.f32[0]; _r.f32[0] = _x; _r.f32[1] = _x;"
            elif m == "pfrsqrt":
                body = "float _x = 1.0f / sqrtf(fabsf(_b.f32[0])); _r.f32[0] = _x; _r.f32[1] = _x;"
            elif m == "pf2id":
                body = "_r.i32[0] = vm_sse_trunc_i32((double)_b.f32[0]); _r.i32[1] = vm_sse_trunc_i32((double)_b.f32[1]);"
            elif m == "pi2fd":
                body = "_r.f32[0] = (float)_b.i32[0]; _r.f32[1] = (float)_b.i32[1];"
            elif m == "pi2fw":
                body = "_r.f32[0] = (float)_b.i16[0]; _r.f32[1] = (float)_b.i16[2];"
            else:  # pswapd
                body = "_r.u32[0] = _b.u32[1]; _r.u32[1] = _b.u32[0];"
            return [f"{{ {load_b} {body} {store_r()} }}"]

        if is_mm and m in (
            "pfadd", "pfsub", "pfsubr", "pfmul", "pfacc", "pfnacc", "pfpnacc",
            "pfmin", "pfmax", "pfcmpeq", "pfcmpge", "pfcmpgt",
            "pfrcpit1", "pfrcpit2", "pfrsqit1",
        ):
            if m == "pfadd":
                body = "_r.f32[0] = _a.f32[0] + _b.f32[0]; _r.f32[1] = _a.f32[1] + _b.f32[1];"
            elif m == "pfsub":
                body = "_r.f32[0] = _a.f32[0] - _b.f32[0]; _r.f32[1] = _a.f32[1] - _b.f32[1];"
            elif m == "pfsubr":
                body = "_r.f32[0] = _b.f32[0] - _a.f32[0]; _r.f32[1] = _b.f32[1] - _a.f32[1];"
            elif m == "pfmul" or m == "pfrcpit2":
                body = "_r.f32[0] = _a.f32[0] * _b.f32[0]; _r.f32[1] = _a.f32[1] * _b.f32[1];"
            elif m == "pfacc":
                body = "_r.f32[0] = _a.f32[0] + _a.f32[1]; _r.f32[1] = _b.f32[0] + _b.f32[1];"
            elif m == "pfnacc":
                body = "_r.f32[0] = _a.f32[0] - _a.f32[1]; _r.f32[1] = _b.f32[0] - _b.f32[1];"
            elif m == "pfpnacc":
                body = "_r.f32[0] = _a.f32[0] - _a.f32[1]; _r.f32[1] = _b.f32[0] + _b.f32[1];"
            elif m == "pfmin":
                body = "_r.f32[0] = vm_sse_minf32(_a.f32[0], _b.f32[0]); _r.f32[1] = vm_sse_minf32(_a.f32[1], _b.f32[1]);"
            elif m == "pfmax":
                body = "_r.f32[0] = vm_sse_maxf32(_a.f32[0], _b.f32[0]); _r.f32[1] = vm_sse_maxf32(_a.f32[1], _b.f32[1]);"
            elif m == "pfcmpeq":
                body = "_r.u32[0] = (_a.f32[0] == _b.f32[0]) ? 0xFFFFFFFFu : 0u; _r.u32[1] = (_a.f32[1] == _b.f32[1]) ? 0xFFFFFFFFu : 0u;"
            elif m == "pfcmpge":
                body = "_r.u32[0] = (_a.f32[0] >= _b.f32[0]) ? 0xFFFFFFFFu : 0u; _r.u32[1] = (_a.f32[1] >= _b.f32[1]) ? 0xFFFFFFFFu : 0u;"
            elif m == "pfcmpgt":
                body = "_r.u32[0] = (_a.f32[0] > _b.f32[0]) ? 0xFFFFFFFFu : 0u; _r.u32[1] = (_a.f32[1] > _b.f32[1]) ? 0xFFFFFFFFu : 0u;"
            elif m == "pfrcpit1":
                body = "_r.f32[0] = 2.0f - _a.f32[0] * _b.f32[0]; _r.f32[1] = 2.0f - _a.f32[1] * _b.f32[1];"
            else:  # pfrsqit1
                body = "_r.f32[0] = 0.5f * (3.0f - _a.f32[0] * _b.f32[0]); _r.f32[1] = 0.5f * (3.0f - _a.f32[1] * _b.f32[1]);"
            return [f"{{ {load_ab()} {body} {store_r()} }}"]

        return None

    # ------------------------------------------------------------------
    # Function & Module Sharded C11 Emitter
    # ------------------------------------------------------------------
    def emit_function(self, func: FunctionCFG) -> str:
        live_map = compute_function_flag_liveness(func)
        sorted_vas = sorted(func.blocks.keys())

        # Ensure entry block is emitted first!
        if sorted_vas and sorted_vas[0] != func.entry_va and func.entry_va in func.blocks:
            sorted_vas.remove(func.entry_va)
            sorted_vas.insert(0, func.entry_va)

        used_labels: Set[int] = set()
        block_lines: List[Tuple[int, List[str]]] = []

        for idx, bva in enumerate(sorted_vas):
            blk = func.blocks[bva]
            next_emitted_va = sorted_vas[idx + 1] if idx + 1 < len(sorted_vas) else -1
            blines: List[str] = []
            for ins in blk.insns:
                live = live_map.get(ins.va, ALL_FLAGS)
                stmts = self.emit_insn(ins, live, func.entry_va, func.blocks, blk, used_labels)
                if self.emit_comments:
                    blines.append(f"  /* 0x{ins.va:08X}: {ins.raw_mnemonic} {ins.op_str} */")
                for st in stmts:
                    blines.append(f"  {st}")
            # Handle block fallthrough if not terminated by unconditional control transfer
            if blk.insns:
                last = blk.insns[-1]
                if last.mnemonic not in ("ret", "jmp", "int3", "ud2"):
                    nva = last.next_va
                    if nva in blk.tail_calls and nva in self.known_funcs and nva != func.entry_va:
                        blines.append(f"  VM_MUSTTAIL return sub_{nva:08X}(ctx);")
                    elif nva in func.blocks:
                        if nva != next_emitted_va:
                            used_labels.add(nva)
                            blines.append(f"  goto L_{nva:08X};")
                    elif nva in self.known_funcs and nva != func.entry_va:
                        blines.append(f"  VM_MUSTTAIL return sub_{nva:08X}(ctx);")
                    else:
                        blines.append(f"  vm_icall(ctx, 0x{nva:08X}u); return;")
            else:
                blines.append("  return;")
            block_lines.append((bva, blines))

        lines: List[str] = [f"void {func.name}(X86Ctx *__restrict ctx) {{"]
        for bva, blines in block_lines:
            if bva in used_labels:
                lines.append(f"L_{bva:08X}:;")
            lines.extend(blines)
        lines.append("}")
        self.stats.funcs_emitted += 1
        return "\n".join(lines)


def emit_module_shards(
    cfg: ModuleCFG,
    out_dir: str,
    prefix: str,
    table_symbol: str,
    count_symbol: str,
    shard_size: int = 300,
    emit_comments: bool = False,
) -> Tuple[List[str], CodeGenStats]:
    """Emit sharded C11 files and function dispatch table for a single ModuleCFG.

    Returns (list_of_generated_c_paths_relative_to_out_dir, stats).
    """
    os.makedirs(out_dir, exist_ok=True)
    write_recomp_helpers_h(os.path.join(out_dir, "recomp_helpers.h"))

    known_funcs = set(cfg.functions.keys())
    gen = CCodeGen(known_funcs=known_funcs, emit_comments=emit_comments)

    func_vas = sorted(cfg.functions.keys())
    generated_c_files: List[str] = []

    num_shards = (len(func_vas) + shard_size - 1) // shard_size if func_vas else 0
    for sidx in range(num_shards):
        chunk_vas = func_vas[sidx * shard_size : (sidx + 1) * shard_size]
        fname = f"{prefix}_shard_{sidx:04d}.c"
        fpath = os.path.join(out_dir, fname)

        parts: List[str] = [
            f"/* Auto-generated by lb3-clean recomp32 ({cfg.pe.name}, shard {sidx}/{num_shards}) */",
            '#include "recomp_helpers.h"',
            '#include "all_funcs.h"',
            "",
        ]
        for va in chunk_vas:
            parts.append(gen.emit_function(cfg.functions[va]))
            parts.append("")

        with open(fpath, "w", encoding="utf-8", newline="\n") as fp:
            fp.write("\n".join(parts))
        generated_c_files.append(fname)

    # Emit dispatch table C file with exact non-static exported symbols + {0, NULL} sentinel.
    table_fname = f"{prefix}_table.c"
    table_path = os.path.join(out_dir, table_fname)
    tlines: List[str] = [
        f"/* Auto-generated function dispatch table for {cfg.pe.name} */",
        '#include "recomp_abi.h"',
        '#include "all_funcs.h"',
        "",
        f"const VmFuncEntry {table_symbol}[] = {{",
    ]
    for va in func_vas:
        tlines.append(f"    {{ 0x{va:08X}u, sub_{va:08X} }},")
    tlines.append("    { 0u, NULL }")
    tlines.append("};")
    tlines.append("")
    tlines.append(f"const size_t {count_symbol} = {len(func_vas)}u;")
    tlines.append("")

    with open(table_path, "w", encoding="utf-8", newline="\n") as fp:
        fp.write("\n".join(tlines))
    generated_c_files.append(table_fname)

    return generated_c_files, gen.stats


def write_all_funcs_header(
    out_dir: str,
    all_func_vas: Sequence[int],
    table_decls: Sequence[Tuple[str, str]],
) -> str:
    """Write generated/all_funcs.h with forward declarations for all lifted functions and tables."""
    path = os.path.join(out_dir, "all_funcs.h")
    lines: List[str] = [
        "/* Auto-generated forward declarations for all lifted x86-32 functions */",
        "#pragma once",
        '#include "recomp_abi.h"',
        "",
        "#ifdef __cplusplus",
        'extern "C" {',
        "#endif",
        "",
    ]
    for tbl_sym, cnt_sym in table_decls:
        lines.append(f"extern const VmFuncEntry {tbl_sym}[];")
        lines.append(f"extern const size_t {cnt_sym};")
    lines.append("")
    for va in sorted(set(all_func_vas)):
        lines.append(f"void sub_{va:08X}(X86Ctx *ctx);")
    lines.append("")
    lines.append("#ifdef __cplusplus")
    lines.append("}")
    lines.append("#endif")
    lines.append("")

    with open(path, "w", encoding="utf-8", newline="\n") as fp:
        fp.write("\n".join(lines))
    return path


def write_cmake_sources(out_dir: str, rel_c_files: Sequence[str]) -> str:
    """Write generated/generated_sources.cmake listing all generated C files."""
    path = os.path.join(out_dir, "generated_sources.cmake")
    lines: List[str] = [
        "# Auto-generated by lb3-clean recomp32",
        "set(LB3_GENERATED_SOURCES",
    ]
    for f in rel_c_files:
        lines.append(f'    "${{CMAKE_CURRENT_LIST_DIR}}/{f}"')
    lines.append(")")
    lines.append("")
    with open(path, "w", encoding="utf-8", newline="\n") as fp:
        fp.write("\n".join(lines))
    return path
