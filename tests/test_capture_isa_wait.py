#!/usr/bin/env python3
"""Validate passive ISA measurements without connecting to any hardware.

PIO tests execute the assembled instructions one clock at a time. Tcl tests
execute the generated OpenOCD script against an in-memory peripheral stub.
"""
import importlib.util
import json
from pathlib import Path
import random
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
spec = importlib.util.spec_from_file_location("capture_isa_wait", ROOT / "tools/capture_isa_wait.py")
capture = importlib.util.module_from_spec(spec)
spec.loader.exec_module(capture)
CLOCK_HZ = 360_000_000


def profile():
    return [capture.MAGIC, 1, CLOCK_HZ, capture.WORDS - 28, 0,
            640, 400, 8, 0x40, 5, 1, 0xe3] + [0] * (capture.WORDS - 12)


def log_line(begin=1234, end=253234, high=18_000_000, edges=125_000,
             clocks=90_000_000, before=None, after=None, widths=(179, 180)):
    values = [begin, end, high, edges, clocks,
              *(profile() if before is None else before),
              *(profile() if after is None else after), *widths]
    return "WAIT " + " ".join(str(v) for v in values) + "\n"


class CaptureParserTests(unittest.TestCase):
    def parse(self, **kwargs):
        return capture.parse_capture(log_line(**kwargs) + "PIO1_RESTORED\n", CLOCK_HZ)[0]

    def test_known_aggregate_uses_enabled_pio_clocks(self):
        window = self.parse()
        self.assertEqual(window["seconds"], .25)
        self.assertEqual(window["timer_span_us"], 252_000)
        self.assertEqual(window["wait_percent"], 40)
        self.assertEqual(window["requests_per_second"], 500_000)
        self.assertEqual(window["mean_request_ns"], 800)
        self.assertEqual(window["sample_width_ticks"], [179, 180])

    def test_microsecond_timer_wrap(self):
        begin = 0xffff0000
        window = self.parse(begin=begin, end=(begin + 252_000) & 0xffffffff)
        self.assertEqual(window["timer_span_us"], 252_000)

    def test_no_requests_has_no_mean(self):
        window = self.parse(high=0, edges=0, widths=())
        self.assertIsNone(window["mean_request_ns"])
        self.assertEqual(window["wait_percent"], 0)

    def test_mode_transition_is_retained_and_marked(self):
        after = profile()
        after[7] = 4
        self.assertFalse(self.parse(after=after)["mode_stable"])

    def test_offline_summary_weights_different_window_lengths(self):
        log = "PREFLIGHT_OK " + " ".join(str(v) for v in profile()[:12]) + "\n"
        log += log_line()
        log += log_line(begin=300_000, end=802_000, clocks=180_000_000,
                        high=9_000_000, edges=250_000)
        # Mode-changing windows must not contribute to the stable-mode mean.
        after = profile()
        after[7] = 4
        log += log_line(after=after, high=45_000_000)
        log += "PIO1_RESTORED\n"
        with tempfile.TemporaryDirectory(prefix="isa-wait-summary-") as tmp:
            source = Path(tmp) / "capture.log"
            output = Path(tmp) / "summary"
            source.write_text(log)
            result = subprocess.run([sys.executable, "-B", str(ROOT / "tools/capture_isa_wait.py"),
                                     "--from-log", str(source), "--output", str(output)],
                                    check=True, capture_output=True, text=True)
            saved = json.loads(output.with_suffix(".json").read_text())
        self.assertEqual(len(saved["windows"]), 3)
        self.assertIn("0.750 s; wait asserted 20.00%; 500000 requests/s; mean 400.0 ns/request", result.stdout)

    def test_rejects_missing_cleanup_and_short_record(self):
        with self.assertRaises(ValueError):
            capture.parse_capture(log_line(), CLOCK_HZ)
        with self.assertRaises(ValueError):
            capture.parse_capture("WAIT 0 1 2\nPIO1_RESTORED\n", CLOCK_HZ)

    def test_rejects_incompatible_or_changed_abi(self):
        for index, value in ((0, 0), (1, 2), (2, 1), (3, 34)):
            block = profile()
            block[index] = value
            with self.subTest(index=index), self.assertRaises(ValueError):
                self.parse(before=block, after=block)
        after = profile()
        after[4] = 1
        with self.assertRaises(ValueError):
            self.parse(after=after)

    def test_rejects_impossible_timing_and_counts(self):
        for kwargs in ({"clocks": 0}, {"clocks": 360_000_001 * 2},
                       {"end": 240_000}, {"end": 400_000},
                       {"high": 45_000_002}, {"edges": 30_000_002},
                       {"high": -1}, {"edges": -1}, {"widths": (-1,)},
                       {"widths": (45_000_001,)}, {"widths": (1,) * 9}):
            with self.subTest(kwargs=kwargs), self.assertRaises(ValueError):
                self.parse(**kwargs)


