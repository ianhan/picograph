#!/usr/bin/env python3
"""Observe PICOMEM2 GPIO34 wait requests using an otherwise unused PIO1 block.

Requires the matching PICOMEM2/VGA profiling ELF. Does not halt CPUs or flash.
Writes only PIO1 configuration/instructions and its reset bit; never changes
GPIO configuration or the active ISA PIO0. PIO1 must have reset configuration,
no SDK instruction allocation and no GPIO assigned to it. It is reset on exit.
"""
import argparse
import hashlib
import json
import math
from pathlib import Path
import re
import subprocess
import tempfile

from capture_perf import MAGIC, ROOT, WORDS, delta


def parse_capture(log, clock_hz):
    windows = []
    for line in log.splitlines():
        if not line.startswith("WAIT "):
            continue
        values = [int(v, 0) for v in line.split()[1:]]
        # Start/end timer, high observations, edges, clocks, profile headers,
        # and the first up-to-eight complete pulses in this window.
        if not 5 + 2 * WORDS <= len(values) <= 5 + 2 * WORDS + 8:
            raise ValueError("Incomplete wait capture")
        if any(v < 0 or v > 0xffffffff for v in values):
            raise ValueError("Counter outside unsigned 32-bit range")
        begin, end, high, edges, clocks = values[:5]
        before, after = values[5:5+WORDS], values[5+WORDS:5+2*WORDS]
        if (before[:5] != after[:5] or before[:2] != [MAGIC, 1]
                or before[3] != WORDS - 28):
            raise ValueError("Profiler changed during wait capture")
        if before[2] != clock_hz:
            raise ValueError("Clock does not match capture")
        timer_us = delta(begin, end)
        seconds = clocks / clock_hz
        # The timer surrounds the SWD enable/disable writes, so it is longer.
        if not 0.05 <= seconds <= 2 or not 0 <= timer_us - seconds*1e6 <= 20_000:
            raise ValueError("PIO clock counter disagrees with timer; reject capture")
        if high * 2 > clocks + 2 or edges > clocks // 3 + 1:
            raise ValueError("Impossible PIO counts")
        pulse_ticks = values[5+2*WORDS:]
        if any(2*n > clocks for n in pulse_ticks):
            raise ValueError("Pulse width exceeds enabled window")
        windows.append({
            "start_us": begin, "timer_span_us": timer_us, "seconds": seconds,
            "clocks": clocks, "high_observations": high, "edges": edges,
            "wait_percent": 200 * high / clocks,
            "requests_per_second": edges / seconds,
            "mean_request_ns": 2 * high * 1e9 / clock_hz / edges if edges else None,
            "sample_width_ns": [(2*n + 1.5) * 1e9 / clock_hz for n in pulse_ticks],
            "sample_width_ticks": pulse_ticks,
            "profile_before": before, "profile_after": after,
            "mode_stable": before[5:12] == after[5:12],
            "mode": before[5:12],
        })
    if not windows or "PIO1_RESTORED" not in log:
        raise ValueError("No completed capture/cleanup; inspect raw log")
    return windows


