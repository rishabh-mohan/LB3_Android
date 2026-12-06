"""PE32 binary loader with base relocation, IAT, export, TLS, and SafeSEH extraction."""

from __future__ import annotations

import os
import struct
from dataclasses import dataclass
from typing import Dict, List, Optional, Set, Tuple

import pefile

IMAGE_SCN_MEM_EXECUTE = 0x20000000
IMAGE_SCN_MEM_READ = 0x40000000
IMAGE_SCN_MEM_WRITE = 0x80000000

IMAGE_REL_BASED_ABSOLUTE = 0
IMAGE_REL_BASED_HIGHLOW = 3


@dataclass(frozen=True)
class SectionInfo:
    name: str
    va: int
    vsize: int
    rsize: int
    chars: int

    @property
    def end_va(self) -> int:
        return self.va + self.vsize

    @property
    def is_exec(self) -> bool:
        return bool(self.chars & IMAGE_SCN_MEM_EXECUTE)

    @property
    def is_read(self) -> bool:
        return bool(self.chars & IMAGE_SCN_MEM_READ)

    @property
    def is_write(self) -> bool:
        return bool(self.chars & IMAGE_SCN_MEM_WRITE)


class PEBinary:
    """Relocated PE32 image in guest 32-bit virtual address space."""

    def __init__(self, path: str, target_base: int, name: Optional[str] = None) -> None:
        self.path = os.path.abspath(path)
        self.name = name or os.path.basename(path)
        self.target_base = target_base & 0xFFFFFFFF

        pe = pefile.PE(self.path, fast_load=False)
        try:
            self.original_base = pe.OPTIONAL_HEADER.ImageBase & 0xFFFFFFFF
            self.delta = (self.target_base - self.original_base) & 0xFFFFFFFF
            self.image_size = pe.OPTIONAL_HEADER.SizeOfImage
            ep_rva = pe.OPTIONAL_HEADER.AddressOfEntryPoint
            self.entry_va = (self.target_base + ep_rva) if ep_rva else 0

            # Build flat relocated memory-mapped image of SizeOfImage bytes.
            raw_img = pe.get_memory_mapped_image()
            if len(raw_img) < self.image_size:
                self.image = bytearray(self.image_size)
                self.image[: len(raw_img)] = raw_img
            else:
                self.image = bytearray(raw_img[: self.image_size])

            # Parse sections.
            self.sections: List[SectionInfo] = []
            self.exec_sections: List[SectionInfo] = []
            self.data_sections: List[SectionInfo] = []
            for s in pe.sections:
                sec_name = s.Name.rstrip(b"\x00").decode("ascii", errors="replace")
                vsize = s.Misc_VirtualSize or s.SizeOfRawData
                info = SectionInfo(
                    name=sec_name,
                    va=self.target_base + s.VirtualAddress,
                    vsize=vsize,
                    rsize=s.SizeOfRawData,
                    chars=s.Characteristics,
                )
                self.sections.append(info)
                if info.is_exec:
                    self.exec_sections.append(info)
                else:
                    self.data_sections.append(info)

            # Apply base relocations and record all HIGHLOW slots.
            self.reloc_map: Dict[int, int] = {}
            self.reloc_vas: Set[int] = set()
            self._apply_relocations(pe)

            # Extract known non-code PE directories (important when .rdata is merged into .text).
            self.non_code_ranges: List[Tuple[int, int]] = []
            self._collect_non_code_dirs(pe)

            # Extract IAT map: relocated slot VA -> (dll_lower, sym_or_ord).
            self.iat_map: Dict[int, Tuple[str, str]] = {}
            self._extract_iat(pe)

            # Extract non-forwarded exports.
            self.exports: List[Tuple[int, str, int]] = []
            self.export_vas: Set[int] = set()
            self._extract_exports(pe)

            # Extract TLS callbacks.
            self.tls_callbacks: List[int] = []
            self._extract_tls(pe)

            # Extract SafeSEH handlers from LOAD_CONFIG.
            self.seh_handlers: List[int] = []
            self._extract_seh(pe)

            # Sort and merge non_code_ranges for fast lookup.
            self.non_code_ranges = self._merge_ranges(self.non_code_ranges)
        finally:
            pe.close()

    def _apply_relocations(self, pe: pefile.PE) -> None:
        if not hasattr(pe, "DIRECTORY_ENTRY_BASERELOC"):
            return
        img = self.image
        img_len = len(img)
        delta = self.delta
        tbase = self.target_base
        reloc_map = self.reloc_map
        reloc_vas = self.reloc_vas

        for block in pe.DIRECTORY_ENTRY_BASERELOC:
            for entry in block.entries:
                if entry.type == IMAGE_REL_BASED_HIGHLOW:
                    rva = entry.rva
                    if 0 <= rva <= img_len - 4:
                        old_val = struct.unpack_from("<I", img, rva)[0]
                        new_val = (old_val + delta) & 0xFFFFFFFF
                        if delta:
                            struct.pack_into("<I", img, rva, new_val)
                        slot_va = tbase + rva
                        reloc_map[slot_va] = new_val
                        reloc_vas.add(slot_va)

    def _collect_non_code_dirs(self, pe: pefile.PE) -> None:
        # Data directories that are strictly data, never executable instructions.
        # 0: EXPORT, 1: IMPORT, 2: RESOURCE, 4: SECURITY, 5: BASERELOC,
        # 6: DEBUG, 9: TLS, 10: LOAD_CONFIG, 12: IAT, 13: DELAY_IMPORT
        data_dir_indices = (0, 1, 2, 5, 6, 9, 10, 12, 13)
        tbase = self.target_base
        for idx in data_dir_indices:
            if idx < len(pe.OPTIONAL_HEADER.DATA_DIRECTORY):
                d = pe.OPTIONAL_HEADER.DATA_DIRECTORY[idx]
                if d.VirtualAddress and d.Size:
                    self.non_code_ranges.append(
                        (tbase + d.VirtualAddress, tbase + d.VirtualAddress + d.Size)
                    )

    def _extract_iat(self, pe: pefile.PE) -> None:
        if not hasattr(pe, "DIRECTORY_ENTRY_IMPORT"):
            return
        for entry in pe.DIRECTORY_ENTRY_IMPORT:
            dll_name = entry.dll.decode("ascii", errors="replace").lower()
            for imp in entry.imports:
                if imp.address is None:
                    continue
                slot_va = (imp.address + self.delta) & 0xFFFFFFFF
                if imp.name:
                    sym = imp.name.decode("ascii", errors="replace")
                else:
                    sym = f"ord_{imp.ordinal}"
                self.iat_map[slot_va] = (dll_name, sym)
                self.non_code_ranges.append((slot_va, slot_va + 4))

    def _extract_exports(self, pe: pefile.PE) -> None:
        if not hasattr(pe, "DIRECTORY_ENTRY_EXPORT"):
            return
        exp_dir = pe.OPTIONAL_HEADER.DATA_DIRECTORY[0]
        ed_start = self.target_base + exp_dir.VirtualAddress
        ed_end = ed_start + exp_dir.Size
        for sym in pe.DIRECTORY_ENTRY_EXPORT.symbols:
            if not sym.address:
                continue
            va = self.target_base + sym.address
            # Forwarded export strings reside inside the export directory itself.
            if ed_start <= va < ed_end:
                continue
            if not self.is_exec_va(va):
                continue
            name = (
                sym.name.decode("ascii", errors="replace")
                if sym.name
                else f"ord_{sym.ordinal}"
            )
            self.exports.append((va, name, sym.ordinal))
            self.export_vas.add(va)

    def _extract_tls(self, pe: pefile.PE) -> None:
        if not hasattr(pe, "DIRECTORY_ENTRY_TLS"):
            return
        raw_cb_va = pe.DIRECTORY_ENTRY_TLS.struct.AddressOfCallBacks
        if not raw_cb_va:
            return
        cb_va = (raw_cb_va + self.delta) & 0xFFFFFFFF
        cur = cb_va
        while True:
            fn_va = self.read_u32(cur)
            if not fn_va:
                break
            if self.is_exec_va(fn_va):
                self.tls_callbacks.append(fn_va)
            cur += 4
        if cur > cb_va:
            self.non_code_ranges.append((cb_va, cur + 4))

    def _extract_seh(self, pe: pefile.PE) -> None:
        if not hasattr(pe, "DIRECTORY_ENTRY_LOAD_CONFIG"):
            return
        lc = pe.DIRECTORY_ENTRY_LOAD_CONFIG.struct
        raw_tbl = getattr(lc, "SEHandlerTable", 0)
        count = getattr(lc, "SEHandlerCount", 0)
        if not raw_tbl or not count or count > 100000:
            return
        tbl_va = (raw_tbl + self.delta) & 0xFFFFFFFF
        self.non_code_ranges.append((tbl_va, tbl_va + count * 4))
        for i in range(count):
            rva = self.read_u32(tbl_va + i * 4)
            if rva is None:
                break
            va = self.target_base + rva
            if self.is_exec_va(va):
                self.seh_handlers.append(va)

    @staticmethod
    def _merge_ranges(ranges: List[Tuple[int, int]]) -> List[Tuple[int, int]]:
        if not ranges:
            return []
        sorted_r = sorted(ranges)
        merged = [sorted_r[0]]
        for s, e in sorted_r[1:]:
            ps, pe_ = merged[-1]
            if s <= pe_:
                merged[-1] = (ps, max(pe_, e))
            else:
                merged.append((s, e))
        return merged

    def is_mapped_va(self, va: int) -> bool:
        rva = va - self.target_base
        return 0 <= rva < self.image_size

    def is_exec_va(self, va: int) -> bool:
        for s in self.exec_sections:
            if s.va <= va < s.end_va:
                return True
        return False

    def is_in_non_code_dir(self, va: int) -> bool:
        for s, e in self.non_code_ranges:
            if s <= va < e:
                return True
            if va < s:
                break
        return False

    def section_for_va(self, va: int) -> Optional[SectionInfo]:
        for s in self.sections:
            if s.va <= va < s.end_va:
                return s
        return None

    def read_bytes(self, va: int, size: int) -> bytes:
        rva = va - self.target_base
        if rva < 0 or rva >= len(self.image):
            return b""
        return bytes(self.image[rva : min(rva + size, len(self.image))])

    def read_u8(self, va: int) -> Optional[int]:
        rva = va - self.target_base
        if 0 <= rva < len(self.image):
            return self.image[rva]
        return None

    def read_u16(self, va: int) -> Optional[int]:
        rva = va - self.target_base
        if 0 <= rva <= len(self.image) - 2:
            return struct.unpack_from("<H", self.image, rva)[0]
        return None

    def read_u32(self, va: int) -> Optional[int]:
        rva = va - self.target_base
        if 0 <= rva <= len(self.image) - 4:
            return struct.unpack_from("<I", self.image, rva)[0]
        return None

    def has_separate_rdata(self) -> bool:
        return any(s.name == ".rdata" for s in self.sections)

    def scan_reloc_pointer_tables(self) -> Dict[str, Set[int]]:
        """Categorize relocated 32-bit pointers targeting executable sections.

        Returns:
          - 'from_data': exec targets referenced by slots in non-executable sections
            (e.g. .rdata vtables, CRT init tables, .data callback globals)
          - 'from_exec_tables': exec targets referenced by consecutive 4-byte aligned
            relocated pointer runs inside executable sections (e.g. vtables in merged
            .text/.rdata DLLs, or jump tables)
          - 'from_exec_imm': exec targets referenced by isolated relocs inside exec
            sections (e.g. immediate operands of mov/push instructions)
        """
        from_data: Set[int] = set()
        exec_slots: Dict[int, int] = {}

        for slot_va, target_va in self.reloc_map.items():
            if not self.is_exec_va(target_va) or self.is_in_non_code_dir(target_va):
                continue
            if self.is_exec_va(slot_va):
                exec_slots[slot_va] = target_va
            else:
                from_data.add(target_va)

        from_exec_tables: Set[int] = set()
        from_exec_imm: Set[int] = set()
        for slot_va, target_va in exec_slots.items():
            # A slot is part of a pointer table if an adjacent 4-byte slot is also a reloc.
            if (slot_va - 4) in exec_slots or (slot_va + 4) in exec_slots:
                from_exec_tables.add(target_va)
            else:
                from_exec_imm.add(target_va)

        return {
            "from_data": from_data,
            "from_exec_tables": from_exec_tables,
            "from_exec_imm": from_exec_imm,
        }