class PioMachine:
    """One-clock subset of RP2350 PIO, decoding actual assembled words.

    Models JMP, WAIT GPIO, MOV, and nonblocking PUSH only. Unsupported opcode,
    delay/side-set, or output operation fails instead of silently simulating it.
    """
    def __init__(self, instructions, first, last):
        self.instructions = instructions
        self.pc = self.wrap_bottom = first
        self.wrap_top = last
        self.x = 0xffffffff
        self.isr = 0
        self.fifo = []
        self.pushes = 0

    def step(self, pin):
        word = self.instructions[self.pc]
        if word & 0x1f00:
            raise AssertionError("Unexpected delay or side-set")
        opcode = word >> 13
        operand = word & 0xff
        next_pc = self.wrap_bottom if self.pc == self.wrap_top else self.pc + 1
        if opcode == 0:  # JMP
            condition, target = operand >> 5, operand & 31
            if condition == 0:
                taken = True
            elif condition == 2:
                taken = self.x != 0
                self.x = (self.x - 1) & 0xffffffff
            elif condition == 6:
                taken = bool(pin)
            else:
                raise AssertionError(f"Unexpected JMP condition {condition}")
            if taken:
                next_pc = target
        elif opcode == 1:  # WAIT GPIO
            if operand & 0x7f != 18:
                raise AssertionError("Expected WAIT on GPIO18")
            if bool(operand & 0x80) != bool(pin):
                next_pc = self.pc
        elif opcode == 5:  # MOV
            destination, operation, source = operand >> 5, (operand >> 3) & 3, operand & 7
            if operation != 1 or source not in (1, 3) or destination not in (1, 6):
                raise AssertionError("Unexpected MOV")
            value = ~(self.x if source == 1 else 0) & 0xffffffff
            if destination == 1:
                self.x = value
            else:
                self.isr = value
        elif opcode == 4 and operand == 0:  # PUSH NOBLOCK, FJOIN_RX
            self.pushes += 1
            if len(self.fifo) < 8:
                self.fifo.append(self.isr)
            self.isr = 0
        else:
            raise AssertionError(f"Unexpected or potentially active instruction {word:#x}")
        self.pc = next_pc

    def run(self, levels):
        for pin in levels:
            self.step(pin)
        return (~self.x) & 0xffffffff


class AssembledProbeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        pioasm = Path.home() / ".pico-sdk/tools/2.2.0/pioasm/pioasm"
        if not pioasm.is_file():
            pioasm = shutil.which("pioasm")
        if not pioasm:
            raise unittest.SkipTest("pioasm unavailable")
        with tempfile.TemporaryDirectory(prefix="isa-wait-test-") as tmp:
            output = Path(tmp) / "probe.json"
            subprocess.run([str(pioasm), "-o", "json", str(ROOT / "tools/isa_wait_probe.pio"),
                            str(output)], check=True, capture_output=True, text=True)
            program = json.loads(output.read_text())["programs"][0]
        cls.instructions = [int(i["hex"], 16) for i in program["instructions"]]
        cls.labels = program["publicLabels"]

    def machine(self, first, last):
        return PioMachine(self.instructions, self.labels[first], self.labels[last])

    def test_isolated_pulse_width_for_both_quantization_phases(self):
        for width in range(1, 129):
            with self.subTest(width=width):
                sm = self.machine("width_start", "width_high")
                sm.run([0] * 17 + [1] * width + [0] * 17)
                self.assertEqual(sm.fifo, [(width - 1) // 2])
                parsed = capture.parse_capture(log_line(widths=sm.fifo) + "PIO1_RESTORED\n", CLOCK_HZ)[0]
                estimate = parsed["sample_width_ns"][0] * CLOCK_HZ / 1e9
                self.assertLessEqual(abs(estimate - width), .500000001)

    def test_width_fifo_saturation_never_stalls_observer(self):
        sm = self.machine("width_start", "width_high")
        widths = list(range(5, 45))
        for width in widths:
            sm.run([0] * 17 + [1] * width + [0] * 17)
        self.assertEqual(sm.fifo, [(w - 1) // 2 for w in widths[:8]])
        self.assertEqual(sm.pushes, len(widths))

    def test_duty_counts_one_observation_per_two_clocks(self):
        randomizer = random.Random(42)
        patterns = [[0] * 301, [1] * 301, [0, 1] * 151,
                    [1, 0] * 151, [randomizer.randrange(2) for _ in range(301)]]
        for levels in patterns:
            for length in (1, 2, 299, 300, 301):
                sm = self.machine("duty_start", "duty_high")
                self.assertEqual(sm.run(levels[:length]), sum(levels[:length - 1:2]))

    def test_edge_counter_counts_requests_without_fifo_pressure(self):
        sm = self.machine("edges_start", "edges_end")
        levels = [0] * 5
        for width in range(3, 43):
            levels += [1] * width + [0] * 5
        self.assertEqual(sm.run(levels), 40)
        self.assertEqual(sm.fifo, [])

    def test_clock_counter_counts_every_enabled_clock(self):
        for clocks in (0, 1, 2, 17, 100_000):
            sm = self.machine("clock_start", "clock_start")
            self.assertEqual(sm.run([0] * clocks), clocks)

    def run_tcl(self, invalid_preflight=False, inject_failure=False):
        if not shutil.which("tclsh"):
            self.skipTest("tclsh unavailable")
        script = capture.capture_script(0x20010000, 0x20020000, self.instructions, self.labels, 1)
        # Memory stub has reset-state PIO1 plus the required live profiler/GPIO.
        stub = """
set writes {}
set regs [dict create 0x40028114 5 0x4003808c 64 0x40020008 4096]
proc reset_pio {} {
    global regs
    dict set regs 0x50300000 0
    dict set regs 0x50300168 0
    for {set sm 0} {$sm < 4} {incr sm} {
        set base [expr {0x503000c8 + 24*$sm}]
        foreach offset {0 4 8 20} value {65536 126976 786432 335544320} {
            dict set regs [format 0x%x [expr {$base+$offset}]] $value
        }
    }
}
reset_pio
proc rp2350.cm0 {operation address width value} {
    global regs writes profile inject_failure
    set address [format 0x%x $address]
    if {$operation eq "write_memory"} {
        lappend writes [list $address $value]
        if {$inject_failure && [llength $writes] == 2} { error "Injected instruction write failure" }
        dict set regs $address [lindex $value 0]
        if {$address eq "0x40023000"} { reset_pio }
        return
    }
    if {$operation ne "read_memory"} { error "Unexpected hardware operation $operation" }
    if {$address eq "0x20010000"} { return [lrange $profile 0 [expr {$value-1}]] }
    if {$value != 1} { error "Unexpected register block read" }
    if {[dict exists $regs $address]} { return [list [dict get $regs $address]] }
    return 0
}
proc sleep {milliseconds} {}
proc echo {text} { puts $text }
proc shutdown {} {}
"""
        stub += f"set profile {{{' '.join(str(x) for x in profile())}}}\n"
        stub += f"set inject_failure {int(inject_failure)}\n"
        if invalid_preflight:
            stub += "dict set regs 0x50300000 1\n"
        stub += "set result [catch {\n" + script + "\n} reason]\n"
        stub += 'puts "RESULT $result $reason"\nforeach write $writes { puts "WRITE $write" }\n'
        return subprocess.run(["tclsh"], input=stub, text=True, capture_output=True, check=True).stdout

    def test_generated_script_refuses_allocated_peripheral_before_any_write(self):
        output = self.run_tcl(invalid_preflight=True)
        self.assertIn("no writes performed", output)
        self.assertNotIn("WRITE ", output)

    def test_generated_script_restores_pio_after_configuration_error(self):
        output = self.run_tcl(inject_failure=True)
        self.assertIn("PIO1_RESTORED", output)
        self.assertIn("RESULT 1 Injected instruction write failure", output)
        self.assertIn("WRITE 0x40022000 0x1000", output)
        self.assertIn("WRITE 0x40023000 0x1000", output)

    def test_generated_script_writes_only_unused_pio_and_its_reset_bit(self):
        output = self.run_tcl()
        self.assertIn("RESULT 0", output)
        self.assertIn("PIO1_RESTORED", output)
        for line in output.splitlines():
            if line.startswith("WRITE "):
                _, address, *value = line.split()
                address = int(address, 16)
                if address in (0x40022000, 0x40023000):
                    self.assertEqual(value, ["0x1000"])
                else:
                    self.assertTrue(0x50300000 <= address < 0x50301000, line)


if __name__ == "__main__":
    unittest.main()
