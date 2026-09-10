#ifndef __MDFN_PSX_PSX_C_H
#define __MDFN_PSX_PSX_C_H

/* picograph shim replacing upstream mednafen/psx/psx.h for the vendored
 * Beetle GPU (lib/beetle-psx-gpu). The upstream header drags in the whole
 * console (cpu.h, dma.h, cdc.h); the GPU translation unit only uses the
 * declarations below, copied verbatim from upstream. The event API comes
 * from the vendored psx_events.h, exactly as upstream psx.h includes it.
 */

#include <stdint.h>
#include <boolean.h>
#include <retro_inline.h>

#ifdef __cplusplus
extern "C" {
#endif

#include "psx_events.h"

void PSX_RequestMLExit(void);

extern unsigned psx_gpu_overclock_shift;

/* gpu.c emits a per-scanline callback into the FrontIO subsystem (lightgun
 * hooks on the console). The DTL-H201A has no controller ports; picograph
 * provides a no-op implementation. */
struct FrontIO;
extern struct FrontIO *PSX_FIO;

void FrontIO_GPULineHook(struct FrontIO *fio,
                         const int32_t  timestamp,
                         const int32_t  line_timestamp,
                         bool           vsync,
                         uint32_t      *pixels,
                         const unsigned width,
                         const unsigned pix_clock_offset,
                         const unsigned pix_clock,
                         const unsigned pix_clock_divider,
                         const unsigned surf_pitchinpix,
                         const unsigned upscale_factor);

#ifdef __cplusplus
}
#endif

#endif