def capture_script(address, allocation, instructions, labels, windows):
    code = " ".join(hex(i) for i in instructions)
    configs = []
    for sm, first, last in ((0, "width_start", "width_high"),
                            (1, "duty_start", "duty_high"),
                            (2, "edges_start", "edges_end"),
                            (3, "clock_start", "clock_start")):
        base = 0x503000c8 + sm * 24
        execctrl = (18 << 24) | (labels[last] << 12) | (labels[first] << 7)
        configs.append(f"""
    wr {base:#x} 0x10000
    wr {base+4:#x} {execctrl:#x}
    wr {base+8:#x} 0x80000000
    wr {base+20:#x} 0
""")
    initialize = []
    for sm, first in enumerate(("width_start", "duty_start", "edges_start", "clock_start")):
        instr = 0x503000d8 + sm * 24
        initialize.append(f"""
        wr {instr-8:#x} 0
        wr {instr-8:#x} 0x80000000
        wr {instr:#x} {instructions[labels['init_x']]:#x}
        wr {instr:#x} {labels[first]}
""")
    return f"""
proc rd {{addr}} {{ return [lindex [rp2350.cm0 read_memory $addr 32 1] 0] }}
proc wr {{addr value}} {{ rp2350.cm0 write_memory $addr 32 [list $value] }}
set header [rp2350.cm0 read_memory {address:#x} 32 12]
if {{[lindex $header 0] != {MAGIC} || [lindex $header 1] != 1 || [lindex $header 3] != {WORDS-28}}} {{
    error "Matching PICOMEM2 profiling firmware required"
}}
if {{[rd {allocation+4:#x}] != 0 || [rd 0x50300000] != 0 || [rd 0x5030000c] != 0 ||
     [rd 0x50300168] != 0 || [rd 0x50300038] != 0 || [rd 0x50300030] != 0 ||
     [rd 0x50300170] != 0 || [rd 0x50300174] != 0 || [rd 0x5030017c] != 0 || [rd 0x50300180] != 0 ||
     ([rd 0x40020000] & 0x1000) != 0}} {{
    error "PIO1 is allocated, configured, or held in reset; no writes performed"
}}
for {{set sm 0}} {{$sm < 4}} {{incr sm}} {{
    set base [expr {{0x503000c8 + 24*$sm}}]
    if {{[rd $base] != 0x10000 || [rd [expr {{$base+4}}]] != 0x1f000 ||
        [rd [expr {{$base+8}}]] != 0xc0000 || [rd [expr {{$base+20}}]] != 0x14000000}} {{
        error "PIO1 SM configuration is not reset state; no writes performed"
    }}
}}
for {{set pin 0}} {{$pin < 48}} {{incr pin}} {{
    if {{([rd [expr {{0x40028004 + 8*$pin}}]] & 31) == 7}} {{
        error "GPIO assigned to PIO1; no writes performed"
    }}
}}
if {{([rd 0x40028114] & 31) != 5 || ([rd 0x4003808c] & 0x40) == 0}} {{
    error "GPIO34 is not SIO with input enabled; no writes performed"
}}
echo "PREFLIGHT_OK $header"
set failed [catch {{
    wr 0x50300168 16
    rp2350.cm0 write_memory 0x50300048 32 {{{code}}}
{''.join(configs)}
    for {{set w 0}} {{$w < {windows}}} {{incr w}} {{
        wr 0x50300000 0xff0
{''.join(initialize)}
        set before [rp2350.cm0 read_memory {address:#x} 32 {WORDS}]
        set start [rd 0x400b0028]
        wr 0x50300000 15
        sleep [expr {{247 + ($w*17)%13}}]
        wr 0x50300000 0
        set end [rd 0x400b0028]
        set after [rp2350.cm0 read_memory {address:#x} 32 {WORDS}]
        set counts {{}}
        foreach sm {{1 2 3}} {{
            set instr [expr {{0x503000d8 + 24*$sm}}]
            wr $instr {instructions[labels['read_x']]:#x}
            wr $instr {instructions[labels['push_x']]:#x}
            lappend counts [rd [expr {{0x50300020 + 4*$sm}}]]
        }}
        set level [expr {{([rd 0x5030000c] >> 4) & 15}}]
        set widths {{}}
        for {{set i 0}} {{$i < $level}} {{incr i}} {{
            lappend widths [rd 0x50300020]
        }}
        echo "WAIT $start $end $counts $before $after $widths"
    }}
}} reason]
# Only this unused peripheral is reset, including its FIFOs and configuration.
wr 0x50300000 0
wr 0x40022000 0x1000
wr 0x40023000 0x1000
if {{([rd 0x40020008] & 0x1000) == 0 || [rd 0x50300000] != 0 || [rd 0x50300168] != 0}} {{
    error "PIO1 cleanup failed"
}}
echo "PIO1_RESTORED"
if {{$failed}} {{ error $reason }}
shutdown
"""


