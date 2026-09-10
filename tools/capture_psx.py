#!/usr/bin/env python3
"""Read PSX counters and command traces over SWD without halting or resetting."""
import argparse
import hashlib
import json
import math
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
FIELDS = [(name, int(count)) for name, count in re.findall(
    r"PSX_DEBUG_FIELD\((\w+), (\d+)\)",
    (ROOT / "src/modules/psx/debug_fields.def").read_text())]
OFFSETS = {}
WORDS = 0
for name, count in FIELDS:
    OFFSETS[name] = WORDS
    WORDS += count
PREFIX = OFFSETS["io_trace"]
MAGIC = 0x50535844
RINGS = ("io_trace", "ingress", "execution", "control", "packet")


def decode_fields(words):
    if len(words) != PREFIX or words[:3] != [MAGIC, 1, WORDS * 4]:
        raise ValueError("PSX debug ABI mismatch or incomplete snapshot")
    result = {}
    for name, count in FIELDS:
        if name in RINGS:
            break
        values = words[OFFSETS[name]:OFFSETS[name] + count]
        result[name] = values[0] if count == 1 else values
    result["draw_time"] = (result["draw_time"] ^ 0x80000000) - 0x80000000
    return result


def stable_records(first, second):
    if len(first) != len(second) or len(first) % 4:
        raise ValueError("Incomplete ring read")
    records = []
    for offset in range(0, len(first), 4):
        a, b = first[offset:offset + 4], second[offset:offset + 4]
        if a == b and a[0] != 0:
            records.append(dict(sequence=a[0], us=a[1], value=a[2], metadata=a[3]))
    # Sequence numbers commit last; exclude every record that changed
    # between the two reads. Sort relative to the newest retained sequence
    # to handle the uint32_t wrap without treating it as a reset.
    if records:
        newest = records[0]["sequence"]
        for record in records[1:]:
            if 0 < (record["sequence"] - newest) & 0xffffffff < 0x80000000:
                newest = record["sequence"]
        records.sort(key=lambda r: (newest - r["sequence"]) & 0xffffffff, reverse=True)
    return records


def parse_log(log):
    samples, rings = [], {}
    for line in log.splitlines():
        if line.startswith("PSX "):
            values = [int(w, 0) for w in line.split()[1:]]
            if len(values) != PREFIX + 2:
                raise ValueError("Incomplete PSX snapshot")
            sample = decode_fields(values[1:-1])
            sample["capture_start_us"], sample["capture_end_us"] = values[0], values[-1]
            sample["capture_span_us"] = (values[-1] - values[0]) & 0xffffffff
            sample["publish_age_us"] = (values[-1] - sample["snapshot_us"]) & 0xffffffff
            samples.append(sample)
        elif line.startswith("PSX_TRACE "):
            _, name, passno, *raw = line.split()
            if name not in RINGS:
                raise ValueError("Unknown trace ring")
            words = [int(w, 0) for w in raw]
            if len(words) != dict(FIELDS)[name]:
                raise ValueError("Incomplete trace ring")
            rings[name, int(passno)] = words
    if not samples:
        raise ValueError("No consistent live snapshots captured")
    traces = {name: stable_records(rings[name, 0], rings[name, 1]) for name in RINGS}
    return dict(samples=samples, traces=traces)


def render_report(result):
    samples = result["samples"]
    first, last = samples[0], samples[-1]
    elapsed = ((last["capture_start_us"] - first["capture_start_us"]) & 0xffffffff) / 1e6
    lines = [f"PSX live capture: {len(samples)} snapshots over {elapsed:.2f}s"]
    for name in ("gp0_received", "gp1_received", "gp0_executed", "gpuinfo_queries",
                 "cmd_dropped", "commit_stretches", "io_aborted", "psx_io_aborted",
                 "read_timeouts", "soft_resets", "fifo_resets", "frames", "lines",
                 "presentations", "scanouts", "scanout_us", "gpu_write_us"):
        lines.append(f"{name}: {last[name]} since boot; +{(last[name]-first[name]) & 0xffffffff} during capture")
    lines += [f"queue: {(last['cmd_head']-last['cmd_tail']) & 0xffffffff}; high water: {last['queue_high_water']}",
              f"max GPU word execution: {last['gpu_write_max_us']}us; max scanout: {last['scanout_max_us']}us",
              f"GPU: InCmd={last['incmd']:#x} command={last['command']:#04x} FIFO={last['gpu_fifo']} draw_time={last['draw_time']}",
              f"GPUSTAT={last['gpustat']:#010x}; display off={last['display_off']}; mode={last['display_mode']:#x}; clip={last['clip']}",
              f"snapshot age={last['publish_age_us']}us; GC ready={last['gc_ready']}",
              f"I/O reads by offset: {last['io_reads']}", f"I/O writes by offset: {last['io_writes']}"]
    if last["incmd"] == 4:  # INCMD_FBWRITE in the vendored GPU.
        x, y, width, height, cur_x, cur_y = last["transfer"]
        consumed = (cur_y - y) * width + cur_x - x
        remaining = width * height - consumed
        lines.append(f"Image upload: {width}x{height} at ({x},{y}); {consumed}/{width*height} pixels consumed; {(remaining+1)//2} words remaining")
    lines.append("Recent GP1 writes (us, word, queue position):")
    for record in result["traces"]["control"][-24:]:
        lines.append(f"  {record['us']:10d} {record['value']:08x} {record['metadata']}")
    lines.append("Recent GP0 packet starts (us, word, queue position):")
    for record in result["traces"]["packet"][-24:]:
        lines.append(f"  {record['us']:10d} {record['value']:08x} {record['metadata']}")
    lines.append("Counters are live observations, not an atomic snapshot across both cores. Unstable trace records are excluded.")
    return "\n".join(lines) + "\n"


