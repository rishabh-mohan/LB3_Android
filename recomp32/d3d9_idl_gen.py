#!/usr/bin/env python3
"""
Clean-room D3D9 COM IDL parser and 32-to-64-bit x86 thunk generator for lb3-clean.

Parses public DXVK d3d9.h DECLARE_INTERFACE_ definitions for the 15 concrete
D3D9 COM interfaces, cross-verifies inherited vtable layouts against IUnknown,
IDirect3DResource9, and IDirect3DBaseTexture9, routes hand-written hooks from
gfx/d3d9_internal.h, enforces strict 32/64-bit ABI safety on all auto-generated
thunks, and emits gfx/d3d9_gen.cpp.
"""

from __future__ import annotations

import argparse
import re
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Set, Tuple


EXPECTED_CONCRETE_INTERFACES: List[Tuple[str, int]] = [
    ("IDirect3D9", 17),
    ("IDirect3DDevice9", 119),
    ("IDirect3DSwapChain9", 10),
    ("IDirect3DSurface9", 17),
    ("IDirect3DTexture9", 22),
    ("IDirect3DCubeTexture9", 22),
    ("IDirect3DVolumeTexture9", 22),
    ("IDirect3DVolume9", 11),
    ("IDirect3DVertexBuffer9", 14),
    ("IDirect3DIndexBuffer9", 14),
    ("IDirect3DVertexDeclaration9", 5),
    ("IDirect3DVertexShader9", 5),
    ("IDirect3DPixelShader9", 5),
    ("IDirect3DStateBlock9", 6),
    ("IDirect3DQuery9", 8),
]

CONCRETE_IFACE_SET: Set[str] = {name for name, _ in EXPECTED_CONCRETE_INTERFACES}

ABSTRACT_BASE_SLOTS: Dict[str, int] = {
    "IDirect3DResource9": 11,
    "IDirect3DBaseTexture9": 17,
}

EXPECTED_RESOURCE_SUBCLASSES: Set[str] = {
    "IDirect3DSurface9",
    "IDirect3DTexture9",
    "IDirect3DCubeTexture9",
    "IDirect3DVolumeTexture9",
    "IDirect3DVertexBuffer9",
    "IDirect3DIndexBuffer9",
}

IUNKNOWN_PREFIX: List[Tuple[str, str, int]] = [
    ("QueryInterface", "HRESULT", 2),
    ("AddRef", "ULONG", 0),
    ("Release", "ULONG", 0),
]

# Types whose 32-bit and 64-bit layouts or handle semantics differ and MUST
# never appear in an auto-generated thunk (must be hand-hooked in d3d9_host.cpp).
FORBIDDEN_ABI_TYPES: Set[str] = {
    "HWND",
    "HMONITOR",
    "HDC",
    "HANDLE",
    "D3DPRESENT_PARAMETERS",
    "D3DDEVICE_CREATION_PARAMETERS",
    "D3DADAPTER_IDENTIFIER9",
    "D3DLOCKED_RECT",
    "D3DLOCKED_BOX",
}

C_TYPE_MODIFIERS: Set[str] = {
    "const",
    "volatile",
    "struct",
    "enum",
    "unsigned",
    "signed",
    "long",
    "short",
}

C_PRIMITIVE_TYPES: Set[str] = {
    "void",
    "char",
    "short",
    "int",
    "long",
    "float",
    "double",
}


@dataclass(frozen=True)
class Param:
    base_type: str
    ptr_depth: int
    is_const: bool
    name: str
    raw: str

    @property
    def cpp_type(self) -> str:
        prefix = "const " if self.is_const else ""
        if self.ptr_depth == 0:
            return f"{prefix}{self.base_type}"
        return f"{prefix}{self.base_type} {'*' * self.ptr_depth}"

    @property
    def sig_key(self) -> Tuple[str, int, bool]:
        return (self.base_type, self.ptr_depth, self.is_const)


@dataclass(frozen=True)
class Method:
    name: str
    ret_type: str
    params: Tuple[Param, ...]

    @property
    def sig_key(self) -> Tuple[str, str, Tuple[Tuple[str, int, bool], ...]]:
        return (self.name, self.ret_type, tuple(p.sig_key for p in self.params))


@dataclass(frozen=True)
class InterfaceDef:
    name: str
    base: str
    methods: Tuple[Method, ...]


