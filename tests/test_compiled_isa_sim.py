#!/usr/bin/env python3
"""Replay compiled firmware and production PIO; check ISA-write behavior.

Run with the simulator environment, for example:
  /opt/pico/ship/.venv-isa-sim/bin/python -B tests/test_compiled_isa_sim.py

These assertions cover architectural state and handshake ordering. They do
not certify the simulator's estimated clock counts as hardware measurements.
"""

import os
from pathlib import Path
import sys
import unittest

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

try:
    from tools.isa_sim.simulation import HostTiming, Simulation
except ModuleNotFoundError as error:
    IMPORT_ERROR = str(error)
else:
    IMPORT_ERROR = None


class CompiledIsaTests(unittest.TestCase):
    SCENARIOS = ("doom-back", "doom-front", "chain4")
    WRITES = 16

    @classmethod
    def setUpClass(cls):
        if IMPORT_ERROR:
            raise unittest.SkipTest(
                f"Simulator dependency unavailable ({IMPORT_ERROR}); run with the "
                "ISA simulator virtual environment containing unicorn, capstone, and pyelftools")
        candidate_default = ROOT / "build/doom-shared-dirty/picograph.elf"
        if not candidate_default.is_file():
            candidate_default = ROOT / "build/doom-isa-dirty1/picograph.elf"
        cls.elfs = {
            "baseline": Path(os.environ.get("ISA_SIM_BASELINE_ELF", ROOT / "build/doom-profile/picograph.elf")),
            "candidate": Path(os.environ.get("ISA_SIM_CANDIDATE_ELF", candidate_default)),
        }
        missing = [str(path) for path in cls.elfs.values() if not path.is_file()]
        if missing:
            raise unittest.SkipTest(
                "Compiled ISA comparison requires the baseline and candidate VGA ELFs; "
                f"missing: {', '.join(missing)}. Build these artifacts or set "
                "ISA_SIM_BASELINE_ELF and ISA_SIM_CANDIDATE_ELF.")
        cls.runs = {}
        for build, elf in cls.elfs.items():
            for scenario in cls.SCENARIOS:
                for plane in range(4):
                    simulation = Simulation(elf, scenario=scenario, writes=cls.WRITES, plane=plane)
                    report = simulation.run()
                    vram = bytes(simulation.uc.mem_read(simulation.vram, simulation.vram_size))
                    cls.runs[build, scenario, plane] = (simulation, report, vram)

    @staticmethod
    def expected_offset(scenario, plane, index):
        if scenario == "chain4":
            # Chain-4 selects one plane with A0/A1; groups are spaced by 16
            # bytes in this emulator's interleaved physical VRAM layout.
            return (index // 4) * 16 + index % 4
        page_offset = 0x10000 if scenario == "doom-back" else 0
        return page_offset + index * 4 + plane

    def test_full_vram_matches_the_guest_writes(self):
        for (build, scenario, plane), (simulation, report, actual) in self.runs.items():
            with self.subTest(build=build, scenario=scenario, plane=plane):
                expected = bytearray(256 * 1024)
                for index in range(self.WRITES):
                    expected[self.expected_offset(scenario, plane, index)] = (index * 73 + 1) & 255
                self.assertEqual(actual, bytes(expected), "Missing, misplaced, or extra VRAM mutation")
                self.assertEqual(report["writes"], self.WRITES)
                self.assertEqual(len(report["transactions"]), self.WRITES)
                self.assertIsNone(simulation.active)
                self.assertFalse(simulation.wait)
                self.assertEqual(simulation.pio.output_enable, 0, "Write cycle drove the ISA data bus")

    def test_every_write_obeys_the_wait_handshake(self):
        required_events = (
            "memw_assert", "wait_assert", "pio_address_ready", "pio_address_read",
            "vga_vram_active_enter", "vga_vram_active_exit", "vga_mem_write_enter",
            "vga_mem_write_exit", "wait_release", "memw_release",
        )
        for (build, scenario, plane), (_, report, _) in self.runs.items():
            for transaction in report["transactions"]:
                with self.subTest(build=build, scenario=scenario, plane=plane,
                                  transaction=transaction["index"]):
                    grouped = {}
                    for event in transaction["events"]:
                        grouped.setdefault(event["event"], []).append(event)
                    for name in required_events:
                        self.assertEqual(len(grouped.get(name, [])), 1, f"Expected one {name}")
                    times = {name: grouped[name][0]["cycle"] for name in required_events}
                    self.assertEqual(times["memw_assert"], transaction["start"])
                    self.assertEqual(times["memw_release"], transaction["end"])
                    self.assertLess(times["memw_assert"], times["wait_assert"])
                    self.assertLessEqual(times["pio_address_ready"], times["pio_address_read"])
                    self.assertLessEqual(times["wait_assert"], times["vga_mem_write_enter"])
                    self.assertLessEqual(times["pio_address_read"], times["vga_vram_active_enter"])
                    self.assertLessEqual(times["vga_vram_active_enter"], times["vga_vram_active_exit"])
                    self.assertLessEqual(times["vga_vram_active_exit"], times["vga_mem_write_enter"])
                    self.assertLess(times["vga_mem_write_enter"], times["vga_mem_write_exit"])
                    self.assertLessEqual(times["vga_mem_write_exit"], times["wait_release"])
                    self.assertLessEqual(times["wait_release"], times["memw_release"])

                    index = transaction["index"]
                    offset = self.expected_offset(scenario, plane, index)
                    self.assertEqual(transaction["vram_offset"], offset)
                    base = 0xa4000 if scenario == "doom-back" else 0xa0000
                    self.assertEqual(transaction["address"], base + index)
                    raw_address = grouped["pio_address_read"][0]["raw"]
                    self.assertEqual(raw_address ^ 0xf00, transaction["address"])
                    entered = grouped["vga_mem_write_enter"][0]
                    self.assertEqual(entered["address"], transaction["address"])
                    self.assertEqual(entered["data"], transaction["data"])

                    stores = transaction["stores"]
                    # The initial zero byte can be legitimately unchanged and
                    # elided by VGA change tracking. Other fixture values must
                    # have been stored, since initial VRAM is zero.
                    if transaction["data"] != 0:
                        self.assertEqual(len(stores), 1)
                    for address, size, value in stores:
                        self.assertEqual((address, size, value), (offset, 1, transaction["data"]))
                    for event in grouped.get("vram_store", []):
                        self.assertLessEqual(times["vga_mem_write_enter"], event["cycle"])
                        self.assertLessEqual(event["cycle"], times["vga_mem_write_exit"])
                        self.assertLess(event["cycle"], times["wait_release"])

    def test_baseline_and_candidate_have_identical_vram_and_stores(self):
        for scenario in self.SCENARIOS:
            for plane in range(4):
                with self.subTest(scenario=scenario, plane=plane):
                    _, before, before_vram = self.runs["baseline", scenario, plane]
                    _, after, after_vram = self.runs["candidate", scenario, plane]
                    self.assertEqual(before_vram, after_vram)
                    # ELF addresses and modeled execution durations may differ;
                    # the memory behavior for identical guest writes may not.
                    # Physical tracking deliberately permits storing an already
                    # equal byte; these fixtures start at zero and never revisit
                    # an address, so only zero stores can differ without effect.
                    allow_zero_stores = after.get("physical_dirty_tracker") is not None
                    def effects(report):
                        return [(item["address"], item["data"], item["vram_offset"],
                                 [store for store in item["stores"]
                                  if not allow_zero_stores or store[2] != 0])
                                for item in report["transactions"]]
                    self.assertEqual(effects(before), effects(after))

    def test_actual_stores_publish_block_and_pending_before_wait_release(self):
        tracked = 0
        for (build, scenario, plane), (simulation, report, _) in self.runs.items():
            tracker = simulation.dirty_tracker
            if tracker is None:
                continue
            tracked += 1
            with self.subTest(build=build, scenario=scenario, plane=plane):
                self.assertEqual(report["physical_dirty_tracker"], tracker)
                for transaction in report["transactions"]:
                    self.assertTrue(transaction["dirty_publication_verified"])
                    events = transaction["events"]
                    release = next(index for index, event in enumerate(events)
                                   if event["event"] == "wait_release")
                    for index, event in enumerate(events):
                        if event["event"] != "vram_store":
                            continue
                        block = event["address"] // tracker["block_bytes"]
                        flag_stores = [i for i, item in enumerate(events)
                                       if item["event"] == "dirty_block_store" and
                                       item["producer"] == 1 and item["block"] == block and
                                       item["value"] == 1 and index < i < release]
                        self.assertTrue(flag_stores, "VRAM store lacks subsequent physical-page publication")
                        self.assertTrue(any(item["event"] == "dirty_pending_store" and
                                            item["producer"] == 1 and item["value"] == 1 and
                                            flag_stores[0] < i < release
                                            for i, item in enumerate(events)),
                                        "Page publication lacks subsequent producer pending hint")
        if not tracked:
            self.skipTest("Selected ELFs predate PhysicalVramDirty; build doom-shared-dirty or set ISA_SIM_CANDIDATE_ELF")

    def test_missing_compiled_publication_is_rejected_even_if_flag_was_set(self):
        matching = [(simulation, report) for (build, scenario, plane), (simulation, report, _) in self.runs.items()
                    if simulation.dirty_tracker is not None and scenario == "doom-back" and plane == 0]
        if not matching:
            self.skipTest("Selected ELFs predate PhysicalVramDirty; publication fault injection requires the new build")
        original, report = matching[0]
        for event_name in ("dirty_block_store", "dirty_pending_store"):
            with self.subTest(removed=event_name):
                event = next(item for item in report["transactions"][0]["events"]
                             if item["event"] == event_name and item["producer"] == 1)
                simulation = Simulation(original.firmware.path, "doom-back", writes=1, plane=0)
                pc = event["pc"]
                instruction = simulation.decode(pc)
                self.assertTrue(instruction.mnemonic.startswith("st"))
                # Replace one executed publication instruction in emulated RAM,
                # preserving its width/IT slot. The ELF on disk is untouched.
                nop = b"\xaf\xf3\x00\x80" if instruction.size == 4 else b"\x00\xbf"
                simulation.uc.mem_write(pc, nop)
                simulation.decoded.pop(pc, None)
                bank = simulation.dirty_tracker["banks"][1]
                block = report["transactions"][0]["vram_offset"] // simulation.dirty_tracker["block_bytes"]
                simulation.uc.mem_write(bank["flags_address"] + block, b"\x01")
                simulation.uc.mem_write(bank["pending_address"], b"\x01")
                with self.assertRaisesRegex(RuntimeError, "Dirty publication missing or out of order before wait release"):
                    simulation.run()
                self.assertEqual(simulation.completed, 0)
                self.assertTrue(simulation.wait, "Publication failure was caught after releasing the ISA host")

    def test_premature_host_release_is_rejected(self):
        for build, elf in self.elfs.items():
            for scenario in self.SCENARIOS:
                with self.subTest(build=build, scenario=scenario):
                    simulation = Simulation(
                        elf, scenario=scenario, writes=1,
                        host_timing=HostTiming(ready_period=1, minimum_strobe=1),
                    )
                    with self.assertRaisesRegex(RuntimeError, "ISA cycle released before correct byte stored"):
                        simulation.run()
                    self.assertEqual(simulation.completed, 0)


if __name__ == "__main__":
    unittest.main()
