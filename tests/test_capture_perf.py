#!/usr/bin/env python3
"""Check counter-wrap arithmetic and reject captures that could mislead diagnosis."""
import importlib.util
from pathlib import Path
import sys
import unittest

sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location("capture_perf", Path(__file__).resolve().parents[1] / "tools/capture_perf.py")
capture = importlib.util.module_from_spec(spec)
spec.loader.exec_module(capture)


def snapshot(us, **metrics):
    block = [capture.MAGIC, 1, 360_000_000, len(capture.METRICS), 0,
             640, 400, 8, 0x40, 5, 8, 0xe3] + [0] * (len(capture.METRICS) + 16)
    for name, value in metrics.items():
        block[capture.HEADER_WORDS + capture.METRICS.index(name)] = value
    return {"us": us, "span_us": 200, "words": block}


class CaptureTests(unittest.TestCase):
    def test_wrap_and_nested_time_are_not_added(self):
        before = snapshot(0xffff0000, decode_cycles=0xff000000)
        after = snapshot((0xffff0000 + 1_000_000) & 0xffffffff,
                         decode_cycles=(0xff000000 + 90_000_000) & 0xffffffff,
                         hash_scale_cycles=36_000_000, draw_line_cycles=180_000_000,
                         usb_done_bytes=100_000, usb_submit_count=100,
                         usb_submit_bytes=100_000)
        result = capture.summarize([before, after])
        self.assertEqual(result["seconds"], 1)
        self.assertEqual(result["core0_wall_percent"]["decode_cycles"], 25)
        self.assertEqual(result["core0_wall_percent"]["draw_line_cycles"], 50)
        self.assertIn("1000 bytes", capture.render_report(result))

    def test_rejects_gap_or_reset(self):
        with self.assertRaisesRegex(ValueError, "gap/reset"):
            capture.summarize([snapshot(0), snapshot(12_000_000)])

    def test_rejects_wrong_abi(self):
        data = snapshot(100)["words"]
        data[0] = 0
        line = "PERF " + " ".join(hex(v) for v in [0, *data, 200])
        with self.assertRaisesRegex(ValueError, "ABI"):
            capture.parse_samples(line + "\n" + line)

    def test_parses_openocd_output_and_snapshot_span(self):
        data = snapshot(100)["words"]
        log = "Info : target running\n" + "\n".join(
            "PERF " + " ".join(hex(v) for v in [t, *data, t+200])
            for t in (0, 250_000))
        samples = capture.parse_samples(log)
        self.assertEqual(samples[0]["us"], 100)
        self.assertEqual(capture.summarize(samples)["seconds"], .25)

    def test_mode_change_is_visible(self):
        a, b = snapshot(0), snapshot(250_000)
        b["words"][7] = 4
        result = capture.summarize([a, b])
        self.assertIn("not a stable 8bpp Doom capture", capture.render_report(result))

    def test_discard_does_not_become_usb_throughput(self):
        a, b = snapshot(0), snapshot(250_000, usb_discarded_bytes=100_000)
        a["words"][4] = b["words"][4] = 1
        report = capture.render_report(capture.summarize([a, b]))
        self.assertIn("Completed USB bytes/s: 0", report)
        self.assertIn("Discarded diagnostic bytes/s: 400000", report)


if __name__ == "__main__":
    unittest.main()