def strip_c_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.DOTALL)
    text = re.sub(r"//[^\n]*", "", text)
    return text


def parse_param(raw_param: str, param_idx: int) -> Param:
    cleaned = " ".join(raw_param.strip().split())
    tokens = re.findall(r"\*|[A-Za-z_][A-Za-z0-9_]*", cleaned)
    if not tokens:
        raise ValueError(f"Empty parameter token list from {raw_param!r}")

    if "*" in tokens:
        if tokens[-1] == "*" or tokens[-1] in ("const", "volatile"):
            name = f"arg{param_idx}"
            type_tokens = tokens
        else:
            name = tokens[-1]
            type_tokens = tokens[:-1]
    else:
        if len(tokens) == 1:
            name = f"arg{param_idx}"
            type_tokens = tokens
        elif tokens[-1] in (C_TYPE_MODIFIERS | C_PRIMITIVE_TYPES):
            name = f"arg{param_idx}"
            type_tokens = tokens
        elif len(tokens) == 2 and tokens[0] in ("const", "volatile", "struct", "enum"):
            name = f"arg{param_idx}"
            type_tokens = tokens
        else:
            name = tokens[-1]
            type_tokens = tokens[:-1]

    ptr_depth = type_tokens.count("*")
    is_const = "const" in type_tokens
    base_tokens = [
        t for t in type_tokens if t not in ("*", "const", "volatile", "struct", "enum")
    ]
    if not base_tokens:
        raise ValueError(f"Could not determine base type from parameter {raw_param!r}")
    base_type = " ".join(base_tokens)
    return Param(
        base_type=base_type,
        ptr_depth=ptr_depth,
        is_const=is_const,
        name=name,
        raw=cleaned,
    )


def parse_param_list(raw_arg_list: str) -> Tuple[Param, ...]:
    s = " ".join(raw_arg_list.strip().split())
    if s == "THIS":
        return ()
    m = re.match(r"^THIS_\s*(.+)$", s)
    if not m:
        raise ValueError(f"Expected THIS or THIS_ in parameter list: {raw_arg_list!r}")
    rest = m.group(1).strip()
    if not rest or rest == "void":
        return ()
    parts = [p.strip() for p in rest.split(",")]
    return tuple(parse_param(part, i + 1) for i, part in enumerate(parts))


def parse_interface_body(iface_name: str, body: str) -> Tuple[Method, ...]:
    clean = strip_c_comments(body)
    methods: List[Method] = []
    stmt_re = re.compile(
        r"^(STDMETHOD_?)\s*\(\s*([^)]+)\s*\)\s*\(\s*([^)]*)\s*\)\s*(?:PURE)?$"
    )
    for raw_stmt in clean.split(";"):
        stmt = " ".join(raw_stmt.strip().split())
        if not stmt:
            continue
        m = stmt_re.match(stmt)
        if not m:
            raise ValueError(
                f"Unrecognized declaration inside {iface_name}: {stmt!r}"
            )
        macro, head, args_str = m.group(1), m.group(2).strip(), m.group(3)
        if macro == "STDMETHOD":
            ret_type = "HRESULT"
            method_name = head
        else:
            head_parts = [p.strip() for p in head.split(",")]
            if len(head_parts) != 2:
                raise ValueError(
                    f"Invalid STDMETHOD_ head in {iface_name}: {head!r}"
                )
            ret_type, method_name = head_parts[0], head_parts[1]
            # Normalize return type whitespace (e.g. strip redundant spaces)
            ret_type = " ".join(ret_type.split())
        params = parse_param_list(args_str)
        methods.append(Method(name=method_name, ret_type=ret_type, params=params))
    return tuple(methods)


def parse_d3d9_header(header_path: Path) -> Dict[str, InterfaceDef]:
    text = header_path.read_text(encoding="utf-8", errors="replace")
    iface_re = re.compile(
        r"DECLARE_INTERFACE_\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*,\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)\s*\{(.*?)\}\s*;",
        flags=re.DOTALL,
    )
    interfaces: Dict[str, InterfaceDef] = {}
    for m in iface_re.finditer(text):
        name, base, body = m.group(1), m.group(2), m.group(3)
        if name.endswith("9Ex"):
            continue
        if name in interfaces:
            raise ValueError(f"Duplicate DECLARE_INTERFACE_ for {name}")
        methods = parse_interface_body(name, body)
        interfaces[name] = InterfaceDef(name=name, base=base, methods=methods)
    return interfaces