def main():
    sdk = Path.home() / ".pico-sdk"
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, help="Defaults to the ELF recorded in build/last-flash.json")
    parser.add_argument("--seconds", type=float, default=10)
    parser.add_argument("--output", type=Path, default=ROOT / "build/psx-live/capture")
    parser.add_argument("--from-log", type=Path)
    parser.add_argument("--probe", default="E6633861A328292C")
    args = parser.parse_args()
    if not 0.5 <= args.seconds <= 300 or not re.fullmatch(r"[A-Za-z0-9_-]+", args.probe):
        parser.error("Invalid duration or probe serial")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    if args.from_log:
        log = args.from_log.read_text()
    else:
        last = json.loads((ROOT / "build/last-flash.json").read_text())
        if args.elf is None:
            args.elf = Path(last["elf"])
        elf_hash = hashlib.sha256(args.elf.read_bytes()).hexdigest()
        if last["sha256"] != elf_hash:
            parser.error("ELF differs from the last verified flash; refusing to read guessed addresses")
        nm = sdk / "toolchain/14_2_Rel1/bin/arm-none-eabi-nm"
        symbols = subprocess.check_output([str(nm), "--defined-only", str(args.elf)], text=True)
        match = re.search(r"^([0-9a-fA-F]+)\s+\w\s+picograph_psx_debug$", symbols, re.M)
        if not match:
            parser.error("ELF lacks PSX instrumentation; build with PICOGRAPH_PSX_DEBUG=ON")
        address = int(match[1], 16)
        seq_address = address + OFFSETS["snapshot_seq"] * 4
        script = f'''
set header [rp2350.cm0 read_memory {address:#x} 32 4]
if {{[lrange $header 0 2] != [list {MAGIC:#x} 0x1 {WORDS*4:#x}]}} {{
    if {{[lindex $header 0] != {MAGIC} || [lindex $header 1] != 1 || [lindex $header 2] != {WORDS*4}}} {{
        error "PSX debug ABI mismatch"
    }}
}}
for {{set i 0}} {{$i <= {math.ceil(args.seconds * 4)}}} {{incr i}} {{
    set start [rp2350.cm0 read_memory 0x400b0028 32 1]
    set before [rp2350.cm0 read_memory {seq_address:#x} 32 1]
    set block [rp2350.cm0 read_memory {address:#x} 32 {PREFIX}]
    set after [rp2350.cm0 read_memory {seq_address:#x} 32 1]
    set end [rp2350.cm0 read_memory 0x400b0028 32 1]
    if {{$before == $after && ($before & 1) == 0}} {{ echo "PSX $start $block $end" }}
    sleep 250
}}
'''
        for name in RINGS:
            for passno in range(2):
                script += f'echo "PSX_TRACE {name} {passno} [rp2350.cm0 read_memory {address + OFFSETS[name]*4:#x} 32 {dict(FIELDS)[name]}]"\n'
        script += "shutdown\n"
        with tempfile.TemporaryDirectory(prefix="psx-live-") as tmp:
            config = Path(tmp) / "capture.cfg"
            config.write_text(script)
            command = [str(sdk / "openocd/0.12.0+dev/openocd"), "-s", str(sdk / "openocd/0.12.0+dev/scripts"),
                       "-f", "interface/cmsis-dap.cfg", "-f", "target/rp2350.cfg", "-c", f"adapter serial {args.probe}",
                       "-c", "adapter speed 5000", "-c", "gdb_port disabled", "-c", "tcl_port disabled",
                       "-c", "telnet_port disabled", "-c", "init", "-f", str(config)]
            proc = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                  text=True, timeout=args.seconds * 2 + 60)
            log = proc.stdout
        args.output.with_suffix(".log").write_text(log)
        if proc.returncode:
            parser.error(f"SWD read failed; see {args.output.with_suffix('.log')}")
    result = parse_log(log)
    if not args.from_log:
        result.update(elf=str(args.elf.resolve()), elf_sha256=elf_hash)
    args.output.with_suffix(".json").write_text(json.dumps(result, indent=2) + "\n")
    report = render_report(result)
    args.output.with_suffix(".txt").write_text(report)
    print(report, end="")


if __name__ == "__main__":
    main()
