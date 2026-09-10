#!/usr/bin/env python3
"""Passively record short ISA MEMW/IOCHRDY bursts through unused PIO1.

No CPU halts, flash, GPIO writes, DMA, or target SRAM writes. Four joined RX
FIFOs hold 128 GPIO28..34 samples, spaced 8 system clocks. AS=0 hides MEMW;
those values are excluded. GPIO34 is the board's wait request, not the actual
ISA IOCHRDY pin. Timing includes unknown board propagation and input sync.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tempfile

from capture_perf import MAGIC, ROOT, WORDS
from capture_isa_wait import capture_script as wait_script

SAMPLE_CLOCKS = 8
SAMPLES = 128


def unpack_words(words):
    if len(words) != 32 or any(not 0 <= word < (1 << 28) for word in words):
        raise ValueError("Expected 32 complete 28-bit FIFO words")
    return [(word >> shift) & 127 for word in words for shift in (21, 14, 7, 0)]


def interval_bounds(start, end, clock_hz):
    """Difference of two observed edge bounds, including both quantizations."""
    lo, hi = end[0] - start[1], end[1] - start[0]
    return {"min_ns": lo * 1e9 / clock_hz, "max_ns": hi * 1e9 / clock_hz,
            "mid_ns": (lo+hi) * .5e9 / clock_hz}


def interior_cycles(samples, clock_hz):
    """Extract complete writes with a MEMW rising edge observed in the burst.

    The first already-high MEMW value is not a rising edge. Each accepted
    start/release must span adjacent AS=1 samples, and exactly one complete
    wait pulse must lie unambiguously inside the strobe. A subsequent MEMW
    start adds a gap measurement when that edge is also directly observed.
    This excludes censored, mux-hidden, or ambiguously ordered edges; the
    finite burst preferentially contains shorter cycles and shorter gaps.
    """
    if len(samples) != SAMPLES or clock_hz <= 0:
        raise ValueError("Invalid sample count or clock")
    mw_edges, wait_edges = [], []
    previous_mw = None
    previous_wait = bool(samples[0] & 64)
    last_mw_time = None
    for i, state in enumerate(samples):
        t = i * SAMPLE_CLOCKS
        wait = bool(state & 64)
        if wait != previous_wait:
            wait_edges.append((wait, (t-SAMPLE_CLOCKS, t)))
            previous_wait = wait
        if state & 32:  # A MEMW value exists only while AS is high.
            mw = bool(state & 2)
            if previous_mw is not None and mw != previous_mw:
                mw_edges.append((mw, (last_mw_time, t)))
            previous_mw, last_mw_time = mw, t

    complete = []
    for index, (rising, start) in enumerate(mw_edges[:-1]):
        if not rising:
            continue
        release_is_high, release = mw_edges[index+1]
        if release_is_high or any(b-a != SAMPLE_CLOCKS for a, b in (start, release)):
            continue
        # Include every wait transition through this strobe, so an extra
        # pulse cannot be silently substituted or assigned to another cycle.
        transitions = [(level, bounds) for level, bounds in wait_edges
                       if start[0] < bounds[1] <= release[1]]
        if len(transitions) != 2 or [level for level, _ in transitions] != [True, False]:
            continue
        wait_rise, wait_fall = [bounds for _, bounds in transitions]
        if start[1] > wait_rise[0] or wait_fall[1] > release[0]:
            continue
        # Concurrent read/I/O strobes would make the shared wait ambiguous.
        if any(state & 32 and state & 13
               for state in samples[start[1]//SAMPLE_CLOCKS:release[1]//SAMPLE_CLOCKS]):
            continue
        edges = {"memw_start": start, "wait_rise": wait_rise,
                 "wait_fall": wait_fall, "memw_release": release}
        intervals = {
            "strobe_to_wait": interval_bounds(start, wait_rise, clock_hz),
            "wait_width": interval_bounds(wait_rise, wait_fall, clock_hz),
            "wait_to_strobe_release": interval_bounds(wait_fall, release, clock_hz),
            "strobe_width": interval_bounds(start, release, clock_hz),
        }
        other_cycle = None
        if index+2 < len(mw_edges):
            next_rising, next_start = mw_edges[index+2]
            if next_rising and next_start[1]-next_start[0] == SAMPLE_CLOCKS:
                edges["next_memw_start"] = next_start
                intervals["gap_to_next_memw"] = interval_bounds(release, next_start, clock_hz)
                other_cycle = any(state & 32 and state & 13 for state in
                                  samples[release[1]//SAMPLE_CLOCKS:next_start[1]//SAMPLE_CLOCKS])
        complete.append({"intervals": intervals, "edge_clock_bounds": edges,
                         "other_cycle_in_gap": other_cycle})
    return complete


def analyze_samples(samples, clock_hz):
    """Return bounded digital intervals; incomplete/ambiguous bursts are rejected.

    An edge after sample a and by sample b is represented [a,b]. The trigger
    only establishes a MEMW cycle in progress: arming and mux qualification
    do not timestamp its initial edge. Initial strobe intervals are omitted.
    Analog delay and synchronizer skew are not included in these bounds.
    """
    if len(samples) != SAMPLES or clock_hz <= 0:
        raise ValueError("Invalid sample count or clock")
    if samples[0] & 64:
        return {"valid": False, "reason": "Wait already asserted at first sample"}
    times = [i * SAMPLE_CLOCKS for i in range(SAMPLES)]
    wait_rise = wait_fall = release = next_start = None
    previous_wait = False
    previous_mw = True  # Qualified triggering established a real high sample.
    last_mw_time = None
    saw_initial_high = False
    other_cycle_in_gap = False
    for i, state in enumerate(samples):
        t = times[i]
        wait = bool(state & 64)
        if wait != previous_wait:
            interval = (times[i-1], t)
            if wait and wait_rise is None:
                wait_rise = interval
            elif not wait and wait_rise is not None and wait_fall is None:
                wait_fall = interval
            previous_wait = wait
        if not state & 32:  # AS low: GPIO28..31 carry address bits.
            continue
        mw = bool(state & 2)
        if release is not None and next_start is None and state & 13:
            other_cycle_in_gap = True
        if mw and release is None:
            saw_initial_high = True
        if mw != previous_mw:
            if last_mw_time is None:
                return {"valid": False, "reason": "Initial MEMW high was not sampled"}
            interval = (last_mw_time, t)
            if not mw and release is None:
                release = interval
            elif mw and release is not None:
                next_start = interval
                break
            previous_mw = mw
        last_mw_time = t
    if not saw_initial_high or any(edge is None for edge in (wait_rise, wait_fall, release, next_start)):
        return {"valid": False, "reason": "Burst lacks a complete wait, MEMW release, or next MEMW start"}
    if wait_rise[1] > release[0] or wait_fall[1] > release[0]:
        return {"valid": False, "reason": "Wait pulse cannot be assigned to the first MEMW cycle"}
    # These edges must be observed across adjacent valid samples. Long mux
    # blind intervals would otherwise masquerade as accurate timestamps.
    if any(b-a > SAMPLE_CLOCKS for a, b in (release, next_start)):
        return {"valid": False, "reason": "Mux hid a MEMW edge"}

    intervals = {
        "wait_width": interval_bounds(wait_rise, wait_fall, clock_hz),
        "wait_to_strobe_release": interval_bounds(wait_fall, release, clock_hz),
        "gap_to_next_memw": interval_bounds(release, next_start, clock_hz),
    }
    return {"valid": True, "intervals": intervals, "other_cycle_in_gap": other_cycle_in_gap,
            "edge_clock_bounds": {"wait_rise": wait_rise,
                                  "wait_fall": wait_fall, "memw_release": release,
                                  "next_memw_start": next_start}}


def parse_capture(log):
    if "PIO1_RESTORED" not in log:
        raise ValueError("Capture cleanup not confirmed")
    captures = []
    for line in log.splitlines():
        if not line.startswith("BUS "):
            continue
        values = [int(v, 0) for v in line.split()[1:]]
        if len(values) != 24 + 32 or any(v < 0 or v > 0xffffffff for v in values):
            raise ValueError("Malformed burst record")
        before, after, words = values[:12], values[12:24], values[24:]
        if (before[:2] != [MAGIC, 1] or before[:5] != after[:5]
                or before[3] != WORDS - 28):
            raise ValueError("Profiler changed during capture")
        samples = unpack_words(words)
        result = analyze_samples(samples, before[2])
        interior = interior_cycles(samples, before[2])
        if before[5:12] != after[5:12] or before[7] != 8:
            result = {"valid": False, "reason": "Not stable 8bpp mode"}
            interior = []
        captures.append({"before": before, "after": after, "samples": samples,
                         "interior_cycles": interior, **result})
    if not captures:
        raise ValueError("No complete FIFO bursts")
    return captures


def capture_script(address, allocation, instructions, labels, bursts):
    # Reuse the existing, tested all-PIO1/SDK/GPIO reset-state preflight.
    dummy = {k: 0 for k in ("width_start", "width_high", "duty_start", "duty_high",
                            "edges_start", "edges_end", "clock_start", "init_x", "read_x", "push_x")}
    preflight = wait_script(address, allocation, [0], dummy, 0).partition("set failed [catch {")[0]
    config = []
    init = []
    for sm in range(4):
        base = 0x503000c8 + sm * 24
        execctrl = (17 << 24) | (labels["sample"] << 12) | (labels["sample"] << 7)
        config.append(f"wr {base:#x} 0x10000\nwr {base+4:#x} {execctrl:#x}\n"
                      f"wr {base+8:#x} 0x81c90000\nwr {base+20:#x} 0x60000")
        injected = [instructions[labels["init_y"]] | (sm * 8)] + [
            instructions[labels[name]] for name in ("load_y", "shift_y", "save_y", "clear_isr")]
        init.append(f"wr {base+8:#x} 0\nwr {base+8:#x} 0x81c90000\n" +
                    "\n".join(f"wr {base+16:#x} {word:#x}" for word in injected) +
                    f"\nwr {base+16:#x} {labels['arm']}")
    code = " ".join(hex(i) for i in instructions)
    return preflight + f"""
