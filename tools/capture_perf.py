#!/usr/bin/env python3
"""Read the optional PICOMEM2/VGA profiler over SWD without halting or resetting."""
import argparse
import hashlib
import json
import math
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
METRICS = re.findall(r"PG_PERF_METRIC\((\w+)\)",
                     (ROOT / "src/framework/perf_metrics.def").read_text())
HEADER_WORDS = 12
WORDS = HEADER_WORDS + len(METRICS) + 16
MAGIC = 0x50475046
GAUGES = {"usb_lifetime_max_us", "usb_inflight"}
ISA_NAMES = ("io_read", "io_write", "vram_read", "vram_write")


def delta(a, b):
    return (b - a) & 0xffffffff


def parse_samples(log):
    samples = []
    for line in log.splitlines():
        if not line.startswith("PERF "):
            continue
        words = [int(word, 0) for word in line.split()[1:]]
        if len(words) != WORDS + 2:
            raise ValueError("Incomplete profiler snapshot")
        start, end = words[0], words[-1]
        block = words[1:-1]
        if block[:2] != [MAGIC, 1] or block[3] != len(METRICS):
            raise ValueError("Profiler ABI mismatch; use the ELF matching the running firmware")
        span = delta(start, end)
        if span > 100_000:
            raise ValueError("SWD snapshot took over 100 ms; measurement is too intrusive")
        samples.append({"us": (start + span // 2) & 0xffffffff,
                        "span_us": span, "words": block})
    if len(samples) < 2:
        raise ValueError("No usable capture; profiling firmware must already be running")
    return samples


def summarize(samples):
    first = samples[0]["words"]
    clock_hz, flags = first[2], first[4]
    if clock_hz == 0:
        raise ValueError("Invalid clock in profiler header")
    totals = dict.fromkeys(METRICS, 0)
    isa = {name: dict(calls=0, samples=0, cycles=0, max_cycles=0) for name in ISA_NAMES}
    duration_us = 0
    modes = set()
    for sample in samples:
        block = sample["words"]
        if block[:5] != first[:5]:
            raise ValueError("Firmware/profile mode changed during capture")
        modes.add(tuple(block[5:12]))
    for prev, curr in zip(samples, samples[1:]):
        elapsed = delta(prev["us"], curr["us"])
        if not 0 < elapsed < 2_000_000:
            raise ValueError("Capture gap/reset exceeds safe counter wrap interval")
        duration_us += elapsed
        for i, name in enumerate(METRICS, HEADER_WORDS):
            if name in GAUGES:
                totals[name] = curr["words"][i]
            else:
                totals[name] += delta(prev["words"][i], curr["words"][i])
        for i, name in enumerate(ISA_NAMES):
            offset = HEADER_WORDS + len(METRICS) + i * 4
            for j, key in enumerate(("calls", "samples", "cycles")):
                isa[name][key] += delta(prev["words"][offset+j], curr["words"][offset+j])
            isa[name]["max_cycles"] = curr["words"][offset+3]
    seconds = duration_us / 1e6
    for stats in isa.values():
        stats["calls_per_second"] = stats["calls"] / seconds
        stats["sample_mean_ns"] = (stats["cycles"] / stats["samples"] * 1e9 / clock_hz
                                   if stats["samples"] else None)
        stats["since_boot_sample_max_ns"] = stats["max_cycles"] * 1e9 / clock_hz
    return {"seconds": seconds, "clock_hz": clock_hz, "diagnostic_flags": flags,
            "max_snapshot_us": max(s["span_us"] for s in samples),
            "modes": [dict(zip(("width", "height", "bpp", "gdc5", "gdc6", "seq1", "crtc17"), mode))
                      for mode in sorted(modes)],
            "counters": totals, "isa_handlers": isa,
            "core0_wall_percent": {
                key: 100 * totals[key] / (seconds * clock_hz)
                for key in ("decode_cycles", "hash_scale_cycles", "encode_cycles",
                            "usb_wait_cycles", "draw_line_cycles")}}


def render_report(result):
    counters, seconds = result["counters"], result["seconds"]
    flags = result["diagnostic_flags"]
    mode = {0: "A: normal output", 1: "B: USB discarded", 3: "C: pixels skipped + USB discarded"}.get(flags, str(flags))
    lines = [f"{mode}; {seconds:.3f} seconds; {result['clock_hz']/1e6:.0f} MHz",
             f"VGA modes: {result['modes']}", "",
             "Core 0 elapsed time (includes interrupts; draw_line is inclusive, do not add it):"]
    for key, percent in result["core0_wall_percent"].items():
        lines.append(f"  {key}: {percent:.2f}%")
    lines += ["", f"VGA engine frames/s: {counters['engine_frames']/seconds:.2f}",
              f"Output page generations/s: {counters['output_generations']/seconds:.2f}",
              f"Full/partial render frames: {counters['full_frames']}/{counters['partial_frames']}",
              f"Decode lines: {counters['decode_lines']}; 4bpp={counters['decode_4bpp_lines']}, 8bpp={counters['decode_8bpp_lines']}",
              f"Early skips/hash skips/adjacent copies/uploads: {counters['early_skipped_lines']}/{counters['hash_skipped_lines']}/{counters['adjacent_copied_lines']}/{counters['uploaded_lines']}",
              f"Scanline lag clamps: {counters['lag_clamps']}; discarded lag: {counters['lag_dropped_us']/1e6:.3f} s",
              "", f"Completed USB bytes/s: {counters['usb_done_bytes']/seconds:.0f}",
              f"USB submissions/completions/errors: {counters['usb_submit_count']}/{counters['usb_done_count']}/{counters['usb_failures']}"]
    if counters["usb_submit_count"]:
        lines.append(f"Mean submission size: {counters['usb_submit_bytes']/counters['usb_submit_count']:.0f} bytes")
    lines.append(f"Submission sizes <512 / 512..4095 / >=4096: {counters['usb_size_lt512']}/{counters['usb_size_lt4096']}/{counters['usb_size_ge4096']}")
    if counters["usb_done_count"]:
        lines.append(f"Mean submit-to-callback time: {counters['usb_lifetime_us']/counters['usb_done_count']:.0f} us (not physical wire time)")
    if flags:
        lines.append(f"Discarded diagnostic bytes/s: {counters['usb_discarded_bytes']/seconds:.0f}; output counters are virtual")
    lines += ["", "ISA handlers (sampled after wait asserted; not complete bus latency):"]
    for name, stats in result["isa_handlers"].items():
        mean = stats["sample_mean_ns"]
        lines.append(f"  {name}: {stats['calls_per_second']:.0f}/s; samples={stats['samples']}; mean={mean:.0f} ns" if mean is not None
                     else f"  {name}: {stats['calls_per_second']:.0f}/s; no timing samples")
    if len(result["modes"]) != 1 or result["modes"][0]["bpp"] != 8:
        lines += ["", "This is not a stable 8bpp Doom capture; repeat during the timedemo itself."]
    lines += ["", f"Maximum SWD snapshot duration: {result['max_snapshot_us']} us.",
              "Compare Doom's own timedemo result separately. These counters do not measure guest FPS or monitor refresh."]
    return "\n".join(lines) + "\n"


def main():
    sdk = Path.home() / ".pico-sdk"
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, default=ROOT / "build/doom-profile/picograph.elf")
    parser.add_argument("--seconds", type=float, default=30)
    parser.add_argument("--output", type=Path, default=ROOT / "build/doom-profile/capture")
    parser.add_argument("--from-log", type=Path, help="Summarize an existing raw capture without accessing hardware")
    parser.add_argument("--probe", default="E6633861A328292C")
    parser.add_argument("--openocd", type=Path, default=sdk / "openocd/0.12.0+dev/openocd")
    parser.add_argument("--scripts", type=Path, default=sdk / "openocd/0.12.0+dev/scripts")
    parser.add_argument("--nm", type=Path, default=sdk / "toolchain/14_2_Rel1/bin/arm-none-eabi-nm")
    args = parser.parse_args()
    if not 0.5 <= args.seconds <= 600:
        parser.error("--seconds must be between 0.5 and 600")
    if not re.fullmatch(r"[A-Za-z0-9_-]+", args.probe):
        parser.error("Invalid probe serial")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    if args.from_log:
        log = args.from_log.read_text()
    else:
        symbols = subprocess.check_output([str(args.nm), "--defined-only", str(args.elf)], text=True)
        match = re.search(r"^([0-9a-fA-F]+)\s+\w\s+picograph_perf$", symbols, re.M)
        if not match:
            parser.error("ELF has no picograph_perf symbol; build with PICOGRAPH_PROFILE=ON")
        address = int(match[1], 16)
        script = f'''
set pg_header [rp2350.cm0 read_memory {address:#x} 32 4]
if {{[lindex $pg_header 0] != {MAGIC} || [lindex $pg_header 1] != 1 || [lindex $pg_header 3] != {len(METRICS)}}} {{
    error "Profiler not running or ELF mismatch; no target memory was written"
}}
foreach core {{rp2350.cm0 rp2350.cm1}} {{
    if {{([lindex [$core read_memory 0xe0001000 32 1] 0] & 1) == 0 || ([lindex [$core read_memory 0xe000edfc 32 1] 0] & 0x01000000) == 0}} {{
        error "DWT cycle counter is disabled; cannot collect valid stage timings"
    }}
}}
for {{set i 0}} {{$i <= {math.ceil(args.seconds * 4)}}} {{incr i}} {{
    echo "PERF [rp2350.cm0 read_memory 0x400b0028 32 1] [rp2350.cm0 read_memory {address:#x} 32 {WORDS}] [rp2350.cm0 read_memory 0x400b0028 32 1]"
    sleep 250
}}
shutdown
'''
        with tempfile.TemporaryDirectory(prefix="picograph-perf-") as tmp:
            config = Path(tmp) / "capture.cfg"
            config.write_text(script)
            command = [str(args.openocd), "-s", str(args.scripts),
                       "-f", "interface/cmsis-dap.cfg", "-f", "target/rp2350.cfg",
                       "-c", f"adapter serial {args.probe}", "-c", "adapter speed 5000",
                       "-c", "gdb_port disabled", "-c", "tcl_port disabled",
                       "-c", "telnet_port disabled", "-c", "init", "-f", str(config)]
            proc = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                  text=True, timeout=args.seconds * 2 + 30)
            log = proc.stdout
        args.output.with_suffix(".log").write_text(log)
        if proc.returncode:
            parser.error(f"OpenOCD failed; see {args.output.with_suffix('.log')}")
    samples = parse_samples(log)
    result = summarize(samples)
    if not args.from_log:
        result["elf"] = str(args.elf.resolve())
        result["elf_sha256"] = hashlib.sha256(args.elf.read_bytes()).hexdigest()
    result["samples"] = samples
    args.output.with_suffix(".json").write_text(json.dumps(result, indent=2) + "\n")
    report = render_report(result)
    args.output.with_suffix(".txt").write_text(report)
    print(report, end="")


if __name__ == "__main__":
    main()
