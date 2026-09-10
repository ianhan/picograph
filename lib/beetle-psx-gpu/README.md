# beetle-psx-gpu (vendored)

The software PSX GPU from Beetle PSX (libretro's Mednafen PSX fork), vendored
verbatim for the picograph DTL-H201A module. Rasterization, GP0/GP1 decode,
and timing semantics live here; picograph provides only the bus shim, memory
backing, and DisplayLink output around it.

## Provenance

- Upstream: https://github.com/libretro/beetle-psx-libretro
- Commit: `54b3543be60ed5964870016131887ee2349ebe6b` (2026-07-05)
- Files, all preserved at their upstream paths (GPLv2, `COPYING`):
  - `mednafen/psx/{gpu.c, gpu.h, gpu_common.h, gpu_line.c, gpu_polygon.c,
    gpu_polygon_sub.c, gpu_sprite.c, FastFIFO.h}` — the GPU proper
  - `mednafen/psx/{psx_events.h, irq.h, timer.h}` — event/IRQ/timer APIs
  - `mednafen/{mednafen-types.h, math_ops.h, git.h, state.h,
    state_helpers.h}`, `mednafen/video/surface.h` — types, EmulateSpecStruct,
    MDFN_Surface, savestate declarations
  - `pgxp/{pgxp_types.h, pgxp_gpu.h, pgxp_main.h, pgxp_mem.h}`,
    `rhi/{rhi_intf.h, tt_trace.h}`, `beetle_psx_globals.h` — enhancement and
    renderer-interface headers (implementations stubbed by the shim)
  - `libretro-common/include/{libretro.h, boolean.h, retro_inline.h,
    retro_miscellaneous.h}`

Two translation units: `gpu.c` (textually includes the line, polygon, and
sprite rasterizers) and `gpu_polygon_sub.c` (UV-limit helpers).

## Policy: as unmodified as possible

- Files are byte-identical to upstream except the deviations listed below.
  Any deviation must be the smallest possible additive hook, listed in this
  README, and considered for upstreaming so this copy can return to
  byte-identical.
- The one header NOT vendored is `mednafen/psx/psx.h` (upstream's drags in
  the whole console: cpu.h, dma.h, cdc.h). Its quote-include falls back to
  the compiler search path and resolves to picograph's replacement in
  `src/modules/psx/beetle_shim/`, which also provides the stub
  implementations and globals (`beetle_env.c`) for the subsystems the
  DTL-H201A doesn't have: rhi (pinned to the software renderer), PGXP
  (gMode=0), PSX root-counter timers, FrontIO, savestates.
  `tests/host/` builds this whole assembly and smoke-tests it.
- The sole raw (non-macro) VRAM access in the drawing code sits inside the
  `__SSE2__`/`GPU_HAVE_NEON` fast path and is never compiled on Cortex-M33.

To sync with upstream: `diff -r` this tree's `mednafen/psx` against the same
files at the recorded upstream commit, review upstream changes, re-copy, and
update the commit hash here.

## Deviations from upstream

Both are additive-only hooks for running VRAM out of external (PSRAM)
memory on the RP2350; with `PICOGRAPH_EXTERNAL_VRAM` undefined (host tests)
the compiled code is unchanged. Candidates for upstreaming as porting hooks.

1. `mednafen/psx/gpu_common.h` — the `vram_fetch` / `texel_fetch` /
   `vram_put` accessor macros are wrapped in `#ifndef`, so a port can
   pre-define them (picograph force-includes
   `src/modules/psx/picograph_vram.h`, which routes them through a
   write-back cache over PSRAM).
2. `mednafen/psx/gpu.c` — the two raw VRAM-pointer sites that run on
   target are gated on `PICOGRAPH_EXTERNAL_VRAM`: `VRAM_Alloc()` returns a
   port-provided sentinel instead of `malloc(1MB)`, and `GPU_Power()`'s
   VRAM clear calls the port's `picograph_psx_vram_clear()` instead of
   `memset`. (The remaining raw uses — SSE2/NEON fill fast path, `free` in
   `GPU_Destroy`, `GPU_Rescale` — are never compiled or never called on
   target.)
3. `mednafen/psx/gpu.c` GPU_Update — bugfix, prime upstreaming candidate:
   `GPUClockCounter -= gpu_clocks << 16` used a 32-bit shift, which
   overflows (UB) whenever one GPU_Update call spans more than 32767 GPU
   clocks (~0.6 ms of emulated time). The overflowed clocks stay in the
   accumulator and are re-emulated on every subsequent call, growing
   without bound. Upstream's event loop updates every ≤128 CPU cycles and
   never hits it; picograph updates once per module tick and hits it
   constantly. Fixed with a 64-bit shift (semantically identical in the
   non-overflowing range). Found via SWD inspection of a live board.