def parse_internal_hooks(internal_header_path: Path) -> Tuple[Set[str], Dict[Tuple[str, str], str]]:
    text = strip_c_comments(internal_header_path.read_text(encoding="utf-8"))
    hook_re = re.compile(
        r"\bvoid\s+(d3d9_hook_([A-Za-z0-9]+)_([A-Za-z0-9_]+))\s*\(\s*X86Ctx\s*\*\s*[A-Za-z_][A-Za-z0-9_]*\s*\)\s*;"
    )
    shared_hooks: Set[str] = set()
    iface_hooks: Dict[Tuple[str, str], str] = {}
    for m in hook_re.finditer(text):
        fn_name, scope, method_name = m.group(1), m.group(2), m.group(3)
        if scope in ("IUnknown", "Resource"):
            shared_hooks.add(fn_name)
        else:
            key = (scope, method_name)
            if key in iface_hooks:
                raise ValueError(f"Duplicate hook declaration for {key}: {fn_name}")
            iface_hooks[key] = fn_name
    return shared_hooks, iface_hooks


def verify_interfaces(interfaces: Dict[str, InterfaceDef]) -> Set[str]:
    # Verify abstract bases first
    for base_name, expected_count in ABSTRACT_BASE_SLOTS.items():
        assert base_name in interfaces, f"Missing abstract base {base_name} in d3d9.h"
        actual = len(interfaces[base_name].methods)
        assert actual == expected_count, (
            f"{base_name}: expected {expected_count} slots, got {actual}"
        )

    # Verify IUnknown prefix on all parsed interfaces
    for iface_name, idef in interfaces.items():
        assert len(idef.methods) >= 3, f"{iface_name}: fewer than 3 IUnknown slots"
        for slot, (exp_name, exp_ret, exp_nparams) in enumerate(IUNKNOWN_PREFIX):
            m = idef.methods[slot]
            assert m.name == exp_name and m.ret_type == exp_ret and len(m.params) == exp_nparams, (
                f"{iface_name} slot {slot}: expected IUnknown::{exp_name}({exp_nparams}) -> {exp_ret}, "
                f"got {m.name}({len(m.params)}) -> {m.ret_type}"
            )

    # Verify IDirect3DBaseTexture9 inherits IDirect3DResource9 slot-for-slot
    res_methods = interfaces["IDirect3DResource9"].methods
    basetex_methods = interfaces["IDirect3DBaseTexture9"].methods
    assert interfaces["IDirect3DBaseTexture9"].base == "IDirect3DResource9"
    for slot, rm in enumerate(res_methods):
        bm = basetex_methods[slot]
        assert bm.sig_key == rm.sig_key, (
            f"IDirect3DBaseTexture9 slot {slot} mismatch vs IDirect3DResource9: "
            f"{bm.sig_key} != {rm.sig_key}"
        )

    # Verify all 15 concrete interfaces and their inherited prefixes
    resource_subclasses: Set[str] = set()
    for iface_name, expected_count in EXPECTED_CONCRETE_INTERFACES:
        assert iface_name in interfaces, f"Missing concrete interface {iface_name} in d3d9.h"
        idef = interfaces[iface_name]
        actual = len(idef.methods)
        assert actual == expected_count, (
            f"{iface_name}: expected {expected_count} slots, got {actual}"
        )
        if idef.base == "IDirect3DResource9":
            resource_subclasses.add(iface_name)
            for slot, rm in enumerate(res_methods):
                cm = idef.methods[slot]
                assert cm.sig_key == rm.sig_key, (
                    f"{iface_name} slot {slot} mismatch vs IDirect3DResource9: "
                    f"{cm.sig_key} != {rm.sig_key}"
                )
        elif idef.base == "IDirect3DBaseTexture9":
            resource_subclasses.add(iface_name)
            for slot, bm in enumerate(basetex_methods):
                cm = idef.methods[slot]
                assert cm.sig_key == bm.sig_key, (
                    f"{iface_name} slot {slot} mismatch vs IDirect3DBaseTexture9: "
                    f"{cm.sig_key} != {bm.sig_key}"
                )
        else:
            assert idef.base == "IUnknown", (
                f"{iface_name}: unexpected base interface {idef.base}"
            )

    assert resource_subclasses == EXPECTED_RESOURCE_SUBCLASSES, (
        f"Resource subclass set mismatch: {resource_subclasses} != {EXPECTED_RESOURCE_SUBCLASSES}"
    )
    return resource_subclasses