def main():
    sdk = Path.home() / ".pico-sdk"
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, default=ROOT / "build/doom-profile/picograph.elf")
    parser.add_argument("--seconds", type=float, default=15)
    parser.add_argument("--output", type=Path, default=ROOT / "build/doom-profile/isa-wait")
    parser.add_argument("--from-log", type=Path)
    parser.add_argument("--probe", default="E6633861A328292C")
    args = parser.parse_args()
    if not 0.5 <= args.seconds <= 120 or not re.fullmatch(r"[A-Za-z0-9_-]+", args.probe):
        parser.error("Invalid duration or probe serial")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    if args.from_log:
        log = args.from_log.read_text()
    else:
        symbols = subprocess.check_output([str(sdk / "toolchain/14_2_Rel1/bin/arm-none-eabi-nm"),
                                           "--defined-only", str(args.elf)], text=True)
        def symbol(pattern):
            matches = re.findall(r"^([0-9a-fA-F]+)\s+\w\s+" + pattern + r"$", symbols, re.M)
            if len(matches) != 1:
                parser.error(f"Cannot uniquely locate {pattern} in ELF")
            return int(matches[0], 16)
        address = symbol("picograph_perf")
        allocation = symbol(r"\S*_used_instruction_space\S*")
        with tempfile.TemporaryDirectory(prefix="picograph-wait-") as tmp:
            program = Path(tmp) / "probe.json"
            subprocess.run([str(sdk / "tools/2.2.0/pioasm/pioasm"), "-o", "json",
                            str(ROOT / "tools/isa_wait_probe.pio"), str(program)], check=True)
            pio = json.loads(program.read_text())["programs"][0]
            instructions = [int(i["hex"], 16) for i in pio["instructions"]]
            config = Path(tmp) / "capture.cfg"
            config.write_text(capture_script(address, allocation, instructions,
                                            pio["publicLabels"], math.ceil(args.seconds*4)))
            args.output.with_suffix(".cfg").write_text(config.read_text())
            command = [str(sdk / "openocd/0.12.0+dev/openocd"),
                       "-s", str(sdk / "openocd/0.12.0+dev/scripts"),
                       "-f", "interface/cmsis-dap.cfg", "-f", "target/rp2350.cfg",
                       "-c", f"adapter serial {args.probe}", "-c", "adapter speed 5000",
                       "-c", "gdb port disabled", "-c", "tcl port disabled",
                       "-c", "telnet port disabled", "-c", "init", "-f", str(config)]
            proc = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            log = proc.stdout
        args.output.with_suffix(".log").write_text(log)
        if proc.returncode:
            parser.error(f"Capture failed; see {args.output.with_suffix('.log')}")
    header = re.search(r"^PREFLIGHT_OK (.+)$", log, re.M)
    if not header:
        parser.error("No successful hardware preflight in log")
    clock_hz = int(header[1].split()[2], 0)
    windows = parse_capture(log, clock_hz)
    result = {"clock_hz": clock_hz, "windows": windows}
    if not args.from_log:
        result.update(elf=str(args.elf.resolve()),
                      elf_sha256=hashlib.sha256(args.elf.read_bytes()).hexdigest())
    args.output.with_suffix(".json").write_text(json.dumps(result, indent=2) + "\n")
    for bpp in sorted({w["mode"][2] for w in windows if w["mode_stable"]}):
        group = [w for w in windows if w["mode_stable"] and w["mode"][2] == bpp]
        clocks = sum(w["clocks"] for w in group)
        high = sum(w["high_observations"] for w in group)
        edges = sum(w["edges"] for w in group)
        mean = 2 * high * 1e9 / clock_hz / edges if edges else 0
        print(f"bpp={bpp}: {clocks/clock_hz:.3f} s; wait asserted {200*high/clocks:.2f}%; "
              f"{edges*clock_hz/clocks:.0f} requests/s; mean {mean:.1f} ns/request")
    print("GPIO34 request duration includes all cycle types; not full host bus latency. "
          "Pulse-width samples are short bursts; aggregate counts cover each enabled window. PIO1 restored.")


if __name__ == "__main__":
    main()
