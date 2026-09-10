#!/usr/bin/env python3
"""Exercise freshly assembled production PIO and documented FIFO edge cases."""

import importlib.util
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("isa_pio", ROOT / "tools/isa_sim/pio.py")
MODULE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MODULE)
Pio = MODULE.Pio


class PioTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        assembler = os.environ.get("PIOASM") or shutil.which("pioasm")
        if not assembler:
            assembler = str(Path.home() / ".pico-sdk/tools/2.2.0/pioasm/pioasm")
        with tempfile.TemporaryDirectory(prefix="isa-pio-test-") as directory:
            header = Path(directory) / "isa.h"
            subprocess.run([assembler, "-v", "1", "-o", "c-sdk",
                            str(ROOT / "pio/isa_iomem_picomem2.pio"), str(header)], check=True)
            text = header.read_text()
        array = re.search(r"isa_bus_program_instructions\[\] = \{(.*?)\};", text, re.S).group(1)
        cls.instructions = [int(word, 16) for word in re.findall(r"0x([0-9a-fA-F]{4})", array)]
        cls.wrap = int(re.search(r"#define isa_bus_wrap (\d+)", text).group(1))

    def advance_until(self, sm, predicate, pin_read=lambda: 0, limit=200):
        for _ in range(limit):
            if predicate():
                return
            sm.tick(pin_read)
        self.fail(f"PIO did not finish: pc={sm.pc}, stall={sm.stalled}")

    def start_cycle(self, command, address=0xA1234, data=None):
        sm = Pio(self.instructions, wrap=self.wrap, trace=True)
        sm.tx.extend([5, 0xDEADBEEF, command])
        if data is not None:
            sm.tx.append(data)

        def pins():
            if sm.side == 3:
                return ((address >> 12) & 255) << 4
            if sm.side == 1:
                return ((address & 0xFFF) ^ 0xF00) << 4
            return 0

        self.advance_until(sm, lambda: bool(sm.rx), pins)
        self.assertEqual(sm.rx.popleft(), address ^ 0xF00)
        self.assertEqual(sm.side, 2)
        self.assertEqual(sm.in_count, 0)
        self.assertEqual(sm.isr, 0)
        return sm

    def test_write_address_mux_and_restart(self):
        sm = self.start_cycle(0)
        self.advance_until(sm, lambda: sm.pc == 0)
        self.assertEqual(sm.output_enable, 0)
        sm.tick(lambda: 0)
        self.assertEqual(sm.side, 3)  # side-set also applies to a stalled OUT.
        self.assertEqual(sm.stalled, "tx_empty")
        self.assertEqual(len([e for e in sm.events if e["kind"] == "rx_push"]), 1)

    def test_memory_and_io_read_data_and_injected_wait(self):
        for pin in (12, 14):
            with self.subTest(pin=pin):
                command = 0x3800 | pin  # WAIT 0 GPIO pin SIDE 2
                sm = self.start_cycle(command, data=0xA5)
                self.advance_until(sm, lambda: sm.exec_stalled, lambda: 1 << pin)
                self.assertEqual(sm.pc, 12)
                self.assertEqual(sm.output_enable, 0xFF)
                self.assertEqual(sm.output_data, 0xA5)
                self.assertEqual(sm.out_count, 8)
                self.assertEqual(sm.side, 2)
                for _ in range(5):
                    self.assertFalse(sm.tick(lambda: 1 << pin))
                    self.assertEqual(sm.pc, 12)
                self.assertTrue(sm.tick(lambda: 0))
                self.assertEqual(sm.pc, 12)  # injected WAIT does not advance PC.
                self.assertTrue(sm.tick(lambda: 0))
                self.assertEqual(sm.rx.popleft(), 0)
                self.assertEqual(sm.side, 3)
                self.assertEqual(sm.output_enable, 0xFF)
                self.assertTrue(sm.tick(lambda: 0))  # discard remaining 24 bits
                self.assertTrue(sm.tick(lambda: 0))  # input direction restored
                self.assertEqual(sm.output_enable, 0)
                self.assertEqual(sm.pc, 0)

    def test_autopull_empty_osr_costs_one_clock(self):
        sm = Pio([0x6020])  # OUT X,32
        sm.tx.extend([0x12345678, 0x89ABCDEF])
        self.assertFalse(sm.tick(lambda: 0))
        self.assertEqual(sm.x, 0)
        self.assertEqual(sm.osr, 0x12345678)
        self.assertTrue(sm.tick(lambda: 0))
        self.assertEqual(sm.x, 0x12345678)
        self.assertEqual(sm.osr, 0x89ABCDEF)  # refill during the draining OUT
        self.assertTrue(sm.tick(lambda: 0))
        self.assertEqual(sm.x, 0x89ABCDEF)
        self.assertFalse(sm.tick(lambda: 0))
        self.assertEqual(sm.total_cycles, 4)

    def test_autopull_on_non_out_and_delay_cycles(self):
        sm = Pio([0xE221, 0x6020])  # SET X,1 [2]; OUT X,32
        self.assertTrue(sm.tick(lambda: 0))
        sm.tx.append(0x76543210)
        self.assertFalse(sm.tick(lambda: 0))
        self.assertEqual(sm.osr, 0x76543210)
        self.assertFalse(sm.tick(lambda: 0))
        self.assertTrue(sm.tick(lambda: 0))
        self.assertEqual(sm.x, 0x76543210)

    def test_autopush_full_fifo_preserves_original_input(self):
        sm = Pio([0x4014])  # IN PINS,20
        sm.rx.extend([1, 2, 3, 4])
        self.assertFalse(sm.tick(lambda: 0x12345 << 4))
        self.assertEqual(sm.isr, 0x12345)
        self.assertFalse(sm.tick(lambda: 0xABCDE << 4))
        self.assertEqual(sm.isr, 0x12345)
        sm.rx.popleft()
        self.assertTrue(sm.tick(lambda: 0))
        self.assertEqual(list(sm.rx), [2, 3, 4, 0x12345])
        self.assertEqual(sm.in_count, 0)

    def test_mux_delay_decrements_even_when_zero(self):
        sm = Pio([0x0080, 0xE000])  # JMP Y--,0; SET PINS,0
        sm.y = 5
        for _ in range(5):
            self.assertTrue(sm.tick(lambda: 0))
            self.assertEqual(sm.pc, 0)
        self.assertTrue(sm.tick(lambda: 0))
        self.assertEqual(sm.pc, 1)
        self.assertEqual(sm.y, 0xFFFFFFFF)

    def test_set_pins_does_not_drive_unconfigured_pin(self):
        sm = Pio([0xE01F])
        sm.output_data = 0xA5
        sm.output_enable = 0xFF
        sm.tick(lambda: 0)
        self.assertEqual(sm.output_data, 0xA5)
        self.assertEqual(sm.output_enable, 0xFF)

    def test_mov_exec_ignores_own_delay_and_executee_has_delay(self):
        sm = Pio([0xA381, 0xE000])  # MOV EXEC,X [3]; SET PINS,0
        sm.x = 0x210C  # WAIT 0 GPIO12 [1]
        sm.tick(lambda: 0)
        self.assertEqual(sm.pc, 1)
        self.assertTrue(sm.tick(lambda: 0))  # executee immediately next clock
        self.assertFalse(sm.tick(lambda: 0))  # executee's own delay
        self.assertTrue(sm.tick(lambda: 0))


if __name__ == "__main__":
    unittest.main()
