#!/usr/bin/env python3
"""Check CL dirty policy and preserved register/blitter behavior using real source."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def function(source, signature):
    start = source.index(signature)
    opening = source.index("{", start)
    depth = 1
    end = opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end] + "\n"


def extracted(source):
    storage = function(source, "inline void __time_critical_func(vram_store)")
    storage = storage.replace("__time_critical_func(vram_store)",
                              "__time_critical_func(physical_vram_store)", 1)
    parts = [storage]
    for signature in (
        "void cl_update_writemode()",
        "void __time_critical_func(mark_cursor_span_dirty)",
        "void cl_write_sequencer_data(uint8_t val)",
        "void cl_write_graphics_data(uint8_t val)",
        "uint8_t cl_apply_rop(",
        "int cl_blt_x_max(",
        "void __time_critical_func(cl_blit_exec)",
    ):
        parts.append(function(source, signature))
    return "\n".join(parts)


def main():
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reference", default="d562356")
    args = parser.parse_args()
    path = "src/modules/cl5429_device.cpp"
    original = subprocess.check_output(
        ["git", "show", f"{args.reference}:{path}"], cwd=root, text=True)
    candidate = (root / path).read_text()
    state = candidate[candidate.index("struct Vga {"):candidate.index("using RenderContext")]
    with tempfile.TemporaryDirectory(prefix="cl-invalidation-") as tmp:
        scratch = Path(tmp)
        (scratch / "cl_state.h").write_text(state)
        (scratch / "original_cl.h").write_text(extracted(original))
        (scratch / "candidate_cl.h").write_text(extracted(candidate))
        # Dependencies record calls; architectural register/blitter functions
        # and the internal-SRAM store itself are extracted without redesign.
        (scratch / "cl_support.h").write_text("""
Vga vga{};
Events events;
Display display;
picograph::PhysicalVramDirty<kVramInternalSize> vram_dirty;
bool cpu_blit_line_done;
unsigned producer = 1;
unsigned get_core_num() { return producer; }
void request_display_dirty() { ++events.full; }
void request_timing_recalc() { ++events.timing; }
void cl_recalc_mapping(Vga *) { ++events.mapping; }
void cl_recalc_banking(Vga *) { ++events.banking; }
void cl_mmio_write(uint32_t a, uint8_t d) { events.mmio.emplace_back(a, d); }
uint8_t vram_load(uint32_t a) { return vga.vram[a & vga.vrammask]; }
void physical_vram_store(uint32_t, uint8_t);
void vram_store(uint32_t a, uint8_t d) {
    events.stores.emplace_back(a & vga.vrammask, d);
    physical_vram_store(a, d);
}
""")
        executable = scratch / "cl-invalidation"
        subprocess.run([
            os.environ.get("CXX", "c++"), "-std=c++17", "-O2", "-Wall", "-Wextra",
            "-fsanitize=undefined", "-fno-sanitize-recover=all",
            "-I", str(scratch), "-I", str(root / "src"),
            str(root / "tests/test_cl_invalidation.cpp"), "-o", str(executable),
        ], check=True)
        subprocess.run([str(executable)], check=True, timeout=45)


if __name__ == "__main__":
    main()
