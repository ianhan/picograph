#!/usr/bin/env python3
"""Check the timing estimate against documented examples and dependencies."""
import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("isa_timing", ROOT / "tools/isa_sim/timing.py")
timing = importlib.util.module_from_spec(spec)
spec.loader.exec_module(timing)

try:
    import capstone
except ImportError:
    capstone = None


@unittest.skipUnless(capstone, "Capstone required; use .venv-isa-sim/bin/python")
class TimingTests(unittest.TestCase):
    def assemble(self, source, address=0x1000):
        toolchain = Path.home() / ".pico-sdk/toolchain/14_2_Rel1/bin"
        with tempfile.TemporaryDirectory(prefix="isa-timing-test-") as tmp:
            obj, binary = Path(tmp) / "test.o", Path(tmp) / "test.bin"
            subprocess.run([str(toolchain / "arm-none-eabi-as"), "-mthumb", "-mcpu=cortex-m33", "-o", str(obj)],
                           input=".syntax unified\n.thumb\n.text\n" + source + "\n", text=True, check=True, capture_output=True)
            subprocess.run([str(toolchain / "arm-none-eabi-objcopy"), "-O", "binary", str(obj), str(binary)],
                           check=True, capture_output=True)
            code = binary.read_bytes()
        decoder = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_THUMB | capstone.CS_MODE_MCLASS)
        decoder.detail = True
        return list(decoder.disasm(code, address))

    def cost_sequence(self, source, registers=None, memory=None):
        model = timing.TimingModel()
        instructions = self.assemble(source)
        costs = [model.cost(i, registers or {}, i.address + i.size, (memory or {}).get(n, []))
                 for n, i in enumerate(instructions)]
        self.assertEqual(sum(costs), sum(model.totals.values()))
        return costs

    def test_load_use_and_store_data_forwarding(self):
        self.assertEqual(self.cost_sequence("ldr r0, [r1]\nadds r2, r0, r3"), [1, 2])
        self.assertEqual(self.cost_sequence("ldr r0, [r1]\nstr r0, [r2]"), [1, 1])
        self.assertEqual(self.cost_sequence("ldr r0, [r1]\nstr r2, [r0]"), [1, 2])
        self.assertEqual(self.cost_sequence("ldr r0, [r1]\nmovs r2, #0\nadds r2, r0, r3"), [1, 1, 1])

    def test_multiple_load_delays_only_last_register(self):
        self.assertEqual(self.cost_sequence("ldmia r0!, {r1-r3}\nadds r4, r1, r5"), [3, 1])
        self.assertEqual(self.cost_sequence("ldmia r0!, {r1-r3}\nadds r4, r3, r5"), [3, 2])
        self.assertEqual(self.cost_sequence("push {r4-r7,lr}"), [5])

    def test_divide_operand_dependent_cost_and_aliases(self):
        insn = self.assemble("udiv r0, r11, r12")[0]
        for dividend, divisor, expected in ((1, 2, 2), (0, 7, 2), (16, 1, 5),
                                           (0xffffffff, 1, 11), (0xffffffff, 0xffffffff, 4)):
            model = timing.TimingModel()
            self.assertEqual(model.cost(insn, {"fp": dividend, "ip": divisor}, 0x1004, []), expected)
        with self.assertRaises(ValueError):
            timing.TimingModel().cost(insn, {"fp": 1, "ip": 0}, 0x1004, [])
        self.assertEqual(self.cost_sequence("udiv r0, r1, r2\nmov r3, r0", {"r1": 16, "r2": 1}), [5, 2])

    def test_multiply_and_accumulator_forwarding(self):
        self.assertEqual(self.cost_sequence("mul r0, r1, r2\nmov r3, r0"), [1, 2])
        self.assertEqual(self.cost_sequence("mla r0, r1, r2, r3\nmla r3, r1, r2, r0"), [1, 1])

    def test_gpio_transfer_dependencies_override_capstone_metadata(self):
        self.assertEqual(self.cost_sequence("mrc p0, #0, r0, c0, c8\nlsrs r1, r0, #28"), [1, 2])
        self.assertEqual(self.cost_sequence("ldr r1, [r2]\nmcrr p0, #4, r0, r1, c0"), [1, 2])
        self.assertEqual(self.cost_sequence("mcrr p0, #4, r0, r1, c0"), [1])

    def test_zero_cycle_branch_does_not_hide_load_dependency(self):
        code = self.assemble("ldr r0, [r1]\nbne 1f\nmov r2, r0\n1: mov r3, r4")
        model = timing.TimingModel()
        self.assertEqual(model.cost(code[0], {}, code[1].address, []), 1)
        self.assertEqual(model.cost(code[1], {}, code[2].address, []), 0)
        self.assertEqual(model.cost(code[2], {}, code[3].address, []), 2)

    def test_failed_it_slot_has_time_but_no_load_or_flag_effect(self):
        code = self.assemble("ldr r0, [r1]\nldr r2, [r0]\nadds r3, r0, r4")
        model = timing.TimingModel()
        self.assertEqual(model.cost(code[0], {}, code[1].address, []), 1)
        self.assertEqual(model.skipped(code[1]), 1)
        self.assertEqual(model.cost(code[2], {}, code[2].address + code[2].size, []), 1)
        self.assertEqual(model.totals["failed_it_slot"], 1)
        self.assertEqual(model.totals["load"], 1)

    def test_complex_alu_flag_penalty_and_simple_shift(self):
        self.assertEqual(self.cost_sequence("and r0, r1, r2, lsl #4\nmov r3, r0"), [1, 2])
        self.assertEqual(self.cost_sequence("and r0, r1, r2, lsl #4\nmov r3, r4"), [1, 1])
        self.assertEqual(self.cost_sequence("ands r0, r1, r2, lsl #4\nmov r3, r4"), [2, 1])
        self.assertEqual(self.cost_sequence("lsls r0, r1, #7\nmov r3, r0"), [1, 1])

    def test_documented_delay_loop_alignment(self):
        for address, expected in ((0x10000002, 299), (0x10000000, 300)):
            code = self.assemble("movs r5, #100\nloop: subs r5, r5, #1\nbne loop", address)
            model = timing.TimingModel(target_width=lambda pc: 2)
            model.cost(code[0], {}, code[1].address, [])
            for remaining in range(99, -1, -1):
                model.cost(code[1], {}, code[2].address, [])
                model.cost(code[2], {}, code[1].address if remaining else code[2].address + code[2].size, [])
            self.assertEqual(model.cycles, expected)

    def test_branch_outcome_and_conservative_target_width(self):
        branch = self.assemble("bne 1f\nmov r0, r0\n1: mov r0, r0")[0]
        self.assertEqual(timing.TimingModel().cost(branch, {}, branch.address + branch.size, []), 1)
        self.assertEqual(timing.TimingModel().cost(branch, {}, 0x2000, []), 2)
        self.assertEqual(timing.TimingModel().cost(branch, {}, 0x2002, []), 3)
        self.assertEqual(timing.TimingModel(target_width=lambda pc: 2).cost(branch, {}, 0x2002, []), 2)

    def test_memory_cost_bounds_and_explicit_assumptions(self):
        insn = self.assemble("ldr r0, [r1]")[0]
        for address, write, expected in ((0x50200004, False, 2), (0x20001000, False, 1),
                                         (0xd0000004, False, 1), (0x400b0028, False, 3),
                                         (0x40028004, True, 4)):
            model = timing.TimingModel()
            self.assertEqual(model.cost(insn, {}, 0x1002, [{"address": address, "size": 4, "write": write}]), expected)
            self.assertFalse(model.assumptions["cycle_accurate"])
        access = [{"address": 0x20001000, "size": 4, "write": False}]
        self.assertEqual(timing.TimingModel(sram_extra=3).cost(insn, {}, 0x1002, access), 4)
        self.assertEqual(timing.TimingModel(pio_extra=0).cost(insn, {}, 0x1002, [{"address": 0x50200004, "size": 4, "write": False}]), 1)
        for kwargs in ({"sram_extra": -1}, {"pio_extra": .5}):
            with self.assertRaises(ValueError):
                timing.TimingModel(**kwargs)


if __name__ == "__main__":
    unittest.main()