def resolve_hook(
    iface_name: str,
    method_name: str,
    is_resource_subclass: bool,
    shared_hooks: Set[str],
    iface_hooks: Dict[Tuple[str, str], str],
) -> Optional[str]:
    if (iface_name, method_name) in iface_hooks:
        return iface_hooks[(iface_name, method_name)]
    if method_name in ("QueryInterface", "AddRef", "Release"):
        fn = f"d3d9_hook_IUnknown_{method_name}"
        assert fn in shared_hooks, f"Missing {fn} in d3d9_internal.h"
        return fn
    if is_resource_subclass and method_name in ("SetPrivateData", "GetPrivateData"):
        fn = f"d3d9_hook_Resource_{method_name}"
        assert fn in shared_hooks, f"Missing {fn} in d3d9_internal.h"
        return fn
    return None


def assert_abi_safe(iface_name: str, method: Method) -> None:
    ret_tokens = set(re.findall(r"[A-Za-z_][A-Za-z0-9_]*", method.ret_type))
    bad_ret = ret_tokens & FORBIDDEN_ABI_TYPES
    if bad_ret or "*" in method.ret_type:
        raise AssertionError(
            f"ABI-unsafe non-hooked return type on {iface_name}::{method.name}: "
            f"{method.ret_type!r}"
        )

    for p in method.params:
        if p.base_type in FORBIDDEN_ABI_TYPES:
            raise AssertionError(
                f"ABI-unsafe non-hooked parameter on {iface_name}::{method.name}: "
                f"{p.raw!r} (forbidden type {p.base_type})"
            )
        if p.base_type == "void" and p.ptr_depth >= 2:
            raise AssertionError(
                f"ABI-unsafe void** parameter on non-hooked method "
                f"{iface_name}::{method.name}: {p.raw!r}"
            )
        if p.ptr_depth >= 2 and not p.base_type.startswith("IDirect3D"):
            raise AssertionError(
                f"ABI-unsafe double-pointer parameter on non-hooked method "
                f"{iface_name}::{method.name}: {p.raw!r}"
            )
        if p.ptr_depth > 2:
            raise AssertionError(
                f"Unsupported pointer indirection ({p.ptr_depth}) on "
                f"{iface_name}::{method.name}: {p.raw!r}"
            )


