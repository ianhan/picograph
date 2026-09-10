"""ELF loader and DWARF-backed fixtures for the compiled ISA-path simulator.

Fixture fields are resolved against each input ELF with GDB.  No C++ structure
offsets or linked addresses are shared between builds.  This initializes a
specific VGA state; it does not pretend to execute the PC's BIOS/mode setting.
"""

from __future__ import annotations

import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

from elftools.elf.elffile import ELFFile
from elftools.elf.sections import SymbolTableSection


_TOOLCHAIN = Path("/home/ian/.pico-sdk/toolchain/14_2_Rel1/bin")


def _tool(name: str) -> str:
    override = os.environ.get("ISA_SIM_" + name.upper().replace("+", "P").replace("-", "_"))
    found = override or shutil.which("arm-none-eabi-" + name)
    if found:
        return found
    candidate = _TOOLCHAIN / ("arm-none-eabi-" + name)
    if candidate.is_file():
        return str(candidate)
    raise FileNotFoundError(f"arm-none-eabi-{name} is required to inspect the firmware ELF")


class Firmware:
    """A firmware image with dynamic symbol/field lookup and VGA fixtures.

    ``symbol`` returns the ELF address unchanged, including the Thumb tag on
    function symbols.  Mask bit zero when comparing instruction PCs; retain it
    when constructing function pointers.
    """

    def __init__(self, path: str | Path):
        self.path = Path(path).resolve()
        self.segments: list[tuple[int, bytes, int]] = []
        self._symbols: dict[str, tuple[int, int]] = {}
        self._demangled: dict[str, str] = {}
        self._fields: dict[tuple[str, str], tuple[int, int]] = {}
        self._constants: dict[tuple[str, str], int] = {}
        with self.path.open("rb") as stream:
            elf = ELFFile(stream)
            if elf.elfclass != 32 or not elf.little_endian or elf["e_machine"] != "EM_ARM":
                raise ValueError("ISA simulation requires a 32-bit little-endian ARM ELF")
            for segment in elf.iter_segments():
                if segment["p_type"] == "PT_LOAD" and segment["p_memsz"]:
                    self.segments.append((int(segment["p_vaddr"]), segment.data(), int(segment["p_memsz"])))
            for section in elf.iter_sections():
                if not isinstance(section, SymbolTableSection):
                    continue
                for entry in section.iter_symbols():
                    if not entry.name or entry["st_shndx"] == "SHN_UNDEF":
                        continue
                    if entry["st_info"]["type"] not in ("STT_OBJECT", "STT_FUNC", "STT_NOTYPE"):
                        continue
                    self._symbols[entry.name] = (int(entry["st_value"]), int(entry["st_size"]))
        names = list(self._symbols)
        if names:
            result = subprocess.run(
                [_tool("c++filt")], input="\n".join(names) + "\n", text=True,
                capture_output=True, check=True,
            )
            decoded = result.stdout.splitlines()
            if len(decoded) != len(names):
                raise RuntimeError("c++filt returned a different number of symbols")
            self._demangled = dict(zip(names, decoded))

    def _resolve(self, name: str) -> str:
        if name in self._symbols:
            return name
        exact = [raw for raw, decoded in self._demangled.items() if decoded == name]
        suffix = [raw for raw, decoded in self._demangled.items()
                  if decoded.endswith("::" + name)
                  or decoded.rsplit("::", 1)[-1].split("(", 1)[0] == name]
        partial = [raw for raw, decoded in self._demangled.items() if name in decoded]
        matches = exact or suffix or partial
        # Aliases at the same address/size are interchangeable for this API.
        unique = {}
        for raw in matches:
            unique.setdefault(self._symbols[raw], raw)
        if len(unique) != 1:
            detail = ", ".join(self._demangled[x] for x in matches[:8]) or "none"
            raise KeyError(f"symbol {name!r}: expected one match, found {len(unique)} ({detail})")
        return next(iter(unique.values()))

    def symbol(self, name: str) -> int:
        return self._symbols[self._resolve(name)][0]

    def symbol_size(self, name: str) -> int:
        return self._symbols[self._resolve(name)][1]

    def _field_batch(self, requests: list[tuple[str, str]]) -> None:
        missing = [item for item in dict.fromkeys(requests) if item not in self._fields]
        if not missing:
            return
        commands = ["set pagination off", "set print elements 0"]
        for index, (object_name, field_name) in enumerate(missing):
            raw = self._resolve(object_name)
            # GDB accepts quoted qualified names, including anonymous namespaces.
            decoded = self._demangled[raw]
            if "'" in decoded or "\n" in field_name or ";" in field_name:
                raise ValueError("unsupported GDB expression")
            expr = f"'{decoded}'" + (f".{field_name}" if field_name else "")
            commands.append(
                f'printf "ISA_FIELD {index} %lu %lu\\n", '
                f"(unsigned long)&({expr}), (unsigned long)sizeof({expr})"
            )
        with tempfile.NamedTemporaryFile(mode="w", prefix="isa-fields-", suffix=".gdb") as script:
            script.write("\n".join(commands) + "\n")
            script.flush()
            result = subprocess.run(
                [_tool("gdb"), "-nx", "--batch", str(self.path), "-x", script.name],
                text=True, capture_output=True,
            )
        if result.returncode:
            raise RuntimeError(f"GDB field lookup failed:\n{result.stdout}{result.stderr}")
        for line in result.stdout.splitlines():
            if line.startswith("ISA_FIELD "):
                _, index, address, size = line.split()
                self._fields[missing[int(index)]] = (int(address), int(size))
        unresolved = [item for item in missing if item not in self._fields]
        if unresolved:
            raise RuntimeError(f"GDB did not resolve {unresolved!r}: {result.stdout}{result.stderr}")

    def field(self, object_name: str, field_name: str) -> tuple[int, int]:
        """Return a field's address and byte size; an empty field means the object."""
        self._field_batch([(object_name, field_name)])
        return self._fields[object_name, field_name]

    def constant(self, object_name: str, member_name: str) -> int:
        """Resolve an integral static member through this ELF's debug types."""
        key = (object_name, member_name)
        if key not in self._constants:
            decoded = self._demangled[self._resolve(object_name)]
            if "'" in decoded or not member_name.isidentifier():
                raise ValueError("unsupported GDB constant expression")
            command = (f'printf "ISA_CONSTANT %lu\\n", '
                       f"(unsigned long)'{decoded}'.{member_name}")
            result = subprocess.run(
                [_tool("gdb"), "-nx", "--batch", str(self.path), "-ex", command],
                text=True, capture_output=True, check=True,
            )
            values = [line.split()[1] for line in result.stdout.splitlines()
                      if line.startswith("ISA_CONSTANT ")]
            if len(values) != 1:
                raise RuntimeError(f"GDB did not resolve {key!r}: {result.stdout}{result.stderr}")
            self._constants[key] = int(values[0])
        return self._constants[key]

    def vram_dirty_metadata(self) -> dict | None:
        """Describe the optional physical tracker without assuming its layout."""
        try:
            self.symbol("vram_dirty")
        except KeyError:
            return None
        requests = [("vram_dirty", member) for member in
                    ("", "flags_", "flags_[0]", "flags_[1]", "flags_[0][0]",
                     "pending_", "pending_[0]", "pending_[1]")]
        self._field_batch(requests)
        block_bytes = self.constant("vram_dirty", "kBlockBytes")
        flag_size = self.field("vram_dirty", "flags_[0][0]")[1]
        bank_size = self.field("vram_dirty", "flags_[0]")[1]
        if flag_size != 1 or self.field("vram_dirty", "flags_")[1] != bank_size * 2:
            raise ValueError("unsupported physical dirty flag bank layout")
        if block_bytes <= 0 or block_bytes & (block_bytes - 1):
            raise ValueError("physical dirty block size must be a power of two")
        banks = []
        for producer in range(2):
            flags, size = self.field("vram_dirty", f"flags_[{producer}]")
            pending, pending_size = self.field("vram_dirty", f"pending_[{producer}]")
            if size != bank_size or pending_size != 1:
                raise ValueError("unsupported physical dirty pending layout")
            banks.append({"producer": producer, "flags_address": flags,
                          "flags_size": size, "pending_address": pending})
        address, size = self.field("vram_dirty", "")
        return {"address": address, "size": size, "block_bytes": block_bytes,
                "block_count": bank_size // flag_size, "banks": banks}

    def initialize(self, uc, mode: str = "doom", page: str = "back", plane: int = 0) -> dict:
        """Load into mapped memory and initialize an explicit ISA-write fixture.

        Doom uses unchained planar VGA, 320x200 source pixels doubled to 400
        scanlines.  The visible page starts at VRAM zero. ``page`` selects the
        *write* page returned in the metadata; it does not change the CRTC.
        ``chain4`` models the common fully dirty VGA/MCGA write path.
        """
        if mode not in ("doom", "chain4"):
            raise ValueError("mode must be 'doom' or 'chain4'")
        if page not in ("front", "back"):
            raise ValueError("page must be 'front' or 'back'")
        if not isinstance(plane, int) or not 0 <= plane <= 3:
            raise ValueError("plane must be in 0..3")

        for address, data, memsz in self.segments:
            if data:
                uc.mem_write(address, data)
            if memsz > len(data):
                uc.mem_write(address + len(data), bytes(memsz - len(data)))

        vga_fields = {
            "vram_limit": 256 * 1024, "vrammask": 0x3ffff,
            "chain4": 8 if mode == "chain4" else 0,
            "chain2_read": 0, "chain2_write": 0,
            "writemode": 0, "readmode": 0, "readplane": 3,
            "writemask": 1 << plane, "colournocare": 0x0f,
            "hdisp": 80, "rowoffset": 40, "split": 1024,
            "dispend": 400, "scrollcache": 0,
        }
        display_fields = {
            "frame_valid": 1, "source_height": 400, "source_width": 640,
            "vertical_scale": 1, "first_line": 0,
            "full_render_dirty_": int(mode == "chain4"), "content_dirty_": 0,
            "max_lines_": 512, "max_width_": 1024,
            "line_dirty_next_version_": 1,
        }
        requests = [("vga", name) for name in vga_fields]
        requests += [("vga", name) for name in ("gdcreg", "seqregs", "crtc", "vram")]
        requests += [("display", name) for name in display_fields]
        requests += [("mem_traps", ""), ("mem_table", "")]
        self._field_batch(requests)

        def put(object_name: str, field_name: str, value: int) -> None:
            address, size = self.field(object_name, field_name)
            uc.mem_write(address, value.to_bytes(size, "little", signed=value < 0))

        for name, value in vga_fields.items():
            put("vga", name, value)
        for name, value in display_fields.items():
            put("display", name, value)
        for field_name, values in (
            ("gdcreg", {0: 0, 1: 0, 3: 0, 4: 3, 5: 0x40, 6: 0x05, 7: 0x0f, 8: 0xff}),
            ("seqregs", {1: 1, 4: 0x0e if mode == "chain4" else 6}),
            ("crtc", {9: 1, 0x17: 0xe3, 0x13: 40, 0x0c: 0, 0x0d: 0}),
        ):
            address, size = self.field("vga", field_name)
            data = bytearray(size)
            for index, value in values.items():
                data[index] = value
            uc.mem_write(address, bytes(data))

        vram_address, vram_size = self.field("vga", "vram")
        if vram_size != 256 * 1024:
            raise ValueError(f"fixture requires 256 KiB VRAM, ELF has {vram_size} bytes")
        traps, traps_size = self.field("mem_traps", "")
        table, table_size = self.field("mem_table", "")
        if traps_size != 48 or table_size != 128 * 4:
            raise ValueError(f"unexpected VGA trap layout: {traps_size=} {table_size=}")
        # Match register_mem_trap(): one pointer for each 8 KiB ISA slot.
        pointers = [0] * 128
        for slot in range(0xa0000 // 0x2000, 0xc0000 // 0x2000):
            pointers[slot] = traps
        for slot in range(0xc0000 // 0x2000, 0xc8000 // 0x2000):
            pointers[slot] = traps + 24
        uc.mem_write(table, struct.pack("<128I", *pointers))

        callbacks = {name: self.symbol(name) for name in
                     ("vga_mem_write", "vga_mem_read", "vga_vram_active", "vga_rom_read")}
        metadata = {
            "mode": mode, "page": page, "plane": plane,
            "vram_address": vram_address, "vram_size": vram_size,
            "guest_write_address": 0xa4000 if page == "back" else 0xa0000,
            "visible_page_address": 0xa0000,
            "bus_loop": self.symbol("picograph_bus_loop"),
            "mem_table": table, "mem_traps": traps,
            "callbacks": callbacks,
            **callbacks,
        }
        try:
            metadata["picograph_perf"] = self.symbol("picograph_perf")
        except KeyError:
            pass
        tracker = self.vram_dirty_metadata()
        if tracker is not None:
            if tracker["block_count"] != (vram_size + tracker["block_bytes"] - 1) // tracker["block_bytes"]:
                raise ValueError("physical dirty tracker does not cover the fixture VRAM")
            metadata["vram_dirty"] = tracker
        self.vram_address = vram_address
        self.vram_size = vram_size
        self.callback_symbols = callbacks
        return metadata
