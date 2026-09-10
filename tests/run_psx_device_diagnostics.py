#!/usr/bin/env python3
"""Check PSX display and timing regressions using the production functions.

Runs the actual frame_out/render_display_line/advance_timestamp functions,
extracted unchanged, with the full production DloDirtyDisplay and GPU stack.
Only hardware transport/time are simulated. Zero means all checks pass.
"""
import argparse
import pathlib
import shutil
import subprocess
import tempfile


def function(source, signature):
    """Extract one of the named top-level functions at column zero."""
    start = source.index(signature)
    end = source.index("\n}\n", start) + 3
    return source[start:end], source.count("\n", 0, start) + 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=pathlib.Path,
                        default=pathlib.Path(__file__).resolve().parents[1])
    parser.add_argument("--build-dir", type=pathlib.Path)
    parser.add_argument("--debug", action="store_true", help="Enable PSX diagnostic counters in the tested code")
    parser.add_argument("--gpu-object-dir", type=pathlib.Path,
                        help="Reuse existing host gpu_tier/gpu_polygon_sub/beetle_env objects")
    args = parser.parse_args()
    root = args.root.resolve()
    build = (args.build_dir or pathlib.Path(tempfile.mkdtemp(prefix="psx-device-diagnostics-"))).resolve()
    build.mkdir(parents=True, exist_ok=True)
    print(f"Artifacts: {build}", flush=True)
    device = root / "src/modules/dtlh201a_device.cpp"
    source = device.read_text()
    extracted = []
    for signature in ("void advance_timestamp()\n{", "void debug_publish()", "void bus_service_hook()",
                      "void render_display_line(", "void frame_out("):
        body, line = function(source, signature)
        extracted.append(f'#line {line} "{device}"\n{body}\n')
    (build / "psx_device_functions.inc").write_text("\n".join(extracted))

    # The GC library uses unsigned long for pixels. LP64 hosts need this
    # mechanical header adjustment to represent the RP2350's 32-bit ABI.
    gc_headers = build / "gc"
    shutil.copytree(root / "lib/gc/src", gc_headers, dirs_exist_ok=True)
    config = gc_headers / "gcconfigRGBX8.h"
    text = config.read_text()
    old = "typedef unsigned long GCCOLOR;"
    assert text.count(old) == 1
    config.write_text(text.replace(old, "typedef unsigned int GCCOLOR;"))
    sections = build / "pico/platform/sections.h"
    sections.parent.mkdir(parents=True, exist_ok=True)
    sections.write_text("#define __time_critical_func(name) name\n")

    beetle = root / "lib/beetle-psx-gpu"
    includes = [build, gc_headers, root / "src", root / "src/modules/psx/beetle_shim",
                beetle, beetle / "rhi", beetle / "pgxp", beetle / "mednafen",
                beetle / "mednafen/psx", beetle / "libretro-common/include"]
    flags = [f"-DPICOGRAPH_PSX_DEBUG={int(args.debug)}", "-O0", "-g", "-ffunction-sections", "-fdata-sections",
             *[f"-I{x}" for x in includes]]
    objects = []

    def compile_one(compiler, path, name, extra=()):
        output = build / name
        subprocess.run([compiler, *flags, *extra, "-c", str(path), "-o", str(output)], check=True)
        objects.append(output)

    if args.gpu_object_dir:
        for name in ("gpu_tier.o", "gpu_polygon_sub.o", "beetle_env.o"):
            path = args.gpu_object_dir.resolve() / name
            assert path.is_file(), path
            objects.append(path)
    else:
        compile_one("cc", beetle / "mednafen/psx/gpu.c", "gpu_tier.o",
                    ("-DPICOGRAPH_EXTERNAL_VRAM", "-include", str(root / "src/modules/psx/picograph_vram.h")))
        compile_one("cc", beetle / "mednafen/psx/gpu_polygon_sub.c", "gpu_polygon_sub.o")
        compile_one("cc", root / "src/modules/psx/beetle_shim/beetle_env.c", "beetle_env.o")
    compile_one("c++", root / "src/modules/psx/psx_vram_tier.cpp", "psx_vram_tier.o",
                ("-DPICOGRAPH_VRAM_TIER_HOST",))
    compile_one("c++", root / "src/modules/dlodirty.cpp", "dlodirty.o",
                ("-DPICOGRAPH_DISPLAYLINK_SCALE_TO_FIT=2", "-DPICOGRAPH_DISPLAYLINK_16BPP=1"))
    compile_one("c++", root / "tests/host/psx_device_diagnostics.cpp", "diagnostics.o",
                ("-DPICOGRAPH_DISPLAYLINK_WIDTH=640", "-DPICOGRAPH_DISPLAYLINK_HEIGHT=480"))
    binary = build / "psx_device_diagnostics"
    subprocess.run(["c++", *map(str, objects), "-Wl,--gc-sections", "-lm", "-o", str(binary)], check=True)

    results = []
    for name, argv in (("scanout", []), ("long_tick", ["--long-tick"])):
        result = subprocess.run([str(binary), *argv], capture_output=True, text=True)
        output = result.stdout + result.stderr
        (build / f"{name}.log").write_text(output)
        print(output, end="", flush=True)
        results.append(result)
    scanout, timing = results
    print(f"Display/timing regressions: {'PASS' if all(r.returncode == 0 for r in results) else 'FAIL'}")
    print("Limit: recording GC transport assumes successful transfers; USB timing, IRQs, and hardware are untested.")
    return 0 if all(r.returncode == 0 for r in results) else 1


if __name__ == "__main__":
    raise SystemExit(main())