def generate_thunk(iface_name: str, method: Method) -> str:
    assert_abi_safe(iface_name, method)

    nargs = 1 + len(method.params)
    lines: List[str] = []
    lines.append(f"static void thunk_{iface_name}_{method.name}(X86Ctx *ctx) {{")
    lines.append(f"    auto *self = com_unwrap_as<{iface_name}>(vm_arg(ctx, 0u));")
    lines.append("    if (!self) {")
    if method.ret_type == "HRESULT":
        lines.append(
            f"        vm_ret_stdcall(ctx, static_cast<uint32_t>(D3DERR_INVALIDCALL), {nargs}u);"
        )
        lines.append("        return;")
    elif method.ret_type == "void":
        lines.append(f"        ctx->esp += 4u + 4u * {nargs}u;")
        lines.append("        return;")
    elif method.ret_type == "float":
        lines.append("        vm_fpu_push(ctx, 0.0);")
        lines.append(f"        ctx->esp += 4u + 4u * {nargs}u;")
        lines.append("        return;")
    else:
        lines.append(f"        vm_ret_stdcall(ctx, 0u, {nargs}u);")
        lines.append("        return;")
    lines.append("    }")

    pre_lines: List[str] = []
    call_args: List[str] = []
    post_lines: List[str] = []

    for i, p in enumerate(method.params, start=1):
        if p.ptr_depth == 0 and p.base_type == "float":
            call_args.append(f"vm_argf(ctx, {i}u)")
        elif p.ptr_depth == 0 and p.base_type in ("REFGUID", "REFIID"):
            pre_lines.append(f"    uint32_t guid_va_{i} = vm_arg(ctx, {i}u);")
            call_args.append(
                f"(guid_va_{i} ? *static_cast<const GUID *>(vm_ptr(guid_va_{i})) : kZeroGuid)"
            )
        elif p.ptr_depth == 1 and p.base_type.startswith("IDirect3D"):
            call_args.append(f"com_unwrap_as<{p.base_type}>(vm_arg(ctx, {i}u))")
        elif p.ptr_depth == 2 and p.base_type.startswith("IDirect3D"):
            assert method.ret_type == "HRESULT", (
                f"COM out-pointer on non-HRESULT method {iface_name}::{method.name}"
            )
            pre_lines.append(f"    uint32_t out_va_{i} = vm_arg(ctx, {i}u);")
            pre_lines.append(f"    {p.base_type} *out_{i} = nullptr;")
            call_args.append(f"(out_va_{i} ? &out_{i} : nullptr)")
            if p.base_type in ("IDirect3DBaseTexture9", "IDirect3DResource9"):
                wrap_expr = f"com_wrap_resource(out_{i})"
            else:
                assert p.base_type in CONCRETE_IFACE_SET, (
                    f"Unknown COM out-pointer interface {p.base_type} on "
                    f"{iface_name}::{method.name}"
                )
                wrap_expr = f"com_wrap(out_{i}, D3D9_IFACE_{p.base_type})"
            post_lines.append(f"    if (out_va_{i})")
            post_lines.append(
                f"        vm_w32(out_va_{i}, (SUCCEEDED(res) && out_{i}) ? {wrap_expr} : 0u);"
            )
        elif p.ptr_depth == 1:
            call_args.append(
                f"static_cast<{p.cpp_type}>(vm_ptr(vm_arg(ctx, {i}u)))"
            )
        elif p.ptr_depth == 0:
            call_args.append(f"static_cast<{p.cpp_type}>(vm_arg(ctx, {i}u))")
        else:
            raise AssertionError(
                f"Unhandled parameter {p.raw!r} on {iface_name}::{method.name}"
            )

    lines.extend(pre_lines)
    args_joined = ", ".join(call_args)

    if method.ret_type == "void":
        lines.append(f"    self->{method.name}({args_joined});")
        lines.extend(post_lines)
        lines.append(f"    ctx->esp += 4u + 4u * {nargs}u;")
    elif method.ret_type == "float":
        lines.append(f"    float res = self->{method.name}({args_joined});")
        lines.extend(post_lines)
        lines.append("    vm_fpu_push(ctx, static_cast<double>(res));")
        lines.append(f"    ctx->esp += 4u + 4u * {nargs}u;")
    else:
        lines.append(f"    {method.ret_type} res = self->{method.name}({args_joined});")
        lines.extend(post_lines)
        lines.append(
            f"    vm_ret_stdcall(ctx, static_cast<uint32_t>(res), {nargs}u);"
        )

    lines.append("}")
    return "\n".join(lines)


