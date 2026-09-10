#!/usr/bin/env python3
"""Check host ready acceptance and MEMW completion with compiled firmware.

Configured delays are test inputs, not asserted properties of a motherboard.
"""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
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


class HostTimingTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if IMPORT_ERROR:
            raise unittest.SkipTest(f"ISA simulator dependencies unavailable: {IMPORT_ERROR}")
        cls.elf = Path(os.environ.get("ISA_SIM_BASELINE_ELF", ROOT / "build/doom-profile/picograph.elf"))
        if not cls.elf.is_file():
            raise unittest.SkipTest(f"Build the baseline VGA ELF or set ISA_SIM_BASELINE_ELF; missing {cls.elf}")

    @staticmethod
    def events(transaction):
        return {event["event"]: event["cycle"] for event in transaction["events"]}

    def test_default_releases_on_first_eligible_ready_sample(self):
        self.assertEqual(HostTiming().ready_to_release_clocks, 0)
        for scenario in ("doom-back", "doom-front", "chain4"):
            with self.subTest(scenario=scenario):
                simulation = Simulation(self.elf, scenario, writes=16)
                report = simulation.run()
                self.assertEqual(report["host_timing"]["ready_to_release_clocks"], 0)
                for transaction in report["transactions"]:
                    events = self.events(transaction)
                    earliest = max(transaction["start"] + simulation.host.minimum_strobe,
                                   events["wait_release"] + 1)
                    eligible_samples = [cycle for cycle in range(earliest, transaction["end"] + 1)
                                        if int(cycle / simulation.host.ready_period) !=
                                        int((cycle - 1) / simulation.host.ready_period)]
                    self.assertTrue(eligible_samples)
                    self.assertEqual(transaction["end"], eligible_samples[0])
                    self.assertEqual(events["ready_accept"], transaction["end"])
                    self.assertEqual(transaction["ready_accepted"], transaction["end"])
                    self.assertEqual(transaction["release_at"], transaction["end"])

    def test_completion_phase_preserves_data_and_separates_host_phases(self):
        for scenario in ("doom-back", "doom-front", "chain4"):
            for phase in (1, 73, 97):
                with self.subTest(scenario=scenario, phase=phase):
                    host = HostTiming(ready_to_release_clocks=phase)
                    simulation = Simulation(self.elf, scenario, writes=16, host_timing=host)
                    report = simulation.run()
                    self.assertEqual(report["host_timing"]["ready_to_release_clocks"], phase)
                    for index, transaction in enumerate(report["transactions"]):
                        events = self.events(transaction)
                        self.assertLess(events["wait_release"], events["ready_accept"])
                        self.assertEqual(events["memw_release"] - events["ready_accept"], phase)
                        self.assertEqual(transaction["ready_accepted"], events["ready_accept"])
                        self.assertEqual(transaction["release_at"], transaction["end"])
                        accepted = [event for event in transaction["events"] if event["event"] == "ready_accept"]
                        self.assertEqual(len(accepted), 1)
                        for event in transaction["events"]:
                            if event["event"] == "vram_store":
                                self.assertLess(event["cycle"], events["ready_accept"])
                        if index:
                            previous = report["transactions"][index - 1]
                            self.assertEqual(transaction["start"] - previous["end"], host.idle_clocks)
                    self.assertIsNone(simulation.active)
                    self.assertFalse(simulation.wait)

    def test_accepted_ready_is_latched_until_completion(self):
        simulation = Simulation(self.elf, writes=1,
                                host_timing=HostTiming(ready_to_release_clocks=73))
        for _ in range(10000):
            simulation.step()
            if simulation.active is not None and "ready_accepted" in simulation.active:
                break
        else:
            self.fail("Compiled firmware did not reach host ready acceptance")
        transaction = simulation.active
        address, data = transaction["address"], transaction["data"]
        deadline = transaction["release_at"]
        self.assertLess(simulation.cycle, deadline)
        # Exercise only the host after the real compiled writer has completed:
        # a subsequent ready deassertion cannot retract its earlier acceptance.
        simulation.wait = True
        while simulation.cycle < deadline:
            self.assertIs(simulation.active, transaction)
            self.assertEqual((simulation.active["address"], simulation.active["data"]), (address, data))
            self.assertEqual(simulation.completed, 0)
            simulation.cycle += 1
            simulation.host_tick()
        self.assertIsNone(simulation.active)
        self.assertEqual(simulation.completed, 1)
        self.assertEqual(transaction["end"], deadline)
        self.assertEqual(len([event for event in transaction["events"]
                              if event["event"] == "ready_accept"]), 1)

    def test_completion_phase_does_not_hide_premature_release(self):
        for phase in (0, 1, 8):
            with self.subTest(phase=phase):
                simulation = Simulation(
                    self.elf, writes=1,
                    host_timing=HostTiming(ready_period=1, minimum_strobe=1,
                                           ready_to_release_clocks=phase),
                )
                with self.assertRaisesRegex(RuntimeError, "ISA cycle released before correct byte stored"):
                    simulation.run()
                self.assertEqual(simulation.completed, 0)
                self.assertEqual(simulation.active["release_at"] - simulation.active["ready_accepted"], phase)

    def test_invalid_completion_phase_is_rejected(self):
        for phase in (-1, 0.5):
            with self.subTest(phase=phase):
                with self.assertRaisesRegex(ValueError, "ready_to_release_clocks must be a nonnegative integer"):
                    Simulation(self.elf, host_timing=HostTiming(ready_to_release_clocks=phase))

    def test_cli_records_explicit_completion_phase(self):
        with tempfile.TemporaryDirectory(prefix="isa-host-phase-test-") as directory:
            output = Path(directory) / "report.json"
            result = subprocess.run(
                [sys.executable, "-B", str(ROOT / "tools/simulate_isa.py"),
                 "--elf", str(self.elf), "--writes", "2", "--ready-to-release-clocks", "73",
                 "--output", str(output)], text=True, capture_output=True,
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            report = json.loads(output.read_text())
            self.assertEqual(report["host_timing"]["ready_to_release_clocks"], 73)
            for transaction in report["transactions"]:
                self.assertEqual(transaction["end"] - transaction["ready_accepted"], 73)


if __name__ == "__main__":
    unittest.main()
