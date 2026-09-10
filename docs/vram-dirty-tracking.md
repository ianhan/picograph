# Shared physical VRAM dirty tracking

[`PhysicalVramDirty`](../src/framework/vram_dirty.h) records changed physical
VRAM blocks independently of the current display mapping. All five video targets
use it. ISA writes complete address normalization, plane selection and storage
before publishing damage and releasing the board's wait request:

```text
VRAM store → block flag release-store → pending hint release-store → wait release
```

The default block size is 4 KiB. Each producer owns a bank of byte flags and one
pending hint: bank 1 for ISA writes, bank 0 for core-0 writes such as CL5429 blits.
Separate banks preserve each producer's publication ordering when both write the
same block. Storage is 130 bytes for 256 KiB VRAM, or 2050 bytes for 4 MiB VRAM.
Publication allocates nothing and uses no atomic read/modify/write operation.

`mark(offset, producer)` publishes an already-normalized physical byte address.
`mark_range(offset, length, producer)` clips a range without integer overflow;
callers split wrapping writes into physical ranges. Invalid addresses/producer
IDs and empty ranges are ignored. `reset()` is initialization-only.

The single consumer takes both pending hints with acquire exchanges before
scanning selected banks. With neither hint set it returns without scanning the
block tables. For each dirty block, it clears both selected bank flags before
calling `callback(first, end)`. Writes arriving during consumption are either
included or remain pending for a later pass; this is not an atomic VRAM snapshot.
Callbacks must return normally. Consumed damage must become persistent display
dirty state before drawing or other fallible work; throwing callbacks do not
restore consumed flags.

Display-coordinate mapping runs on core 0. VGA/EGA/CL5429 prepare their layout lazily,
only when consumption finds damage, and reuse it throughout that consume pass.

| Target | Core-0 consume policy |
| --- | --- |
| VGA | Map supported planar physical ranges to dirty scanlines; unsupported, text, chained or remapped layouts request a full render. |
| EGA | Map supported planar ranges; unsupported/text layouts request a full render. |
| CL5429 | Map supported planar and packed 8/15/16/24-bit ranges to dirty scanlines, using extended display addresses and the display mask. Cursor bitmap damage marks cursor spans. Both ISA and blitter stores publish; existing PSRAM cache-coherence handling remains in place. |
| Hercules | Any consumed range requests a full render. |
| MDA | Compare visible cells in dirty blocks against a 4000-byte cache (about 4 KiB) of words actually used for drawing, then mark changed cells. |

Offscreen blocks can be consumed without marking visible lines. Guest page flips
and other view changes retain independent full-display invalidation. Existing
per-page line versions or MDA cell marks retain consumed work; writes during
rendering publish new physical damage for the next consume.

Cirrus bank selection, CPU read/write modes and blitter setup no longer request
a full display redraw; blit destination stores supply their own physical damage.
Palette, display-format and page changes retain their invalidations. The shared
line marker advances versions without counting repeated marks toward a full-frame
fallback, so sustained updates to a small area remain selective.

The Cirrus linear mapper falls back to a full redraw for text, address remapping,
interlace, line doubling, preset row scan, horizontal-sync division, visible
split-screen, overlapping rows and address wrapping. Those layouts need their
own mapping before they can use selective redraw. Hardware-cursor scanlines
retain the existing per-frame decode/hash check; cursor bitmap writes also mark
their spans to prepare the display page for partial rendering.

## Validation

Run from the repository root:

```sh
python3 -B tests/run_vram_dirty_tests.py
python3 -B tests/run_physical_mapping_tests.py
python3 -B tests/run_vga_write_tests.py
python3 -B tests/run_mono_dirty_tests.py
python3 -B tests/run_cl_dirty_tests.py
python3 -B tests/run_cl_invalidation_tests.py
python3 -B tests/run_display_dirty_tests.py
```

These check tracker bounds/coalescing/concurrency, physical dirty coverage against
actual VGA/EGA render fetches, differential VGA write results, and production
MDA/Hercules publication and consumption. Cirrus checks use its actual renderers,
scanout and register/blitter functions; display lifecycle tests check repeated
small updates, writes racing draw acknowledgement, and page cloning. The tracker failure test checks ownership
of damage after transfer to persistent page state, not actual USB error recovery.

Compiled ISA checks use the simulator environment and matching baseline/candidate
VGA ELFs, with generated PIO headers retained in their build directories:

```sh
python3 -m venv ../.venv-isa-sim
../.venv-isa-sim/bin/pip install -r tools/isa_sim/requirements.txt
ISA_SIM_BASELINE_ELF=build/doom-profile/picograph.elf \
ISA_SIM_CANDIDATE_ELF=build/doom-shared-dirty/picograph.elf \
  ../.venv-isa-sim/bin/python -B tests/test_compiled_isa_sim.py
```

Those checks execute compiled ARM and production PIO instructions, verify VRAM
results and dirty publication before wait release, and reject missing publication
or premature host release. They do not execute Doom or the display consumer.
Simulator timing estimates are not hardware measurements.

An existing limitation remains: GC fill/copy/flush errors do not propagate
failure to dirty-state acknowledgement. These tests do not establish
end-to-end retry correctness after a USB submission failure.
