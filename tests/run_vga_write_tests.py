#!/usr/bin/env python3
"""Compare the production VGA writer with its pre-optimization git source."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def write_functions(source):
    start = source.index("uint32_t __time_critical_func(normalize_vram_write_address)")
    end = source.index("bool __time_critical_func(vga_vram_active)", start)
    normalize = source[start:end]
    start = source.index("bool __time_critical_func(vga_write)")
    end = source.index("uint8_t __time_critical_func(vga_read)", start)
    return normalize + source[start:end]


def main():
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reference", default="d562356",
                        help="Git revision containing the original VGA writer")
    args = parser.parse_args()
    original = subprocess.check_output(
        ["git", "show", f"{args.reference}:src/modules/vga_device.cpp"], cwd=root, text=True)
    candidate = (root / "src/modules/vga_device.cpp").read_text()
    shared = (root / "src/framework/scanout_shared.h").read_text()
    start = shared.index("/* ---- VRAM store helpers")
    end = shared.index("/* ---- dirty-line mapping", start)
    with tempfile.TemporaryDirectory(prefix="vga-write-tests-") as tmp:
        scratch = Path(tmp)
        (scratch / "original_writer.h").write_text(write_functions(original))
        (scratch / "candidate_writer.h").write_text(write_functions(candidate))
        (scratch / "production_storage.h").write_text(shared[start:end])
        executable = scratch / "vga-write"
        subprocess.run([
            os.environ.get("CXX", "c++"), "-std=c++17", "-O2", "-Wall", "-Wextra",
            "-fsanitize=undefined", "-fno-sanitize-recover=all",
            "-I", str(scratch), "-I", str(root / "src"), str(root / "tests/test_vga_write.cpp"),
            "-o", str(executable),
        ], check=True)
        subprocess.run([str(executable)], check=True, timeout=30)


if __name__ == "__main__":
    main()
