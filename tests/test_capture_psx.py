import importlib.util
from pathlib import Path
import unittest

spec = importlib.util.spec_from_file_location("capture_psx", Path(__file__).parents[1] / "tools/capture_psx.py")
capture = importlib.util.module_from_spec(spec)
spec.loader.exec_module(capture)


class PsxCaptureTests(unittest.TestCase):
    def test_torn_or_uncommitted_records_are_excluded(self):
        first = [1, 100, 0xE3000009, 0, 2, 200, 0xE4000010, 1, 0, 0, 0, 0]
        second = first.copy()
        second[6] = 0xE4000020
        records = capture.stable_records(first, second)
        self.assertEqual([r['sequence'] for r in records], [1])

    def test_wrapped_sequences_are_chronological(self):
        values = [1, 300, 3, 0, 0xfffffffe, 100, 1, 0, 0xffffffff, 200, 2, 0]
        records = capture.stable_records(values, values)
        self.assertEqual([r['value'] for r in records], [1, 2, 3])

    def test_signed_drawing_budget_and_abi(self):
        words = [0] * capture.PREFIX
        words[:4] = [capture.MAGIC, 1, capture.WORDS * 4, 360000]
        words[capture.OFFSETS['draw_time']] = 0xfffff5a0
        self.assertEqual(capture.decode_fields(words)['draw_time'], -2656)
        words[1] = 2
        with self.assertRaises(ValueError):
            capture.decode_fields(words)


if __name__ == '__main__':
    unittest.main()
