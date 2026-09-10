#!/usr/bin/env python3
"""Validate raw passive recorder with actual assembled PIO, without hardware."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import capture_isa_bus as capture


class Machine:
    """One-clock PIO subset; rejects unsupported instructions and pin writes.

    IN is left-shifting with autopush 28, OUT is right-shifting. Joined RX
    FIFO capacity is eight words. Models instruction delays and full-FIFO
    stalls independently for each of the four state machines.
    """
    def __init__(self, program, sm):
        self.words = [int(i["hex"], 16) for i in program["instructions"]]
        self.labels = program["publicLabels"]
        self.pc = 0
        self.x = self.y = self.isr = self.osr = self.count = 0
        self.fifo = []
        self.samples = []
        self.delay = 0
        for name in ("init_y", "load_y", "shift_y", "save_y", "clear_isr"):
            word = self.words[self.labels[name]]
            if name == "init_y":
                word |= sm * 8
            self.execute(word, 0, -1, forced=True)
        self.pc = self.labels["arm"]

    def step(self, state, tick):
        if self.delay:
            self.delay -= 1
            return
        self.execute(self.words[self.pc], state, tick)

    def execute(self, word, state, tick, forced=False):
        op, arg = word >> 13, word & 255
        next_pc = self.pc + 1
        if self.pc == self.labels["sample"]:
            next_pc = self.labels["sample"]
        if op == 0:  # JMP
            condition = (arg >> 5) & 7
            if condition == 0:
                take = True
            elif condition == 1:
                take = self.x == 0
            elif condition == 4:
                take = self.y != 0
                self.y = (self.y - 1) & 0xffffffff
            elif condition == 6:
                take = bool(state & 32)
            else:
                raise AssertionError(f"Unexpected JMP condition {condition}")
            if take:
                next_pc = arg & 31
        elif op == 1:  # WAIT GPIO13 = physical GPIO29 = state bit1
            assert arg & 0x7f == 13
            if bool(state & 2) != bool(arg & 128):
                return
        elif op == 2:  # IN
            source, count = arg >> 5, arg & 31 or 32
            assert source in (0, 3), "Recorder must never read other sources"
            value = state if source == 0 else 0
            if self.count + count >= 28 and len(self.fifo) == 8:
                return
            self.isr = ((self.isr << count) | (value & ((1 << count)-1))) & 0xffffffff
            self.count += count
            if source == 0:
                self.samples.append((tick, state))
            if self.count >= 28:
                self.fifo.append(self.isr)
                self.isr = self.count = 0
        elif op == 3:  # OUT to NULL or X only, never GPIO
            destination, count = arg >> 5, arg & 31 or 32
            assert destination in (1, 3), "Recorder must never drive pins"
            value = self.osr & ((1 << count)-1)
            self.osr >>= count
            if destination == 1:
                self.x = value
        elif op == 5:  # MOV
            destination, operation, source = arg >> 5, (arg >> 3) & 3, arg & 7
            assert operation == 0
            assert source in (0, 2, 3, 6)
            value = {0: state, 2: self.y, 3: 0, 6: self.isr}[source]
            if destination == 2:
                self.y = value
            elif destination == 6:
                self.isr, self.count = value, 0
            elif destination == 7:
                self.osr = value
            else:
                raise AssertionError("Recorder MOV writes unexpected destination")
        elif op == 7:  # SET Y only, never GPIO
            assert arg >> 5 == 2
            self.y = arg & 31
        else:
            raise AssertionError(f"Unexpected opcode {op}")
        if not forced:
            self.pc = next_pc
            self.delay = (word >> 8) & 31


def trace(tick, start=100):
    """One write with a realistic low-address mux blind interval, then next write."""
    if tick < start:
        return 0x30
    if tick < start + 20:
        return 0x32
    if tick < start + 45:
        return 0x10 | (64 if tick >= start + 30 else 0)
    if tick < start + 320:
        return 0x62
    if tick < start + 400:
        return 0x22
    if tick < start + 540:
        return 0x30
    return 0x32


class RecorderTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        assembler = Path.home() / ".pico-sdk/tools/2.2.0/pioasm/pioasm"
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / "pio.json"
            subprocess.run([str(assembler), "-o", "json", str(ROOT / "tools/isa_bus_probe.pio"),
                            str(output)], check=True)
            cls.program = json.loads(output.read_text())["programs"][0]

    def run_trace(self, signal, ticks=1600):
        machines = [Machine(self.program, sm) for sm in range(4)]
        self.assertEqual([m.y for m in machines], [0, 256, 512, 768])
        for tick in range(ticks):
            for machine in machines:
                machine.step(signal(tick), tick)
        return machines

    def test_four_fifo_chunks_are_exactly_contiguous(self):
        machines = self.run_trace(trace)
        samples = [entry for machine in machines for entry in machine.samples[:32]]
        self.assertEqual([len(m.fifo) for m in machines], [8]*4)
        self.assertEqual([m.samples[0][0] for m in machines], [110, 366, 622, 878])
        self.assertEqual([t for t, _ in samples], list(range(110, 110+128*8, 8)))
        values = capture.unpack_words([word for m in machines for word in m.fifo])
        self.assertEqual(values, [trace(t) for t, _ in samples])

    def test_measured_interval_bounds_contain_true_edges(self):
        machines = self.run_trace(trace)
        values = capture.unpack_words([word for m in machines for word in m.fifo])
        result = capture.analyze_samples(values, 360_000_000)
        self.assertTrue(result["valid"], result)
        expected = {"wait_width": 290, "wait_to_strobe_release": 80, "gap_to_next_memw": 140}
        self.assertEqual(set(result["intervals"]), set(expected))
        for name, clocks in expected.items():
            interval = result["intervals"][name]
            ns = clocks * 1e9 / 360_000_000
            self.assertLessEqual(interval["min_ns"], ns)
            self.assertGreaterEqual(interval["max_ns"], ns)
            self.assertAlmostEqual(interval["max_ns"]-interval["min_ns"], 16e9/360_000_000)

    def test_every_arming_phase_preserves_stagger(self):
        # Edges before the WAIT instruction may be detected late. No code may
        # interpret the trigger as a one-clock timestamp of the initial edge.
        for start in range(1, 24):
            with self.subTest(start=start):
                machines = self.run_trace(lambda t: trace(t, start=start))
                beginnings = [m.samples[0][0] for m in machines]
                self.assertEqual([t-beginnings[0] for t in beginnings], [0, 256, 512, 768])
                result = capture.analyze_samples(capture.unpack_words([w for m in machines for w in m.fifo]),
                                                 360_000_000)
                self.assertNotIn("strobe_width", result.get("intervals", {}))

    def test_mux_address_glitches_do_not_start_capture(self):
        def signal(t):
            if 40 <= t < 90:
                return 0x12 if (t // 4) % 2 else 0x10
            return trace(t, start=200)
        machines = self.run_trace(signal)
        self.assertEqual([m.samples[0][0] for m in machines], [210, 466, 722, 978])

    def test_partial_cycle_is_not_armed(self):
        def signal(t):
            return 0x32 if t < 70 else trace(t, start=200)
        machines = self.run_trace(signal)
        self.assertEqual([m.samples[0][0] for m in machines], [210, 466, 722, 978])

    def test_rejects_mux_hidden_edges_and_incomplete_cycles(self):
        machines = self.run_trace(trace)
        values = capture.unpack_words([word for m in machines for word in m.fifo])
        result = capture.analyze_samples(values, 360_000_000)
        release = result["edge_clock_bounds"]["memw_release"][1] // 8
        hidden = values.copy()
        hidden[release-1] &= ~32
        self.assertEqual(capture.analyze_samples(hidden, 360_000_000)["reason"], "Mux hid a MEMW edge")
        for malformed in ([0x62]*128, [0x32]*128, [0x22]*128):
            self.assertFalse(capture.analyze_samples(malformed, 360_000_000)["valid"])

    def test_unpack_rejects_incomplete_or_wrong_width(self):
        for words in ([0]*31, [0]*33, [1 << 28]+[0]*31, [-1]+[0]*31):
            with self.assertRaises(ValueError):
                capture.unpack_words(words)

    def test_configuration_matches_simulation_and_cleanup(self):
        instructions = [int(i["hex"], 16) for i in self.program["instructions"]]
        script = capture.capture_script(0x20000000, 0x20000100, instructions,
                                        self.program["publicLabels"], 2)
        self.assertIn("wr 0x50300168 16", script)
        self.assertEqual(script.count("0x81c90000"), 8)
        self.assertIn("wr 0x50300000 15", script)
        self.assertIn("wr 0x40022000 0x1000", script)
        self.assertIn("wr 0x40023000 0x1000", script)
        self.assertIn("PIO1_RESTORED", script)
        self.assertNotIn(" halt", script)

    def test_parser_checks_cleanup_abi_and_mode(self):
        machines = self.run_trace(trace)
        words = [word for machine in machines for word in machine.fifo]
        before = [capture.MAGIC, 1, 360_000_000, capture.WORDS-28, 0, 320, 200, 8, 0x40, 0, 0, 0]
        def record(first=before, last=before, cleanup=True):
            return "BUS " + " ".join(map(str, first + last + words)) + ("\nPIO1_RESTORED\n" if cleanup else "\n")
        self.assertTrue(capture.parse_capture(record())[0]["valid"])
        for index in (0, 1, 3):
            malformed = before.copy()
            malformed[index] += 1
            with self.assertRaises(ValueError):
                capture.parse_capture(record(malformed, malformed))
        with self.assertRaises(ValueError):
            capture.parse_capture(record(cleanup=False))
        changed = before.copy()
        changed[7] = 4
        self.assertFalse(capture.parse_capture(record(last=changed))[0]["valid"])

    def run_tcl(self, overrides=(), failure=False):
        instructions = [int(i["hex"], 16) for i in self.program["instructions"]]
        script = capture.capture_script(0x20010000, 0x20020000, instructions,
                                        self.program["publicLabels"], 1)
        stub = """
