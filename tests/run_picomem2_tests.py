#!/usr/bin/env python3
"""Linux host checks of production code; build the PICOMEM2 firmware first."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=root / "build/picomem2")
    args = parser.parse_args()
    generated = args.build_dir.resolve()
    if not (generated / "isa_iomem_picomem2.pio.h").is_file():
        parser.error("Build PICOGRAPH_BOARD=PICOMEM2 first (the tests use its generated PIO header)")
    with tempfile.TemporaryDirectory(prefix="picomem2-tests-") as tmp:
        scratch = Path(tmp)
        for header in ("hardware/clocks.h", "hardware/gpio.h", "hardware/pio.h",
                       "hardware/sync.h", "pico/platform/sections.h", "pico/platform.h", "pico/stdlib.h"):
            path = scratch / header
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('#include "pico_host_stubs.h"\n')
        common = [os.environ.get("CXX", "c++"), "-std=c++17", "-O2", "-Wall", "-Wextra",
                  "-fsanitize=undefined", "-fno-sanitize-recover=all",
                  "-I", str(scratch), "-I", str(root / "tests"), "-I", str(root / "include"),
                  "-I", str(root / "src"), "-I", str(generated), "-I", str(root / "lib/picomem2_psram")]
        for clock in (280000, 360000):
            executable = scratch / f"bus-{clock}"
            subprocess.run(common + [f"-DPICOGRAPH_SYS_CLK_KHZ={clock}",
                                     str(root / "tests/picomem2_bus_test.cpp"), "-o", str(executable)], check=True)
            subprocess.run([str(executable)], check=True, timeout=10)
        executable = scratch / "psram"
        subprocess.run(common + [str(root / "tests/picomem2_psram_test.cpp"), "-o", str(executable)], check=True)
        subprocess.run([str(executable)], check=True, timeout=10)


if __name__ == "__main__":
    main()