for {{set pin 28}} {{$pin <= 34}} {{incr pin}} {{
    if {{([rd [expr {{0x40038004 + 4*$pin}}]] & 0x40) == 0}} {{error "Observer pin input disabled"}}
}}
if {{([rd 0x400280ec] & 0x30000) != 0x10000}} {{error "GPIO29 MEMW input inversion differs"}}
set failed [catch {{
    wr 0x50300168 16
    rp2350.cm0 write_memory 0x50300048 32 {{{code}}}
    {chr(10).join(config)}
    for {{set b 0}} {{$b < {bursts}}} {{incr b}} {{
        wr 0x50300000 0xff0
        {chr(10).join(init)}
        set before [rp2350.cm0 read_memory {address:#x} 32 12]
        wr 0x50300000 15
        sleep [expr {{2 + ($b*7)%5}}]
        wr 0x50300000 0
        set after [rp2350.cm0 read_memory {address:#x} 32 12]
        set level [rd 0x5030000c]
        if {{($level & 0xf0f0f0f0) != 0x80808080}} {{echo "INCOMPLETE $b $level"; continue}}
        set words {{}}
        for {{set sm 0}} {{$sm < 4}} {{incr sm}} {{
            for {{set i 0}} {{$i < 8}} {{incr i}} {{
                lappend words [rd [expr {{0x50300020 + 4*$sm}}]]
            }}
        }}
        echo "BUS $before $after $words"
    }}
}} reason]
wr 0x50300000 0
wr 0x40022000 0x1000
wr 0x40023000 0x1000
if {{([rd 0x40020008] & 0x1000) == 0 || [rd 0x50300000] != 0 || [rd 0x50300168] != 0}} {{error "PIO1 cleanup failed"}}
echo "PIO1_RESTORED"
if {{$failed}} {{error $reason}}
shutdown
"""


def main():
    sdk = Path.home() / ".pico-sdk"
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--bursts", type=int, default=100)
    parser.add_argument("--output", type=Path, default=ROOT / "build/isa-bus")
    parser.add_argument("--from-log", type=Path)
    parser.add_argument("--probe", default="E6633861A328292C")
    args = parser.parse_args()
    if not 1 <= args.bursts <= 2000 or not re.fullmatch(r"[A-Za-z0-9_-]+", args.probe):
        parser.error("Invalid burst count or probe serial")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    if args.from_log:
        log = args.from_log.read_text()
    else:
        symbols = subprocess.check_output([str(sdk / "toolchain/14_2_Rel1/bin/arm-none-eabi-nm"),
                                           "--defined-only", str(args.elf)], text=True)
        def symbol(pattern):
            matches = re.findall(r"^([0-9a-fA-F]+)\s+\w\s+" + pattern + r"$", symbols, re.M)
            if len(matches) != 1:
                raise ValueError(f"Cannot uniquely locate {pattern}")
            return int(matches[0], 16)
        with tempfile.TemporaryDirectory(prefix="isa-bus-") as tmp:
            program = Path(tmp) / "pio.json"
            subprocess.run([str(sdk / "tools/2.2.0/pioasm/pioasm"), "-o", "json",
                            str(ROOT / "tools/isa_bus_probe.pio"), str(program)], check=True)
            pio = json.loads(program.read_text())["programs"][0]
            instructions = [int(i["hex"], 16) for i in pio["instructions"]]
            script = capture_script(symbol("picograph_perf"), symbol(r"\S*_used_instruction_space\S*"),
                                    instructions, pio["publicLabels"], args.bursts)
            config = Path(tmp) / "capture.cfg"
            config.write_text(script)
            args.output.with_suffix(".cfg").write_text(script)
            command = [str(sdk / "openocd/0.12.0+dev/openocd"), "-s", str(sdk / "openocd/0.12.0+dev/scripts"),
                       "-f", "interface/cmsis-dap.cfg", "-f", "target/rp2350.cfg", "-c", f"adapter serial {args.probe}",
                       "-c", "adapter speed 5000", "-c", "gdb port disabled", "-c", "tcl port disabled",
                       "-c", "telnet port disabled", "-c", "init", "-f", str(config)]
            proc = subprocess.run(command, capture_output=True, text=True)
            log = proc.stdout + proc.stderr
            args.output.with_suffix(".log").write_text(log)
            if proc.returncode:
                parser.error(f"Capture failed; see {args.output.with_suffix('.log')}")
    captures = parse_capture(log)
    result = {"clock_hz": captures[0]["before"][2], "sample_clocks": SAMPLE_CLOCKS,
              "captures": captures, "elf": str(args.elf.resolve()),
              "limitations": ["Sparse bursts, not all transactions", "Mux-hidden samples excluded",
                              "Initial MEMW edge is not timestamped",
                              "Complete pairs select gaps that fit the finite burst window",
                              "Complete interior cycles favor shorter writes that fit the remaining window",
                              "Gap includes host work, other traffic, and bus recovery",
                              "Other-cycle flag means observed traffic only, not proof of absence",
                              "Interval midpoint quantization is plus/minus one sample period",
                              "Digital edge bounds exclude unknown GPIO/synchronizer propagation",
                              "GPIO34 is the board wait request, not ISA IOCHRDY"]}
    if not args.from_log:
        result["elf_sha256"] = hashlib.sha256(args.elf.read_bytes()).hexdigest()
    args.output.with_suffix(".json").write_text(json.dumps(result, indent=2) + "\n")
    valid = [c for c in captures if c["valid"]]
    print(f"{len(valid)}/{len(captures)} complete qualified MEMW bursts; PIO1 restored.")
    if valid:
        for name in valid[0]["intervals"]:
            mean = sum(c["intervals"][name]["mid_ns"] for c in valid) / len(valid)
            print(f"{name}: {mean:.1f} ns mean estimate")
    interior = [cycle for burst in captures for cycle in burst["interior_cycles"]]
    print(f"{len(interior)} complete interior writes with directly observed MEMW starts.")
    if interior:
        for name in ("strobe_to_wait", "strobe_width"):
            mean = sum(c["intervals"][name]["mid_ns"] for c in interior) / len(interior)
            print(f"interior {name}: {mean:.1f} ns mean estimate (window-selected writes)")


if __name__ == "__main__":
    main()
