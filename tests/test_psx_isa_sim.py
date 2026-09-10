"""Regression for word-I/O byte loss before the PSX command ring.

Run with the ISA simulator venv after building the instrumented PSX firmware:
  PSX_ISA_ELF=build/psx-isa-fix/PICOMEM2/picograph.elf \
    /opt/pico/ship/.venv-isa-sim/bin/python -B tests/test_psx_isa_sim.py
Set PSX_ISA_BASELINE_ELF to the old firmware to reproduce its byte loss too.
"""
import json
import os
from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from tools.isa_sim.psx import PsxSimulation, upload_words
from tools.isa_sim.simulation import HostTiming


class PsxIsaTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.elf = Path(os.environ.get("PSX_ISA_ELF", ROOT / "build/psx-isa-fix/PICOMEM2/picograph.elf"))
        if not cls.elf.is_file():
            raise RuntimeError("Build the PICOMEM2 PSX firmware and set PSX_ISA_ELF")
        cls.reports = []
        for minimum, idle, delay in ((180, 45, 0), (180, 45, 128),
                                     (180, 45, 256), (180, 45, 512),
                                     (90, 32, 256)):
            simulation = PsxSimulation(cls.elf, upload_words(16), xip_read_delay=delay,
                                       host_timing=HostTiming(minimum_strobe=minimum,
                                                              idle_clocks=idle))
            cls.reports.append(simulation.run())
        cls.alias_reports = []
        for base in range(0x340, 0x10000, 0x400):
            if base == 0x1340:
                continue
            cls.alias_reports.append(PsxSimulation(cls.elf, upload_words(1),
                                                   io_base=base).run())
        output = os.environ.get("PSX_ISA_REPORT")
        if output:
            Path(output).write_text(json.dumps(cls.reports + cls.alias_reports, indent=2) + "\n")

    def test_every_byte_and_published_word_survives_flash_stalls(self):
        for report in self.reports:
            with self.subTest(timing=report["host_timing"], delay=report["xip_read_delay"]):
                self.assertTrue(report["bytes_match"], "Dropped, duplicated, or corrupted ISA byte")
                self.assertTrue(report["words_match"], "GP0/GP1 stream differs from the host writes")
                if report["cmd_dropped"] is not None:
                    self.assertEqual(report["cmd_dropped"], 0)

    def test_wait_is_asserted_before_any_flash_descriptor_read(self):
        for report in self.reports:
            with self.subTest(timing=report["host_timing"], delay=report["xip_read_delay"]):
                self.assertEqual(report["xip_reads_before_wait"], [])
                self.assertTrue(all(byte["wait"] for byte in report["received"]))

    def test_all_63_other_ten_bit_aliases_reach_bridge_but_never_queue_commands(self):
        for report in self.alias_reports:
            with self.subTest(base=hex(report["io_base"])):
                self.assertTrue(report["bytes_match"], "Upper port bits lost or inverted")
                self.assertEqual(report["queued_words"], [])
                if report["cmd_dropped"] is not None:
                    self.assertEqual(report["cmd_dropped"], 0)

    def test_old_firmware_loses_bytes_without_queue_drops(self):
        baseline = os.environ.get("PSX_ISA_BASELINE_ELF")
        if not baseline:
            self.skipTest("Set PSX_ISA_BASELINE_ELF to replay the pre-fix firmware")
        clean = PsxSimulation(baseline, upload_words(16), legacy_alias_decode=True).run()
        stalled = PsxSimulation(baseline, upload_words(16), xip_read_delay=256, legacy_alias_decode=True).run()
        self.assertTrue(clean["bytes_match"])
        self.assertTrue(clean["words_match"])
        self.assertFalse(stalled["bytes_match"])
        self.assertFalse(stalled["words_match"])
        self.assertEqual(stalled["cmd_dropped"], 0)
        self.assertTrue(stalled["xip_reads_before_wait"])
        print(f"Old firmware with injected flash stall: {stalled['received_bytes']}/"
              f"{stalled['expected_bytes']} bytes, zero command-ring drops")


if __name__ == "__main__":
    unittest.main()
