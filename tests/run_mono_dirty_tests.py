#!/usr/bin/env python3
"""Exercise production MDA/Hercules dirty publication and consumption."""

import os
from pathlib import Path
import subprocess
import tempfile


def function(source, declaration):
    start = source.index(declaration)
    opening = source.index("{", start)
    depth = 1
    end = opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end] + "\n"


def main():
    root = Path(__file__).resolve().parents[1]
    mda = (root / "src/modules/mda_device.cpp").read_text()
    herc = (root / "src/modules/hercules_device.cpp").read_text()
    with tempfile.TemporaryDirectory(prefix="mono-dirty-tests-") as tmp:
        scratch = Path(tmp)
        (scratch / "mda_dirty_under_test.h").write_text("\n".join(function(mda, name) for name in (
            "void __time_critical_func(mark_cell_dirty)",
            "void consume_vram_dirty_cells()",
            "void __time_critical_func(mda_mem_write)",
            "void draw_cell(",
        )))
        (scratch / "herc_dirty_under_test.h").write_text("\n".join(function(herc, name) for name in (
            "void hercules_write(",
            "void __time_critical_func(herc_mem_write)",
        )))
        executable = scratch / "mono-dirty"
        subprocess.run([
            os.environ.get("CXX", "c++"), "-std=c++17", "-O2", "-Wall", "-Wextra",
            "-fsanitize=undefined", "-fno-sanitize-recover=all",
            "-I", str(scratch), "-I", str(root / "src"),
            str(root / "tests/test_mono_dirty.cpp"), "-o", str(executable),
        ], check=True)
        subprocess.run([str(executable)], check=True, timeout=30)


if __name__ == "__main__":
    main()
