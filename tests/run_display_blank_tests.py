#!/usr/bin/env python3
"""Verify the real libdlo blanking command, ordering, and error handling."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
lib = root / 'lib/tusb_libdlo/src'
with tempfile.TemporaryDirectory(prefix='display-blank-') as directory:
    binary = Path(directory) / 'display-blank'
    subprocess.run(['cc', '-std=gnu11', '-O1', '-ffunction-sections', '-fdata-sections',
                    '-fsanitize=undefined', '-fno-sanitize-recover=all', '-I', str(lib),
                    str(root / 'tests/test_display_blank.c'),
                    str(lib / 'libdlo.c'), str(lib / 'dlo_mode.c'),
                    '-Wl,--gc-sections', '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