set writes {}
set reads {}
set regs [dict create 0x40028114 5 0x400280ec 65536 0x40020008 4096]
for {set pin 28} {$pin <= 34} {incr pin} {
    dict set regs [format 0x%x [expr {0x40038004 + 4*$pin}]] 64
}
proc reset_pio {} {
    global regs
    dict set regs 0x50300000 0
    dict set regs 0x50300168 0
    dict set regs 0x5030000c 0
    for {set sm 0} {$sm < 4} {incr sm} {
        set base [expr {0x503000c8 + 24*$sm}]
        foreach offset {0 4 8 20} value {65536 126976 786432 335544320} {
            dict set regs [format 0x%x [expr {$base+$offset}]] $value
        }
    }
}
reset_pio
proc rp2350.cm0 {operation address width value} {
    global regs writes reads profile failure
    set address [format 0x%x $address]
    if {$operation eq "write_memory"} {
        lappend writes [list $address $value]
        if {$failure && [llength $writes] == 2} {error "Injected failure"}
        dict set regs $address [lindex $value 0]
        if {$address eq "0x40023000"} {reset_pio}
        return
    }
    if {$operation ne "read_memory"} {error "Unexpected hardware operation"}
    lappend reads $address
    if {$address eq "0x20010000"} {return $profile}
    if {$value != 1} {error "Unexpected block read"}
    if {[dict exists $regs $address]} {return [list [dict get $regs $address]]}
    return 0
}
proc sleep {milliseconds} {global regs; dict set regs 0x5030000c 0x80808080}
proc echo {message} {puts $message}
proc shutdown {} {}
"""
        header = [capture.MAGIC, 1, 360_000_000, capture.WORDS-28, 0, 320, 200, 8, 0, 0, 0, 0]
        stub += f"set profile {{{' '.join(map(str, header))}}}\nset failure {int(failure)}\n"
        for address, value in overrides:
            stub += f"dict set regs {address:#x} {value}\n"
        stub += "set result [catch {\n" + script + "\n} reason]\n"
        stub += 'puts "RESULT $result $reason"\nforeach write $writes {puts "WRITE $write"}\n'
        stub += 'foreach read $reads {puts "READ $read"}\n'
        return subprocess.run(["tclsh"], input=stub, text=True, capture_output=True, check=True).stdout

    def test_preflight_guards_peripheral_inputs_and_inversion(self):
        for invalid in ((0x50300000, 1), (0x40038074, 0), (0x400280ec, 0)):
            with self.subTest(invalid=invalid):
                output = self.run_tcl([invalid])
                self.assertIn("RESULT 1", output)
                self.assertNotIn("WRITE ", output)

    def test_script_restores_after_configuration_failure(self):
        output = self.run_tcl(failure=True)
        self.assertIn("RESULT 1 Injected failure", output)
        self.assertIn("PIO1_RESTORED", output)
        self.assertIn("WRITE 0x40022000 0x1000", output)
        self.assertIn("WRITE 0x40023000 0x1000", output)

    def test_script_only_writes_pio1_and_reads_each_fifo_eight_times(self):
        output = self.run_tcl()
        self.assertIn("RESULT 0", output)
        self.assertIn("PIO1_RESTORED", output)
        reads = []
        for line in output.splitlines():
            if line.startswith("WRITE "):
                _, address, *values = line.split()
                address = int(address, 16)
                if address in (0x40022000, 0x40023000):
                    self.assertEqual(values, ["0x1000"])
                else:
                    self.assertTrue(0x50300000 <= address < 0x50301000, line)
            elif line.startswith("READ "):
                address = int(line.split()[1], 16)
                if 0x50300020 <= address < 0x50300030:
                    reads.append(address)
        self.assertEqual(reads, [0x50300020 + sm*4 for sm in range(4) for _ in range(8)])


class InteriorCycleTests(unittest.TestCase):
    CLOCK = 360_000_000

    def samples(self, offset=0):
        cycles = [(None, 24, 104, 152), (240, 272, 416, 464),
                  (560, 592, 704, 752), (848, 880, 1100, 1140)]
        result = []
        for tick in range(0, 128*8, 8):
            state = 0x30
            for start, rise, fall, end in cycles:
                if (start is None or tick >= start+offset) and tick < end+offset:
                    state = 0x22
                    # Multiplexed address bits deliberately disagree with
                    # MEMW during the initial address phase of each cycle.
                    if start is not None and start+offset+16 <= tick < start+offset+56:
                        state = 0x10 | (4 if tick % 16 else 0)
                    if rise+offset <= tick < fall+offset:
                        state |= 64
                    break
            result.append(state)
        return result

    def test_only_complete_observed_starts_have_strobe_metrics(self):
        cycles = capture.interior_cycles(self.samples(), self.CLOCK)
        self.assertEqual(len(cycles), 2)
        self.assertEqual([c["edge_clock_bounds"]["memw_start"] for c in cycles],
                         [(232, 240), (552, 560)])
        # Initial triggered write has no sampled rising edge. Final observed
        # rising edge has no release inside the window. Neither is complete.
        self.assertNotIn("strobe_width", capture.analyze_samples(self.samples(), self.CLOCK)["intervals"])
        expected = [{"strobe_to_wait": 32, "wait_width": 144, "wait_to_strobe_release": 48,
                     "strobe_width": 224, "gap_to_next_memw": 96},
                    {"strobe_to_wait": 32, "wait_width": 112, "wait_to_strobe_release": 48,
                     "strobe_width": 192, "gap_to_next_memw": 96}]
        for cycle, durations in zip(cycles, expected):
            for name, clocks in durations.items():
                interval = cycle["intervals"][name]
                self.assertAlmostEqual(interval["mid_ns"], clocks*1e9/self.CLOCK)
                self.assertAlmostEqual(interval["max_ns"]-interval["min_ns"], 16e9/self.CLOCK)
            self.assertFalse(cycle["other_cycle_in_gap"])

    def test_interval_bounds_include_edges_at_every_sample_phase(self):
        for phase in range(8):
            with self.subTest(phase=phase):
                cycles = capture.interior_cycles(self.samples(phase), self.CLOCK)
                self.assertEqual(len(cycles), 2)
                for cycle, known in zip(cycles, ((240, 272, 416, 464, 560),
                                                (560, 592, 704, 752, 848))):
                    for name, edge in zip(("memw_start", "wait_rise", "wait_fall", "memw_release",
                                           "next_memw_start"), known):
                        lo, hi = cycle["edge_clock_bounds"][name]
                        self.assertLessEqual(lo, edge+phase)
                        self.assertGreaterEqual(hi, edge+phase)

    def test_complete_cycle_does_not_require_a_following_start(self):
        samples = self.samples()
        samples[480//8:] = [0x30] * (128-480//8)
        cycles = capture.interior_cycles(samples, self.CLOCK)
        self.assertEqual(len(cycles), 1)
        self.assertNotIn("next_memw_start", cycles[0]["edge_clock_bounds"])
        self.assertNotIn("gap_to_next_memw", cycles[0]["intervals"])
        self.assertIsNone(cycles[0]["other_cycle_in_gap"])

    def test_hidden_start_or_release_rejects_only_affected_cycle(self):
        for hidden_time in (232, 456):
            with self.subTest(hidden_time=hidden_time):
                samples = self.samples()
                samples[hidden_time//8] &= ~32
                cycles = capture.interior_cycles(samples, self.CLOCK)
                self.assertEqual(len(cycles), 1)
                self.assertEqual(cycles[0]["edge_clock_bounds"]["memw_start"], (552, 560))

    def test_already_asserted_wait_multiple_pulses_and_ambiguous_start_rejected(self):
        already_high = self.samples()
        for i in range(224//8, 416//8):
            already_high[i] |= 64
        multiple = self.samples()
        multiple[320//8] &= ~64
        concurrent_start = self.samples()
        for i in range(240//8, 272//8):
            concurrent_start[i] |= 64
        for samples in (already_high, multiple, concurrent_start):
            cycles = capture.interior_cycles(samples, self.CLOCK)
            self.assertEqual(len(cycles), 1)
            self.assertEqual(cycles[0]["edge_clock_bounds"]["memw_start"], (552, 560))

    def test_other_io_in_gap_is_flagged_and_during_strobe_is_rejected(self):
        samples = self.samples()
        samples[480//8] |= 4
        cycles = capture.interior_cycles(samples, self.CLOCK)
        self.assertTrue(cycles[0]["other_cycle_in_gap"])
        self.assertFalse(cycles[1]["other_cycle_in_gap"])
        samples[424//8] |= 4
        cycles = capture.interior_cycles(samples, self.CLOCK)
        self.assertEqual(len(cycles), 1)
        self.assertEqual(cycles[0]["edge_clock_bounds"]["memw_start"], (552, 560))

    def test_parser_retains_interior_cycles_even_if_initial_wait_is_censored(self):
        samples = self.samples()
        samples[:24//8] = [value | 64 for value in samples[:24//8]]
        words = [sum(samples[i+j] << (21-7*j) for j in range(4)) for i in range(0, 128, 4)]
        before = [capture.MAGIC, 1, self.CLOCK, capture.WORDS-28, 0, 320, 200, 8, 0, 0, 0, 0]
        def record(after):
            return "BUS " + " ".join(map(str, before+after+words)) + "\nPIO1_RESTORED\n"
        result = capture.parse_capture(record(before))[0]
        self.assertFalse(result["valid"])
        self.assertEqual(len(result["interior_cycles"]), 2)
        after = before.copy()
        after[7] = 4
        self.assertEqual(capture.parse_capture(record(after))[0]["interior_cycles"], [])


if __name__ == "__main__":
    unittest.main()