def generate_cpp(
    interfaces: Dict[str, InterfaceDef],
    resource_subclasses: Set[str],
    shared_hooks: Set[str],
    iface_hooks: Dict[Tuple[str, str], str],
) -> Tuple[str, List[Tuple[str, int, int, int]]]:
    matched_iface_hooks: Set[Tuple[str, str]] = set()
    thunk_sections: List[str] = []
    vtable_sections: List[str] = []
    reg_lines: List[str] = []
    stats: List[Tuple[str, int, int, int]] = []

    for iface_name, expected_slots in EXPECTED_CONCRETE_INTERFACES:
        idef = interfaces[iface_name]
        is_res = iface_name in resource_subclasses
        iface_thunks: List[str] = []
        vtable_entries: List[str] = []
        hooked_count = 0
        auto_count = 0

        for slot, method in enumerate(idef.methods):
            hook_fn = resolve_hook(
                iface_name, method.name, is_res, shared_hooks, iface_hooks
            )
            if hook_fn is not None:
                if (iface_name, method.name) in iface_hooks:
                    matched_iface_hooks.add((iface_name, method.name))
                vtable_entries.append(
                    f"    {hook_fn}, /* [{slot}] {method.name} */"
                )
                hooked_count += 1
            else:
                thunk_fn = f"thunk_{iface_name}_{method.name}"
                iface_thunks.append(generate_thunk(iface_name, method))
                vtable_entries.append(
                    f"    {thunk_fn}, /* [{slot}] {method.name} */"
                )
                auto_count += 1

        assert len(vtable_entries) == expected_slots
        stats.append((iface_name, expected_slots, hooked_count, auto_count))

        if iface_thunks:
            thunk_sections.append(
                f"/* ==================== {iface_name} auto-generated thunks ==================== */\n\n"
                + "\n\n".join(iface_thunks)
            )

        vtable_sections.append(
            f"static HostThunkFn g_vt_{iface_name}[{expected_slots}] = {{\n"
            + "\n".join(vtable_entries)
            + "\n};"
        )
        reg_lines.append(
            f"    com_proxy_register_vtable(D3D9_IFACE_{iface_name},\n"
            f"        com_alloc_vtable({expected_slots}, g_vt_{iface_name}, \"{iface_name}\"));"
        )

    unused_hooks = set(iface_hooks.keys()) - matched_iface_hooks
    assert not unused_hooks, (
        f"Hook(s) declared in d3d9_internal.h did not match any D3D9 method: "
        f"{sorted(unused_hooks)}"
    )

    out_parts: List[str] = [
        "/*",
        " * AUTO-GENERATED FILE - DO NOT EDIT BY HAND.",
        " * Generated by recomp32/d3d9_idl_gen.py from public DXVK d3d9.h",
        " * and gfx/d3d9_internal.h hook declarations.",
        " */",
        '#include "d3d9_internal.h"',
        "",
        "[[maybe_unused]] static const GUID kZeroGuid{};",
        "",
        "\n\n".join(thunk_sections),
        "",
        "/* ==================== COM Vtable Dispatch Tables ==================== */",
        "",
        "\n\n".join(vtable_sections),
        "",
        "void d3d9_register_generated_vtables(void) {",
        *reg_lines,
        "}",
        "",
    ]
    return "\n".join(out_parts), stats


def resolve_default_header(repo_root: Path) -> Path:
    repo_dxvk = (
        repo_root
        / "android"
        / "third_party"
        / "dxvk"
        / "include"
        / "native"
        / "directx"
        / "d3d9.h"
    )
    if repo_dxvk.is_file():
        return repo_dxvk
    raise FileNotFoundError(
        f"Could not find d3d9.h at {repo_dxvk}; pass --header <path-to-d3d9.h>"
    )


def main(argv: Optional[Sequence[str]] = None) -> int:
    repo_root = Path(__file__).resolve().parent.parent

    parser = argparse.ArgumentParser(
        description="Generate 32-to-64-bit D3D9 COM thunks and vtables from DXVK d3d9.h"
    )
    parser.add_argument(
        "--header",
        type=Path,
        default=None,
        help="Path to DXVK d3d9.h (default: android/third_party/dxvk/include/native/directx/d3d9.h)",
    )
    parser.add_argument(
        "--internal-header",
        type=Path,
        default=repo_root / "gfx" / "d3d9_internal.h",
        help="Path to gfx/d3d9_internal.h for hook declarations",
    )
    parser.add_argument(
        "--out",
        type=Path,
        default=repo_root / "gfx" / "d3d9_gen.cpp",
        help="Output C++ source path (default: <repo_root>/gfx/d3d9_gen.cpp)",
    )
    args = parser.parse_args(argv)

    header_path = args.header if args.header is not None else resolve_default_header(repo_root)
    internal_header_path = args.internal_header
    out_path = args.out

    interfaces = parse_d3d9_header(header_path)
    resource_subclasses = verify_interfaces(interfaces)
    shared_hooks, iface_hooks = parse_internal_hooks(internal_header_path)

    cpp_text, stats = generate_cpp(
        interfaces, resource_subclasses, shared_hooks, iface_hooks
    )

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(cpp_text, encoding="utf-8", newline="\n")

    total_slots = sum(s[1] for s in stats)
    total_hooked = sum(s[2] for s in stats)
    total_auto = sum(s[3] for s in stats)

    print(f"Header : {header_path}")
    print(f"Hooks  : {internal_header_path}")
    print(f"Output : {out_path}")
    print()
    print(f"{'Interface':<32} {'Slots':>5} {'Hooked':>7} {'Auto':>7}")
    print("-" * 55)
    for iface_name, slots, hooked, auto in stats:
        print(f"{iface_name:<32} {slots:>5} {hooked:>7} {auto:>7}")
    print("-" * 55)
    print(f"{'TOTAL (15 interfaces)':<32} {total_slots:>5} {total_hooked:>7} {total_auto:>7}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
