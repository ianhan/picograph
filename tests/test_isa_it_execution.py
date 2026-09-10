#!/usr/bin/env python3
"""Exercise production IT-block handling against real Cortex-M33 Unicorn.

No firmware, SWD, PIO or board is needed: only the code-execution/timing adapter
is retained. Memory hooks still use Simulation.memory and instruction stepping
uses Simulation.step/execute_it unchanged.
"""
from collections import Counter
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import unicorn as u
import unicorn.arm_const as arm
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_MCLASS
from isa_sim.simulation import Simulation
from isa_sim.timing import TimingModel

CODE = 0x10001000
DATA = 0x20000100


class TinySimulation(Simulation):
    def __init__(self, code, zero=False):
        self.uc = u.Uc(u.UC_ARCH_ARM, u.UC_MODE_THUMB | u.UC_MODE_MCLASS)
        self.uc.ctl_set_cpu_model(arm.UC_CPU_ARM_CORTEX_M33)
        self.uc.mem_map(CODE, 0x1000)
        self.uc.mem_map(0x20000000, 0x1000)
        self.uc.mem_write(CODE, code)
        self.uc.mem_write(DATA, bytes.fromhex("78563412"))
        self.uc.reg_write(arm.UC_ARM_REG_PC, CODE | 1)
        self.uc.reg_write(arm.UC_ARM_REG_R1, DATA)
        self.uc.reg_write(arm.UC_ARM_REG_APSR_NZCV, (int(zero) << 30) | (1 << 29))
        self.decoder = Cs(CS_ARCH_ARM, CS_MODE_THUMB | CS_MODE_MCLASS)
        self.decoder.detail = True
        self.decoded = {}
        self.timing = TimingModel(target_width=lambda pc: self.decode(pc).size)
        self.cycle = self.instructions = 0
        self.active = None
        self.events = []
        self.accesses = []
        self.all_accesses = []
        self.pcs = Counter()
        self.pending_callbacks = []
        self.regions = {}
        self.vram = 0x20000800
        self.vram_size = 0x100
        self.dirty_tracker = None
        self.uc.hook_add(u.UC_HOOK_MEM_READ | u.UC_HOOK_MEM_WRITE, self.memory)

    def advance(self, cycles):
        self.cycle += cycles

    def memory(self, uc, access, address, size, value, data):
        self.all_accesses.append({"cycle": self.cycle, "address": address,
                                  "size": size, "write": access == u.UC_MEM_WRITE})
        return super().memory(uc, access, address, size, value, data)


