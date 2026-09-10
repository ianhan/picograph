#!/usr/bin/env python3
"""Compile and exercise the production physical VRAM dirty tracker on the host."""

import os
from pathlib import Path
import subprocess
import tempfile


def main():
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix="vram-dirty-tests-") as tmp:
        executable = Path(tmp) / "vram-dirty"
        subprocess.run([
            os.environ.get("CXX", "c++"), "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
            "-pthread", "-fsanitize=undefined", "-fno-sanitize-recover=all",
            "-I", str(root / "src"), str(root / "tests/test_vram_dirty.cpp"),
            "-o", str(executable),
        ], check=True)
        subprocess.run([str(executable)], check=True, timeout=30)


if __name__ == "__main__":
    main()
