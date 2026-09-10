#!/usr/bin/env python3
"""Check PSX bridge regressions without hardware.

Run: python3 tests/run_psx_protocol_diagnostics.py
Exit codes: 0 = all required behaviors met; 1 = defect(s) reproduced;
2 = build, fixture, or runner error.
Logs, JSON findings, extracted callback, and executable go in build/psx-port.
Only the scheduling cases are simulated; the port protocol, GPU, VRAM tier,
and USB idle service callback execute their actual repository implementations.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys


REQUIREMENTS = {
    "usb_service_stops_gpu_time": (
        "USB idle service must advance pending GPU work and preserve a "
        "ready-gated, unpaced LoadImage payload. The injected schedule is "
        "not a hardware throughput measurement."
    ),
    "gpuinfo_returns_stale_shadow": (
        "An immediate GP1 GPUInfo read must return the requested register "
        "value when core 0 is occupied during the bounded I/O wait."
    ),
    "queued_gp0_masks_readback_ready": (
        "Buffered StoreImage data must remain readable when GP0 work is "
        "queued behind the active transfer (StratixPSX gpu.vhd:1189)."
    ),
    "gpuread_forgets_consumed_pixel": (
        "GPUREAD after the readback FIFO empties must retain the last "
        "consumed pixel word (StratixPSX gpu.vhd:630-634)."
    ),
}


def extract_function(source, signature):
    """Extract the current target body, following the other host runners."""
    start = source.index(signature)
    opening = source.index("{", start)
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end] + "\n", source.count("\n", 0, start) + 1


def main():
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", type=Path, default=root / "build/psx-port")
    parser.add_argument("--debug", action="store_true", help="Exercise the instrumented bridge")
    args = parser.parse_args()
    output = args.output_dir.resolve()
    scratch = output / "protocol-diagnostics"
    scratch.mkdir(parents=True, exist_ok=True)
    log_path = output / "protocol-diagnostics.log"
    findings_path = output / "protocol-diagnostics.json"
    report = {
        "suite": "dtlh201a_protocol_diagnostics",
        "scope": "Host simulation; no physical hardware accessed",
        "production_fixes_applied": True,
        "exit_codes": {"0": "all requirements met", "1": "defect reproduced", "2": "runner error"},
        "findings": [],
    }

    with log_path.open("w") as log:
        def run(command, *, timeout=120):
            log.write("$ " + shlex.join(map(str, command)) + "\n")
            log.flush()
            result = subprocess.run(command, cwd=root, text=True,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                    timeout=timeout)
            log.write(result.stdout)
            log.write(f"[exit {result.returncode}]\n")
            log.flush()
            return result

        try:
            device_path = root / "src/modules/dtlh201a_device.cpp"
            device_source = device_path.read_text()
            callback, line = extract_function(device_source, "void bus_service_hook()")
            timing, timing_line = extract_function(device_source, "void advance_timestamp()\n{")
            if "dlo_usb_set_idle_callback(&bus_service_hook);" not in device_source:
                raise ValueError("Target no longer registers the expected USB idle callback")
            header = scratch / "dtlh201a_idle_hook_under_test.h"
            header.write_text(
                "// Extracted unchanged by run_psx_protocol_diagnostics.py.\n"
                f'#line {timing_line} "{device_path}"\n' + timing +
                f'#line {line} "{device_path}"\n' + callback)
            report["target_callback"] = {
                "source": str(device_path.relative_to(root)),
                "line": line,
                "sha256": hashlib.sha256(callback.encode()).hexdigest(),
            }

            beetle = root / "lib/beetle-psx-gpu"
            shim = root / "src/modules/psx/beetle_shim"
            includes = [shim, beetle, beetle / "rhi", beetle / "pgxp",
                        beetle / "mednafen", beetle / "mednafen/psx",
                        beetle / "libretro-common/include", root / "src", scratch]
            common = ["-O1" if args.debug else "-O2", "-g", "-Wall",
                      f"-DPICOGRAPH_PSX_DEBUG={int(args.debug)}"]
            for directory in includes:
                common += ["-I", str(directory)]
            cc = shlex.split(os.environ.get("CC", "cc"))
            cxx = shlex.split(os.environ.get("CXX", "c++"))
            compilations = [
                (cc, beetle / "mednafen/psx/gpu.c", "gpu_tier.o",
                 ["-DPICOGRAPH_EXTERNAL_VRAM", "-include",
                  str(root / "src/modules/psx/picograph_vram.h")]),
                (cc, beetle / "mednafen/psx/gpu_polygon_sub.c", "gpu_polygon_sub.o", []),
                (cc, shim / "beetle_env.c", "beetle_env.o", []),
                (cxx, root / "src/modules/psx/psx_vram_tier.cpp", "psx_vram_tier.o",
                 ["-std=c++17", "-DPICOGRAPH_VRAM_TIER_HOST"]),
                (cxx, root / "tests/host/dtlh201a_protocol_diagnostics.cpp", "diagnostics.o",
                 ["-std=c++17"]),
            ]
            objects = []
            for compiler, source, name, flags in compilations:
                target = scratch / name
                result = run(compiler + common + flags + ["-c", str(source), "-o", str(target)])
                if result.returncode:
                    raise RuntimeError(f"Compilation failed for {source.relative_to(root)}")
                objects.append(str(target))

            executable = scratch / "dtlh201a_protocol_diagnostics"
            result = run(cxx + objects + ["-lm", "-o", str(executable)])
            if result.returncode:
                raise RuntimeError("Link failed")
            result = run([str(executable)], timeout=30)
            print(result.stdout, end="")
            for line in result.stdout.splitlines():
                if line.startswith("DIAGNOSTIC_JSON "):
                    finding = json.loads(line.removeprefix("DIAGNOSTIC_JSON "))
                    finding["requirement"] = REQUIREMENTS[finding["id"]]
                    report["findings"].append(finding)
            if (len(report["findings"]) != len(REQUIREMENTS) or
                    {finding["id"] for finding in report["findings"]} != set(REQUIREMENTS)):
                raise RuntimeError("Diagnostic executable did not report all four cases")
            failed = sum(not finding["required_behavior_met"] for finding in report["findings"])
            expected_exit = 1 if failed else 0
            if result.returncode != expected_exit:
                raise RuntimeError(f"Unexpected diagnostic exit code {result.returncode}")
            report["failed_requirements"] = failed
            report["status"] = "defects_reproduced" if failed else "requirements_met"
            report["exit_code"] = expected_exit
        except (OSError, ValueError, IndexError, KeyError, RuntimeError,
                subprocess.TimeoutExpired) as error:
            report["status"] = "runner_error"
            report["error"] = str(error)
            report["exit_code"] = 2
            log.write(f"ERROR: {error}\n")
            print(f"Diagnostic runner error: {error}", file=sys.stderr)

    findings_path.write_text(json.dumps(report, indent=2) + "\n")
    print(f"Findings: {findings_path}\nBuild/run log: {log_path}")
    return report["exit_code"]


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except OSError as error:
        # Output directory/log/report failures must not share the exit code
        # that the caller interprets as a successfully reproduced defect.
        print(f"Diagnostic runner I/O error: {error}", file=sys.stderr)
        raise SystemExit(2)