class ItExecutionTests(unittest.TestCase):
    @staticmethod
    def assemble(source):
        toolchain = Path.home() / ".pico-sdk/toolchain/14_2_Rel1/bin"
        with tempfile.TemporaryDirectory(prefix="isa-it-test-") as tmp:
            obj, binary = Path(tmp) / "test.o", Path(tmp) / "test.bin"
            subprocess.run([str(toolchain / "arm-none-eabi-as"), "-mthumb", "-mcpu=cortex-m33", "-o", str(obj)],
                           input=".syntax unified\n.thumb\n.text\n" + source + "\n", text=True, check=True, capture_output=True)
            subprocess.run([str(toolchain / "arm-none-eabi-objcopy"), "-O", "binary", str(obj), str(binary)],
                           check=True, capture_output=True)
            return binary.read_bytes()

    def test_single_true_and_false_alu_slot(self):
        code = self.assemble("it eq\naddeq r0, r0, #1\nnop")
        for zero in (False, True):
            with self.subTest(zero=zero):
                sim = TinySimulation(code, zero)
                before = sim.uc.reg_read(arm.UC_ARM_REG_APSR_NZCV)
                sim.step()
                self.assertEqual(sim.uc.reg_read(arm.UC_ARM_REG_R0), int(zero))
                self.assertEqual(sim.uc.reg_read(arm.UC_ARM_REG_PC), CODE + 4)
                self.assertEqual(sim.uc.reg_read(arm.UC_ARM_REG_APSR_NZCV), before)
                self.assertEqual(sim.instructions, 2)
                self.assertEqual(sim.timing.instructions, 2)
                self.assertEqual(sim.cycle, 2)  # Conservative IT issue=1 plus slot=1.
                self.assertEqual(sim.timing.totals["failed_it_slot"], int(not zero))

    def test_ite_counts_both_slots_including_unexecuted(self):
        code = self.assemble("ite eq\naddeq r0, r0, #1\naddne r0, r0, #2\nnop")
        for zero in (False, True):
            sim = TinySimulation(code, zero)
            sim.step()
            self.assertEqual(sim.uc.reg_read(arm.UC_ARM_REG_R0), 1 if zero else 2)
            self.assertEqual(sim.uc.reg_read(arm.UC_ARM_REG_PC), CODE + 6)
            self.assertEqual(sim.instructions, 3)
            self.assertEqual(sim.timing.instructions, 3)
            self.assertEqual(sim.cycle, 3)
            self.assertEqual(sim.timing.totals["failed_it_slot"], 1)
            self.assertEqual(sum(sim.pcs.values()), 3)

    def test_load_effect_and_following_dependency(self):
        code = self.assemble("it eq\nldreq r0, [r1]\nadds r2, r0, #1")
        for zero in (False, True):
            sim = TinySimulation(code, zero)
            sim.step()
            self.assertEqual(sim.uc.reg_read(arm.UC_ARM_REG_R0), 0x12345678 if zero else 0)
            self.assertEqual(len(sim.all_accesses), int(zero))
            if zero:
                self.assertEqual(sim.all_accesses[0], {"cycle": 1, "address": DATA, "size": 4, "write": False})
            sim.step()
            self.assertEqual(sim.uc.reg_read(arm.UC_ARM_REG_R2), 0x12345679 if zero else 1)
            self.assertEqual(sim.cycle, 4 if zero else 3)

    def test_store_only_occurs_in_passing_slot(self):
        code = self.assemble("ite eq\nstreq r0, [r1]\nstrne r2, [r1]\nnop")
        for zero in (False, True):
            sim = TinySimulation(code, zero)
            sim.uc.reg_write(arm.UC_ARM_REG_R0, 0x11223344)
            sim.uc.reg_write(arm.UC_ARM_REG_R2, 0x55667788)
            sim.step()
            expected = 0x11223344 if zero else 0x55667788
            self.assertEqual(int.from_bytes(sim.uc.mem_read(DATA, 4), "little"), expected)
            self.assertEqual(len(sim.all_accesses), 1)
            self.assertTrue(sim.all_accesses[0]["write"])
            self.assertEqual(sim.all_accesses[0]["cycle"], 1 if zero else 2)
            self.assertEqual(sim.cycle, 3)

    def test_four_slots_and_mixed_width(self):
        code = self.assemble("itttt eq\naddeq.w r0, r0, #1\naddeq r0, r0, #1\naddeq.w r0, r0, #1\naddeq r0, r0, #1\nnop")
        for zero in (False, True):
            sim = TinySimulation(code, zero)
            sim.step()
            self.assertEqual(sim.uc.reg_read(arm.UC_ARM_REG_R0), 4 if zero else 0)
            self.assertEqual(sim.instructions, 5)
            self.assertEqual(sim.cycle, 5)
            self.assertEqual(sim.uc.reg_read(arm.UC_ARM_REG_PC), CODE + 14)

    def test_suppressed_implicit_flags_are_also_suppressed_in_timing_metadata(self):
        sim = TinySimulation(self.assemble("it ne\nmovne r0, #1\nbne 1f\nnop\n1: nop"), zero=False)
        before = sim.uc.reg_read(arm.UC_ARM_REG_APSR_NZCV)
        sim.step()
        self.assertEqual(sim.uc.reg_read(arm.UC_ARM_REG_APSR_NZCV), before)
        self.assertFalse(sim.timing.previous["flags"], "MOVS encoding inside IT does not set APSR")
        sim.step()
        self.assertEqual(sim.cycle, 3)  # IT + MOV + folded known taken branch.

    def test_explicit_compare_still_sets_flags(self):
        sim = TinySimulation(self.assemble("it ne\ncmpne r0, #0\nnop"), zero=False)
        sim.step()
        self.assertTrue(sim.uc.reg_read(arm.UC_ARM_REG_APSR_NZCV) & (1 << 30))
        self.assertTrue(sim.timing.previous["flags"])

    def test_explicit_32bit_s_suffix_still_sets_flags(self):
        sim = TinySimulation(self.assemble("it ne\naddsne.w r0, r0, #0\nnop"), zero=False)
        sim.step()
        self.assertTrue(sim.uc.reg_read(arm.UC_ARM_REG_APSR_NZCV) & (1 << 30))
        self.assertTrue(sim.timing.previous["flags"])

    def test_taken_final_branch_uses_actual_target_and_stops_at_block_boundary(self):
        code = self.assemble("it ne\nbne 1f\nmovs r0, #9\n1: movs r0, #7\nnop")
        for zero in (False, True):
            sim = TinySimulation(code, zero)
            sim.step()
            self.assertEqual(sim.uc.reg_read(arm.UC_ARM_REG_PC), CODE + (4 if zero else 6))
            self.assertEqual(sim.uc.reg_read(arm.UC_ARM_REG_R0), 0)
            self.assertEqual(sim.instructions, 2)
            self.assertEqual(sim.cycle, 2)
            sim.step()
            self.assertEqual(sim.uc.reg_read(arm.UC_ARM_REG_R0), 9 if zero else 7)

    def test_two_consecutive_blocks_do_not_retain_hooks_or_it_state(self):
        code = self.assemble("it ne\naddne r0, r0, #1\nit eq\naddeq r0, r0, #4\nnop")
        for zero in (False, True):
            sim = TinySimulation(code, zero)
            sim.step()
            sim.step()
            self.assertEqual(sim.uc.reg_read(arm.UC_ARM_REG_R0), 4 if zero else 1)
            self.assertEqual(sim.instructions, 4)
            self.assertEqual(sim.timing.instructions, 4)
            self.assertEqual(sim.cycle, 4)


if __name__ == "__main__":
    unittest.main()
