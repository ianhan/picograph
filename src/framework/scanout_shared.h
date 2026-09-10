#pragma once

#include <algorithm>
#include <cstdint>

#include "hardware/timer.h"

#include "modules/dlodirty.h"
#include "framework/perf.h"
#include "framework/vram_dirty.h"

extern "C" PGC GCDisplay(void);

// Shared scaffolding for the scanline display modules (EGA, VGA, CL5429):
// the real-time pacing engine, wall-clock status extrapolation, VRAM store
// helpers, display-core dirty-line mapping, and the ISA memory-write trap body. The
// PCem-derived emulation (register semantics, write modes, renderers) stays
// in the modules; everything here is picograph plumbing that used to be
// copied into each of them.
//
// Functions are duck-typed on the module's device struct and force-inlined
// so they compile into the module's RAM-resident (__time_critical_func)
// callers instead of landing in flash, where an XIP miss can stall the ISA
// service path on core 1.

#define PICOGRAPH_SCANOUT_INLINE __attribute__((always_inline)) inline

namespace picograph {
namespace scanout {

constexpr unsigned kTimingFracBits = 16;
constexpr uint64_t kTimingOne = 1ull << kTimingFracBits;
constexpr unsigned kMaxPollStepsPerTick = 2048;

// Result of mapping a VRAM write to display lines.
constexpr int kDirtyUnmapped = -1;
constexpr int kDirtyNoVisibleChange = 0;
constexpr int kDirtyMapped = 1;

/* ---- timing / pacing ------------------------------------------------- */

inline uint64_t time_from_chars(int chars, uint32_t pixel_clock_hz, unsigned char_width)
{
    if (chars <= 0) {
        return 0;
    }

    uint64_t numerator = (uint64_t)chars * char_width * 1000000ull * kTimingOne;
    return numerator / pixel_clock_hz;
}

template <typename Dev>
PICOGRAPH_SCANOUT_INLINE uint32_t delay_us(Dev *e, uint64_t delay)
{
    uint32_t us = (uint32_t)(delay >> kTimingFracBits);
    uint32_t frac = (uint32_t)(delay & (kTimingOne - 1u));
    uint32_t old_frac = e->timer_frac;
    e->timer_frac = (old_frac + frac) & (uint32_t)(kTimingOne - 1u);
    if (old_frac + frac >= kTimingOne) {
        ++us;
    }
    return us ? us : 1;
}

template <typename Dev>
PICOGRAPH_SCANOUT_INLINE uint64_t load_dispontime(const Dev *e)
{
    return __atomic_load_n(&e->dispontime, __ATOMIC_ACQUIRE);
}

template <typename Dev>
PICOGRAPH_SCANOUT_INLINE uint64_t load_dispofftime(const Dev *e)
{
    return __atomic_load_n(&e->dispofftime, __ATOMIC_ACQUIRE);
}

// When the render/USB side stalls core 0, the engine must not fast-forward
// through the missed time: replayed scanlines emit vertical-retrace edges at
// burst speed, and hosts that measure refresh by timing 3DA edges see a
// multiple of the programmed rate. Bound the lag and drop the excess; the
// wall-clock status extrapolation covers the bounded window continuously.
constexpr int32_t kMaxCatchupUs = 2000;

template <typename Dev, typename PollFn>
inline void advance_state(Dev &dev, DloDirtyDisplay::RenderContext *ctx, PollFn &&poll)
{
    uint32_t now = time_us_32();
    if (!dev.timing_started) {
        dev.next_poll_us = now;
        dev.timing_started = true;
    }
    if ((int32_t)(now - dev.next_poll_us) > kMaxCatchupUs) {
        PG_PERF_ADD(lag_clamps);
        PG_PERF_ADD(lag_dropped_us, now - dev.next_poll_us - (uint32_t)kMaxCatchupUs);
        dev.next_poll_us = now - (uint32_t)kMaxCatchupUs;
    }

    unsigned steps = 0;
    while ((int32_t)(now - dev.next_poll_us) >= 0 && steps < kMaxPollStepsPerTick) {
        dev.next_poll_us += poll(&dev, ctx);
        ++steps;
    }
    if (steps == kMaxPollStepsPerTick && (int32_t)(now - dev.next_poll_us) > 0) {
        dev.next_poll_us = now + 1;
    }
}

// The scanline engine on core 0 advances in real time only while it gets CPU
// time; during DisplayLink upload bursts it can stall for milliseconds with
// the status register frozen mid-phase. Host timing loops key off the status
// port: id Software's SyncVBL hunts for the vertical front porch (display
// disabled, vsync inactive) with tight IN loops and treats a long reading of
// that state as vertical blank, so a frozen blanking phase makes the game
// flip and draw over the page still being scanned. When the engine is
// behind, derive display-enable and vretrace from the wall clock instead of
// the frozen state. Runs on core 1; the racy field reads can at worst
// produce one odd sample, which persistence-checking host loops reject.
// Reset the status-waveform time origin only when the mode timing itself
// changes. A stale anchor is harmless - the modulo arithmetic below keeps
// the waveform perfectly periodic forever - but re-anchoring on engine lag
// would snap the phase and corrupt the period hosts measure.
template <typename Dev>
inline void note_frame_anchor(Dev &dev)
{
    uint32_t line_us = (uint32_t)((load_dispontime(&dev) + load_dispofftime(&dev) + (kTimingOne / 2)) >> kTimingFracBits);
    uint32_t frame_us = line_us * (uint32_t)dev.vtotal;
    if (frame_us != dev.frame_period_us) {
        dev.frame_period_us = frame_us;
        dev.frame_anchor_us = dev.next_poll_us;
    }
}

// Hosts read timing from the status port with tight IN loops (vsync waits,
// refresh meters that time retrace edges). The scanline engine's own state
// advances in bursts and its fields cannot be read atomically from the
// other core, so the register view is derived purely from the wall clock
// and the frame anchor - a free-running counter, like the real CRTC. The
// mode constants read below only change on a retiming, at worst producing
// one odd frame.
template <typename Dev>
PICOGRAPH_SCANOUT_INLINE uint8_t extrapolate_stat(const Dev &dev, uint8_t stat)
{
#if !PICOGRAPH_REALTIME_STATUS
    return stat;
#endif
    if (!dev.timing_started) {
        return stat;
    }

    uint32_t blank_us = (uint32_t)((load_dispofftime(&dev) + (kTimingOne / 2)) >> kTimingFracBits);
    uint32_t active_us = (uint32_t)((load_dispontime(&dev) + (kTimingOne / 2)) >> kTimingFracBits);
    uint32_t line_us = blank_us + active_us;
    uint32_t vtotal = (uint32_t)dev.vtotal;
    if (line_us == 0 || vtotal == 0) {
        return stat;
    }

    uint32_t elapsed = (time_us_32() - dev.frame_anchor_us) % (line_us * vtotal);
    uint32_t line = elapsed / line_us;
    uint32_t rem = elapsed % line_us;

    stat &= (uint8_t)~0x09u;
    if (line >= (uint32_t)dev.dispend || rem >= active_us) {
        stat |= 0x01;
    }
    uint32_t vsyncstart = (uint32_t)dev.vsyncstart;
    uint32_t vsync_len = ((uint32_t)dev.crtc[0x11] - vsyncstart) & 15u;
    if (vsync_len == 0) {
        vsync_len = 16;
    }
    if (line >= vsyncstart && line < vsyncstart + vsync_len) {
        stat |= 0x08;
    }
    return stat;
}

/* ---- deferred cross-core requests ------------------------------------ */

// Register writes handled on core 1 may need work that must run on core 0
// (retiming touches state the render loop owns); they bump a counter that
// the module tick consumes.
struct DeferredTiming {
    volatile uint32_t requested;
    uint32_t handled;
};

PICOGRAPH_SCANOUT_INLINE void request_timing_recalc(DeferredTiming &timing)
{
    __atomic_fetch_add(&timing.requested, 1u, __ATOMIC_RELEASE);
}

template <typename RecalcFn>
inline void handle_deferred_requests(DeferredTiming &timing, RecalcFn &&recalc)
{
    uint32_t requests = __atomic_load_n(&timing.requested, __ATOMIC_ACQUIRE);
    if (requests != timing.handled) {
        recalc();
        timing.handled = requests;
    }
}

/* ---- VRAM store helpers ----------------------------------------------- */

template <typename Dev>
PICOGRAPH_SCANOUT_INLINE uint8_t vram_load(const Dev &dev, uint32_t addr)
{
    return __atomic_load_n(&dev.vram[addr & dev.vrammask], __ATOMIC_RELAXED);
}

template <typename Dev>
PICOGRAPH_SCANOUT_INLINE void vram_store(Dev &dev, uint32_t addr, uint8_t val)
{
    __atomic_store_n(&dev.vram[addr & dev.vrammask], val, __ATOMIC_RELAXED);
}

template <typename Dev>
PICOGRAPH_SCANOUT_INLINE bool vram_store_changed(Dev &dev, uint32_t addr, uint8_t val)
{
    uint32_t masked = addr & dev.vrammask;
    uint8_t old = __atomic_load_n(&dev.vram[masked], __ATOMIC_RELAXED);
    if (old == val) {
        return false;
    }
    __atomic_store_n(&dev.vram[masked], val, __ATOMIC_RELAXED);
    return true;
}

template <typename Dev>
PICOGRAPH_SCANOUT_INLINE void vram_store_write(Dev &dev, uint32_t addr, uint8_t val, bool track_changes, bool *changed)
{
    if (track_changes) {
        *changed |= vram_store_changed(dev, addr, val);
    } else {
        vram_store(dev, addr, val);
    }
}

// Publication uses the physical byte actually stored, after VGA addressing and
// plane selection. ISA writers use bank 1; a module with another producer must
// select that producer's bank explicitly. No display state is consulted here.
template <typename Dev, typename Dirty>
PICOGRAPH_SCANOUT_INLINE void vram_store_write(Dev &dev, uint32_t addr, uint8_t val,
                                              bool track_changes, bool *changed,
                                              Dirty &dirty, unsigned producer = 1)
{
    if (track_changes) {
        bool stored = vram_store_changed(dev, addr, val);
        *changed |= stored;
        if (stored) {
            dirty.mark(addr & dev.vrammask, producer);
        }
    } else {
        vram_store(dev, addr, val);
        dirty.mark(addr & dev.vrammask, producer);
    }
}

/* ---- dirty-line mapping ------------------------------------------------ */

// Map a text cell index to the display lines it covers. mode_inactive is the
// module's check that the current mode is not the text layout this mapping
// assumes (the EGA and VGA differ in which register bits participate).
template <typename Dev>
PICOGRAPH_SCANOUT_INLINE int mark_text_cell_dirty(Dev &dev,
                                                  DloDirtyDisplay &display,
                                                  unsigned max_lines,
                                                  bool mode_inactive,
                                                  uint32_t cell)
{
    if (mode_inactive || !dev.chain2_write ||
        !display.frame_valid || display.source_height == 0 ||
        display.vertical_scale == 0 || dev.hdisp <= 0 || dev.rowoffset <= 0 ||
        display.first_line < 0 || display.first_line >= (int)max_lines ||
        dev.split <= dev.dispend) {
        return kDirtyUnmapped;
    }

    unsigned visible_lines = display.source_height / display.vertical_scale;
    unsigned char_height = (unsigned)(dev.crtc[9] & 31) + 1u;
    if (visible_lines == 0) {
        return kDirtyUnmapped;
    }

    uint32_t start_cell = ((uint32_t)dev.crtc[0x0c] << 8) | dev.crtc[0x0d];
    uint32_t row_cells = (uint32_t)dev.rowoffset * 2u;
    uint32_t visible_rows = (visible_lines + char_height - 1u) / char_height;
    if (row_cells == 0 ||
        start_cell >= 0x2000u ||
        visible_rows > 0x2000u / row_cells ||
        start_cell + visible_rows * row_cells > 0x2000u) {
        return kDirtyUnmapped;
    }

    if (cell < start_cell) {
        return kDirtyNoVisibleChange;
    }

    uint32_t relative = cell - start_cell;
    uint32_t row = relative / row_cells;
    uint32_t column = relative - row * row_cells;
    if (column >= (uint32_t)dev.hdisp) {
        return kDirtyNoVisibleChange;
    }

    unsigned first_line_offset = row * char_height;
    if (first_line_offset >= visible_lines) {
        return kDirtyNoVisibleChange;
    }

    unsigned first_line = (unsigned)display.first_line + first_line_offset;
    unsigned end_offset = std::min<unsigned>(first_line_offset + char_height, visible_lines);
    unsigned end_line = (unsigned)display.first_line + end_offset;
    if (first_line >= max_lines) {
        return kDirtyNoVisibleChange;
    }
    end_line = std::min<unsigned>(end_line, max_lines);
    display.mark_line_range_dirty(first_line, end_line);
    return kDirtyMapped;
}

/* ---- ISA trap bodies ---------------------------------------------------- */

// Architectural writes and physical dirty publication finish before ISA wait
// is released. Pixel comparisons and screen-coordinate mapping belong to core 0.
template <typename WriteFn>
PICOGRAPH_SCANOUT_INLINE void mem_write(uint32_t address,
                                        uint8_t data,
                                        WriteFn &&write)
{
    (void)write(address, data, false);
}

/* ---- physical dirty ranges: display core only --------------------------- */

struct PlanarDirtyLayout {
    bool valid = false;
    uint32_t start = 0;
    uint32_t end = 0;
    uint32_t row_bytes = 0;
    unsigned row_height = 0;
    unsigned visible_lines = 0;
    unsigned first_line = 0;
    unsigned max_lines = 0;
};

// Common physical-row mapping for planar and packed-pixel scanout. Callers
// establish that scanout is linear and supply its actual physical start, pitch,
// row repetition and fetch span. Overlapping or wrapping rows use full damage.
inline PlanarDirtyLayout linear_dirty_layout(const DloDirtyDisplay &display,
                                             unsigned max_lines, uint32_t start,
                                             uint64_t row_bytes, unsigned height,
                                             uint64_t fetched_bytes, uint32_t vram_limit)
{
    PlanarDirtyLayout layout;
    if (!display.frame_valid || display.source_height == 0 || display.vertical_scale == 0 ||
        display.first_line < 0 || (unsigned)display.first_line >= max_lines ||
        height == 0 || row_bytes == 0 || row_bytes > UINT32_MAX || fetched_bytes == 0 ||
        fetched_bytes > row_bytes || start >= vram_limit) {
        return layout;
    }
    unsigned lines = display.source_height / display.vertical_scale;
    uint64_t rows = ((uint64_t)lines + height - 1u) / height;
    uint64_t span = rows * row_bytes;
    if (!lines || span > vram_limit - start) {
        return layout;
    }
    layout.valid = true;
    layout.start = start;
    layout.end = start + (uint32_t)span;
    layout.row_bytes = (uint32_t)row_bytes;
    layout.row_height = height;
    layout.visible_lines = lines;
    layout.first_line = (unsigned)display.first_line;
    layout.max_lines = max_lines;
    return layout;
}

// Prepare once per consumed batch, never per ISA write. Text, chained and
// remapped/split layouts conservatively request a full render. Register-driven
// view invalidations remain independent of physical memory changes.
template <typename Dev>
inline PlanarDirtyLayout planar_dirty_layout(const Dev &dev, const DloDirtyDisplay &display,
                                             unsigned max_lines, bool mode_inactive,
                                             uint32_t visible_row_bytes = 0)
{
    if (mode_inactive || dev.chain2_write || (dev.seqregs[1] & 4) ||
        (dev.crtc[0x17] & 0x43) != 0x43 ||
        (dev.crtc[0x14] & 0x40) || (dev.crtc[9] & 0x80) || (dev.crtc[8] & 0x1f) ||
        dev.hdisp <= 0 || dev.rowoffset <= 0 ||
        dev.split <= dev.dispend || dev.dispend > 501) {
        return {};
    }
    uint64_t fetched_bytes = visible_row_bytes ? visible_row_bytes :
        ((uint64_t)(unsigned)dev.hdisp + ((dev.scrollcache & 7) ? 1u : 0u)) * 4u;
    uint32_t start = (((uint32_t)dev.crtc[0x0c] << 8) | dev.crtc[0x0d]) << 2;
    return linear_dirty_layout(display, max_lines, start,
                               (uint64_t)(unsigned)dev.rowoffset * 8u,
                               (dev.crtc[9] & 31u) + 1u, fetched_bytes, dev.vram_limit);
}

inline int mark_planar_dirty_range(const PlanarDirtyLayout &layout, DloDirtyDisplay &display,
                                   uint32_t first, uint32_t end)
{
    if (!layout.valid) {
        return kDirtyUnmapped;
    }
    first = std::max(first, layout.start);
    end = std::min(end, layout.end);
    if (first >= end) {
        return kDirtyNoVisibleChange;
    }
    uint64_t first_offset = (uint64_t)((first - layout.start) / layout.row_bytes) * layout.row_height;
    uint64_t end_offset = ((uint64_t)((end - 1u - layout.start) / layout.row_bytes) + 1u) * layout.row_height;
    if (first_offset >= layout.visible_lines) {
        return kDirtyNoVisibleChange;
    }
    uint64_t first_line = (uint64_t)layout.first_line + first_offset;
    uint64_t end_line = (uint64_t)layout.first_line + std::min<uint64_t>(end_offset, layout.visible_lines);
    if (first_line >= layout.max_lines) {
        return kDirtyNoVisibleChange;
    }
    display.mark_line_range_dirty((unsigned)first_line,
                                 (unsigned)std::min<uint64_t>(end_line, layout.max_lines));
    return kDirtyMapped;
}

template <typename Dirty, typename MapFn>
inline bool consume_vram_dirty(Dirty &dirty, DloDirtyDisplay &display, MapFn &&map)
{
    bool full = false;
    bool any = dirty.consume([&](uint32_t first, uint32_t end) {
        if (!full && map(first, end) == kDirtyUnmapped) {
            full = true;
        }
    });
    if (full) {
        display.request_dirty();
    }
    return any;
}

template <typename Dirty, typename LayoutFn>
inline bool consume_planar_vram_dirty(Dirty &dirty, DloDirtyDisplay &display, LayoutFn &&get_layout)
{
    PlanarDirtyLayout layout;
    bool prepared = false;
    return consume_vram_dirty(dirty, display, [&](uint32_t first, uint32_t end) {
        if (!prepared) {
            layout = get_layout();
            prepared = true;
        }
        return mark_planar_dirty_range(layout, display, first, end);
    });
}

PICOGRAPH_SCANOUT_INLINE bool rom_read(uint32_t address,
                                       uint32_t rom_base,
                                       uint32_t rom_size,
                                       const uint8_t *image,
                                       uint32_t image_size,
                                       uint8_t *data)
{
    if (address < rom_base || address >= rom_base + rom_size) {
        return false;
    }
    uint32_t offset = address - rom_base;
    *data = (offset < image_size) ? image[offset] : 0xff;
    return true;
}

/* ---- canvas ------------------------------------------------------------- */

// The live DisplayLink canvas once a device is up (it changes under dynamic
// mode selection), falling back to the configured boot mode before that.
inline void canvas_size(unsigned *width, unsigned *height, unsigned fallback_width, unsigned fallback_height)
{
    PGC pGC = GCDisplay();
    if (pGC && pGC->bitmap.handle && GCWidth(pGC) > 0 && GCHeight(pGC) > 0) {
        *width = (unsigned)GCWidth(pGC);
        *height = (unsigned)GCHeight(pGC);
    } else {
        *width = fallback_width;
        *height = fallback_height;
    }
}

/* ---- module tick --------------------------------------------------------- */

template <typename DeferredFn, typename AdvanceFn>
inline void tick(DloDirtyDisplay &display, DeferredFn &&deferred, AdvanceFn &&advance)
{
    PGC pGC = GCDisplay();
    DloDirtyDisplay::RenderContext ctx = {pGC, false, false};
    DloDirtyDisplay::RenderContext *pCtx =
        (pGC && pGC->bitmap.handle && GCWidth(pGC) > 0 && GCHeight(pGC) > 0) ? &ctx : nullptr;
    deferred();
    advance(pCtx);

    if (ctx.access_open) {
        display.end_access(&ctx);
    }
    display.present_pending(pGC);
#if PICOGRAPH_DISPLAYLINK_DYNAMIC_MODE
    display.maybe_switch_display_mode(pGC);
#endif
}

}  // namespace scanout
}  // namespace picograph
