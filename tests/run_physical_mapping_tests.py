#!/usr/bin/env python3
"""Check physical dirty coverage against the actual VGA/EGA render fetches."""

import os
from pathlib import Path
import subprocess
import tempfile


def function(source, declaration):
    start = source.index(declaration)
    opening = source.index("{", start)
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end] + "\n"


def main():
    root = Path(__file__).resolve().parents[1]
    shared = (root / "src/framework/scanout_shared.h").read_text()
    with tempfile.TemporaryDirectory(prefix="physical-mapping-tests-") as tmp:
        scratch = Path(tmp)
        start = shared.index("struct PlanarDirtyLayout {")
        end = shared.index("PICOGRAPH_SCANOUT_INLINE bool rom_read", start)
        (scratch / "physical_mapping_under_test.h").write_text(shared[start:end])
        for module, declarations in {
            "vga": ["unsigned text_char_width(", "unsigned current_line_width(",
                    "uint32_t vga_remap_address(const Vga *e, uint32_t in_addr)\n{",
                    "void vga_draw_2bpp(", "void vga_draw_4bpp(", "void vga_draw_8bpp(",
                    "scanout::PlanarDirtyLayout current_dirty_layout()"],
            "ega": ["unsigned text_char_width(", "unsigned current_line_width(",
                    "uint32_t ega_fetch_addr(", "void ega_draw_2bpp(", "void ega_draw_4bpp("],
        }.items():
            source = (root / f"src/modules/{module}_device.cpp").read_text()
            (scratch / f"{module}_fetch_under_test.h").write_text(
                "\n".join(function(source, declaration) for declaration in declarations))
        executable = scratch / "physical-mapping"
        subprocess.run([
            os.environ.get("CXX", "c++"), "-std=c++17", "-O2", "-Wall", "-Wextra",
            "-fsanitize=undefined", "-fno-sanitize-recover=all",
            "-I", str(scratch), "-I", str(root / "src"),
            str(root / "tests/test_physical_mapping.cpp"), "-o", str(executable),
        ], check=True)
        subprocess.run([str(executable)], check=True, timeout=60)


if __name__ == "__main__":
    main()
