#!/usr/bin/env python3
"""Compare CL dirty ranges with production scanout at 256 KiB and 4 MiB."""

import os
from pathlib import Path
import subprocess
import tempfile


def declaration(source, prefix):
    start = source.index(prefix)
    opening = source.index("{", start)
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end] + "\n"


def main():
    root = Path(__file__).resolve().parents[1]
    shared = (root / "src/framework/scanout_shared.h").read_text()
    source = (root / "src/modules/cl5429_device.cpp").read_text()
    with tempfile.TemporaryDirectory(prefix="cl-dirty-tests-") as tmp:
        scratch = Path(tmp)
        start = shared.index("struct PlanarDirtyLayout {")
        end = shared.index("PICOGRAPH_SCANOUT_INLINE bool rom_read", start)
        (scratch / "physical_mapping_under_test.h").write_text(shared[start:end])
        # All production fields are preserved. VRAM itself is mocked by
        # vram_load(), which records the physical bytes fetched by scanout.
        struct = declaration(source, "struct Vga {")
        assert struct.count("uint8_t vram[kVramInternalSize];") == 1
        struct = struct.replace("uint8_t vram[kVramInternalSize];", "uint8_t vram[1];")
        (scratch / "cl_vga_under_test.h").write_text(struct + ";\n")
        prefixes = (
            "unsigned text_char_width(", "unsigned current_line_width(",
            "unsigned truecolor_bytes_per_pixel(", "void put_visible_pixel(",
            "uint32_t vga_remap_address(const Vga *e, uint32_t in_addr)\n{",
            "void vga_draw_2bpp(", "void vga_draw_4bpp(", "void vga_draw_8bpp(",
            "void vga_draw_truecolor(", "void advance_current_line_without_render(",
            "bool should_skip_current_line_render(", "void draw_hwcursor_line(",
            "void draw_current_line(", "uint32_t vga_poll(",
            "scanout::PlanarDirtyLayout current_dirty_layout()",
            "void __time_critical_func(mark_cursor_span_dirty)",
            "bool mark_cursor_bitmap_dirty(", "void consume_display_vram_dirty()",
        )
        (scratch / "cl_scanout_under_test.h").write_text(
            "\n".join(declaration(source, prefix) for prefix in prefixes))
        for size in (256 * 1024, 4 * 1024 * 1024):
            executable = scratch / f"cl-dirty-{size}"
            subprocess.run([
                os.environ.get("CXX", "c++"), "-std=c++17", "-O2", "-Wall", "-Wextra",
                "-fsanitize=undefined", "-fno-sanitize-recover=all",
                f"-DTEST_VRAM_BYTES={size}", "-I", str(scratch), "-I", str(root / "src"),
                str(root / "tests/test_cl_dirty.cpp"), "-o", str(executable),
            ], check=True)
            subprocess.run([str(executable)], check=True, timeout=60)


if __name__ == "__main__":
    main()
