#ifndef PICOGRAPH_PSX_DEBUG_H
#define PICOGRAPH_PSX_DEBUG_H

#include <stdint.h>

#ifndef PICOGRAPH_PSX_DEBUG
#define PICOGRAPH_PSX_DEBUG 0
#endif

#if PICOGRAPH_PSX_DEBUG
struct PsxDebug {
#define PSX_DEBUG_FIELD(name, count) volatile uint32_t name[count];
#include "debug_fields.def"
#undef PSX_DEBUG_FIELD
};

extern "C" PsxDebug picograph_psx_debug;
extern "C" uint32_t GPU_DebugFifoCount();

// All fields are uint32_t arrays so the SWD ABI has no implicit padding.
// Each counter/ring has a single writer. No logging, allocation, locks, or
// cross-core waits occur in the ISA path. The reader detects overwritten
// records by reading the rings twice and comparing committed sequences.
#define PSX_DBG_INC(name) (++picograph_psx_debug.name[0])
#define PSX_DBG_SET(name, value) (picograph_psx_debug.name[0] = (uint32_t)(value))
#else
#define PSX_DBG_INC(name) ((void)0)
#define PSX_DBG_SET(name, value) ((void)0)
#endif

#endif
