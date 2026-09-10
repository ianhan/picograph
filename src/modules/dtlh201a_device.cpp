// DTL-H201A "Graphic Artist Board" — a Sony PlayStation GPU on the ISA bus.
//
// Implements the DTL-H200/H201A wire protocol recovered from LIBGPU.DLL
// (StratixPSX docs/pci_interface_spec.md Appendix A, pci_target.sv): a
// 16-byte I/O window at 0x1340 carrying GP0/GP1 word writes as high-half-
// first 16-bit pairs, GPUREAD/GPUSTAT as 16-bit halves, a signature bank,
// and the vblank arm/ack byte. The GPU itself is the vendored Beetle PSX
// software GPU (lib/beetle-psx-gpu), driven bit-exactly through its
// GP0/GP1/GPUREAD/GPUSTAT interface.
//
// The board logic itself (byte assembly, rings, shadows, feed policy,
// drain, display geometry) lives in modules/psx/dtlh201a_bridge.h so the
// host test suite drives the identical code; this file adds what only
// exists on target: RAM-resident trap trampolines, wall-clock pacing,
// scanout into dlodirty, and the diag.
//
// Split of labor:
//  - core 1 (ISA traps): assembles the byte pairs the 8-bit PicoMEM bus
//    delivers into 32-bit words, pushes them to a lock-free ring, and
//    answers GPUREAD/GPUSTAT from shadows so no trap ever waits on the
//    emulation. Flow control is expressed through the GPUSTAT shadow and
//    bounded IOCHRDY stretch, like the FPGA board's per-word Retry.
//  - core 0 (tick): advances a 33.8688 MHz timestamp from the wall clock,
//    drains the ring into GPU_Write with a feed policy that can never
//    trigger the GPU model's authentic FIFO-overflow drop, runs
//    GPU_Update, and at each frame boundary scans the display area out of
//    VRAM into the DisplayLink pipeline (dirty rows only).
//
// VRAM lives in PSRAM behind the write-back cache in
// modules/psx/picograph_vram.h; the ISA side never touches it.

#include <stdio.h>
#include <string.h>

#include <algorithm>

#include "hardware/gpio.h"
#include "hardware/sync.h"
#include "hardware/timer.h"
#include "pico/platform/sections.h"

#include "picograph/module.h"
#include "picograph/psram.h"

#include "framework/scanout_shared.h"
#include "modules/dlodirty.h"

#include "modules/psx/dtlh201a_boot.h"
#include "modules/psx/picograph_vram.h"

// gpu.h carries its own extern "C" guards; irq.h is only ever included
// from C upstream and has none.
#include "gpu.h"
extern "C" {
#include "irq.h"
}
#include "psx.h"

#define DTL_BRIDGE_RELAX() tight_loop_contents()
#define DTL_BRIDGE_TIME_US() time_us_32()
#define DTL_BRIDGE_FENCE_RELEASE() __mem_fence_release()
#define DTL_BRIDGE_FENCE_ACQUIRE() __mem_fence_acquire()
#include "modules/psx/dtlh201a_bridge.h"

#if PICOGRAPH_PSX_DEBUG
extern "C" {
PsxDebug picograph_psx_debug = {{0x50535844u}, {1u}, {sizeof(PsxDebug)},
                               {PICOGRAPH_SYS_CLK_KHZ}};
}
#endif

extern "C" void dlo_usb_set_idle_callback(void (*callback)(void));
extern "C" GCBOOL GCDisplayLinkSetBlankFor(GC *gc, GCBOOL blank);
#if PICOGRAPH_PSX_BENCHMARK
extern "C" void picograph_psx_run_benchmark(void);
#endif

#ifndef PICOGRAPH_DTLH201A_PAL
#define PICOGRAPH_DTLH201A_PAL 0
#endif
#ifndef PICOGRAPH_DTLH201A_IRQ_GPIO
#define PICOGRAPH_DTLH201A_IRQ_GPIO (-1)
#endif

namespace picograph {
namespace {

constexpr uint16_t kIoBase = 0x1340;
constexpr uint16_t kIoSize = 16;

constexpr unsigned kMaxDisplayLines = 512;
constexpr unsigned kMaxLineWidth = 1024;

// PSX CPU clock the GPU timestamps are denominated in: 33.8688 MHz.
constexpr uint64_t kPsxClocksPer10kUs = 338688;

DloDirtyDisplay display;
GCCOLOR line_buffer[kMaxLineWidth];

using RenderContext = DloDirtyDisplay::RenderContext;

/* ---- frame plumbing for the vendored GPU ------------------------------- */

// The GPU's own scanline readout is disabled (rhi context never ready) and
// pointed at a minimal surface; the module scans the display area straight
// out of VRAM instead, so the GPU runs a one-line visible window and this
// surface only absorbs bounded bookkeeping writes.
constexpr unsigned kSurfaceRows = 4;
uint32_t surface_pixels[kMaxLineWidth * kSurfaceRows];
int32_t surface_line_widths[576];
MDFN_Surface gpu_surface;
EmulateSpecStruct gpu_espec;

/* ---- core 0 timestamp state ---------------------------------------------- */

uint32_t last_time_us;
uint64_t ts_accum_us;
bool time_started;
bool frame_pending;

dtl::DisplayGeometry last_geom;
bool last_geom_valid;
unsigned next_render_line;

/* ---- bring-up counters ---------------------------------------------------- */

#if PICOGRAPH_PSX_DEBUG
uint32_t frame_boundaries;
uint32_t frames_deferred;
uint32_t lines_rendered;
volatile uint32_t vblank_edges;
#endif

#if PICOGRAPH_PSX_DEBUG && PICOGRAPH_LOGGING

// Tick cadence instrumentation, reset each diag window: the gap between
// tick entries measures time spent outside the module (tuh_task, bus
// task), the inside time measures our own work.
uint32_t tick_count_window;
uint32_t max_gap_us_window;
uint32_t max_tick_us_window;
uint32_t max_update_us_window;
uint32_t max_sysclocks_window;
uint32_t last_tick_exit_us;
bool tick_exit_valid;

// Fixed busy loop timed once per diag window: if its duration grows the
// way GPU_Update's does, the CPU is being stolen ambiently (interrupt
// load) rather than GPU_Update doing more work.
uint32_t calibration_us()
{
    uint32_t t0 = time_us_32();
    for (volatile uint32_t i = 0; i < 100000u; ++i) {
    }
    return time_us_32() - t0;
}

#endif

GCCOLOR makecol(uint8_t r, uint8_t g, uint8_t b)
{
    return RGB(r, g, b);
}

/* ---- core 1: ISA trap trampolines (RAM-resident) -------------------------- */

bool __time_critical_func(psx_io_read)(uint16_t port, uint8_t *data)
{
    return dtl::io_read(port, data);
}

void __time_critical_func(psx_io_write)(uint16_t port, uint8_t data)
{
    dtl::io_write(port, data);
}

/* ---- legacy vsync IRQ line (optional hardware) ----------------------------- */

void drive_irq_line()
{
#if PICOGRAPH_DTLH201A_IRQ_GPIO >= 0
    gpio_put((uint)PICOGRAPH_DTLH201A_IRQ_GPIO,
             dtl::state.legacy_armed && dtl::state.legacy_pending);
#endif
}

// Invoked from tusb_libdlo whenever a bulk write waits on the wire: a
// full-frame upload holds core 0 for hundreds of milliseconds at full-speed
// USB rates, and the host keeps streaming the whole time. Keep consuming
// the command ring, keep the GPUREAD prefetch topped up, and keep the
// GPUSTAT shadow fresh. GPU time must progress here as well: servicing
// only the ring stops drawing once DrawTimeAvail becomes negative.
// No DisplayLink work happens here (draining runs the rasterizer, which
// only touches VRAM).
volatile bool in_bus_service_hook;
bool scanout_active;
bool scanout_atomic;
bool scanout_invalidated;
bool display_was_off;
uint32_t scanout_service_us;
void advance_timestamp();

void debug_publish()
{
#if PICOGRAPH_PSX_DEBUG
    static uint32_t last_publish_us;
    uint32_t now = time_us_32();
    if (now - last_publish_us < 10000u) return;
    last_publish_us = now;
    PSX_DBG_INC(snapshot_seq);
    __mem_fence_release();
    PSX_DBG_SET(snapshot_us, now);
    PSX_DBG_SET(cmd_head, dtl::state.cmd_head);
    PSX_DBG_SET(cmd_tail, dtl::state.cmd_tail);
    PSX_DBG_SET(cmd_dropped, dtl::state.cmd_dropped);
    PSX_DBG_SET(read_timeouts, dtl::state.gpuread_timeouts);
    PSX_DBG_SET(prefetch_head, dtl::state.prefetch_head);
    PSX_DBG_SET(prefetch_tail, dtl::state.prefetch_tail);
    PSX_DBG_SET(gpustat, dtl::state.gpustat_shadow);
    PSX_DBG_SET(gpuread, dtl::state.gpuread_static);
    PSX_DBG_SET(incmd, GPU.InCmd);
    PSX_DBG_SET(command, GPU.InCmd_CC);
    PSX_DBG_SET(draw_time, GPU.DrawTimeAvail);
    PSX_DBG_SET(gpu_fifo, GPU_DebugFifoCount());
    PSX_DBG_SET(display_mode, GPU.DisplayMode);
    PSX_DBG_SET(display_off, GPU.DisplayOff);
    PSX_DBG_SET(display_x, GPU.DisplayFB_XStart);
    PSX_DBG_SET(display_y, GPU.DisplayFB_YStart);
    picograph_psx_debug.clip[0] = GPU.ClipX0;
    picograph_psx_debug.clip[1] = GPU.ClipY0;
    picograph_psx_debug.clip[2] = GPU.ClipX1;
    picograph_psx_debug.clip[3] = GPU.ClipY1;
    picograph_psx_debug.transfer[0] = GPU.FBRW_X;
    picograph_psx_debug.transfer[1] = GPU.FBRW_Y;
    picograph_psx_debug.transfer[2] = GPU.FBRW_W;
    picograph_psx_debug.transfer[3] = GPU.FBRW_H;
    picograph_psx_debug.transfer[4] = GPU.FBRW_CurX;
    picograph_psx_debug.transfer[5] = GPU.FBRW_CurY;
    PSX_DBG_SET(frames, frame_boundaries);
    PSX_DBG_SET(lines, lines_rendered);
    PSX_DBG_SET(gc_ready, display.initialized && display.pages_ready);
    __mem_fence_release();
    PSX_DBG_INC(snapshot_seq);
#endif
}

void bus_service_hook()
{
    if (in_bus_service_hook) {
        return;
    }
    in_bus_service_hook = true;
    PSX_DBG_INC(service_calls);
    // Timing and vblank continue even when scanout has spent its drawing
    // budget. Timestamp advancement no longer drains the command ring.
    advance_timestamp();
    // Share one drawing budget across the entire upload, not one per
    // scanline/USB callback. A primitive is indivisible, so it may exceed
    // the budget once. Bulk image transfers must still flow when the host
    // streams without polling; drain under pressure before the ring fills.
    bool urgent = dtl::state.cmd_head - dtl::state.cmd_tail >= dtl::kCmdRingSize / 2u ||
                  GPU.InCmd == INCMD_FBREAD || GPU.InCmd == INCMD_FBWRITE;
    if (!scanout_active || (!scanout_atomic && scanout_service_us < 2000u) || urgent) {
        uint32_t start = time_us_32();
        uint32_t tail = dtl::state.cmd_tail;
        dtl::service(1000u);
        // Emergency draining takes priority over display coherence. An
        // interrupted capture must never become the new visible page.
        if (scanout_active && scanout_atomic && dtl::state.cmd_tail != tail)
            scanout_invalidated = true;
        if (scanout_active) scanout_service_us += time_us_32() - start;
    }
    dtl::fill_prefetch();
    dtl::refresh_shadows();
    drive_irq_line();
#if PICOGRAPH_PSX_DEBUG
    debug_publish();
#endif
    in_bus_service_hook = false;
}

/* ---- core 0: scanout ------------------------------------------------------ */

void render_display_line(const dtl::DisplayGeometry &geom, unsigned line)
{
    dtl::decode_display_line(geom, line, (uint32_t *)line_buffer,
                             [](uint8_t r, uint8_t g, uint8_t b) -> uint32_t {
                                 return (uint32_t)RGB(r, g, b);
                             });
}

void frame_out(RenderContext *ctx)
{
    dtl::DisplayGeometry geom = dtl::display_geometry();

    // Display disable is an output control, not black framebuffer damage.
    // Preserve the device bitmap and PSX dirty rows throughout the redraw;
    // only unblank after its completed replacement reaches the device.
    if (geom.off) {
        display_was_off = true;
        if (ctx) GCDisplayLinkSetBlankFor(ctx->pGC, GCTRUE);
        return;
    }
    bool resume_display = display_was_off || dtl::state.display_redraw_pending;
    if (resume_display &&
        ((dtl::state.display_redraw_pending &&
          (int32_t)(dtl::state.cmd_tail - dtl::state.display_fence) < 0) ||
         !(GPU_Read(dtl::state.ts, 4) & dtl::kStatBit26))) {
        return;
    }
    uint32_t display_epoch = dtl::state.display_epoch;
    bool vram_dirty = false;
    for (uint32_t word : pg_vram_row_dirty) vram_dirty |= word != 0;
    if (resume_display && ctx && last_geom_valid && geom == last_geom &&
        !vram_dirty && !display.content_dirty_pending() &&
        !display.full_render_dirty_pending() && display.pages_ready &&
        display.page_is_current(display.visible_page)) {
        // An off/on pair with no drawing changes only the output register.
        if (GCDisplayLinkSetBlankFor(ctx->pGC, GCFALSE) &&
            display_epoch == dtl::state.display_epoch && !GPU.DisplayOff) {
            dtl::state.display_redraw_pending = false;
            display_was_off = false;
        }
        return;
    }
    if (resume_display) {
        // Every dirty row of this transaction must reach the hidden page
        // before flipping it. The normal 96-row partial update is not a
        // complete replacement for an image rebuilt while disabled.
        next_render_line = 0;
        display.request_dirty();
    }

    if (!last_geom_valid || geom != last_geom) {
        last_geom = geom;
        last_geom_valid = true;
        next_render_line = 0;
        display.request_dirty();
        printf("dtlh201a: display %ux%u%s%s%s fb=(%u,%u) h=%u-%u v=%u-%u\n",
               geom.width, geom.height,
               geom.interlaced ? "i" : "p",
               geom.rgb24 ? " rgb24" : "",
               geom.off ? " off" : "",
               geom.fbx, geom.fby,
               geom.hstart, geom.hend, geom.vstart, geom.vend);
    }

    unsigned vres = geom.height;
    unsigned hres = geom.width ? geom.width : 1u;
    if (vres == 0) {
        // Publish a black raster through the normal page machinery. A
        // zero-height publication cannot replace the previous image.
        geom.off = true;
        geom.scale = 1;
        vres = 1;
    }

    // VRAM rows dirtied by drawing since the last frame -> display lines.
    if (!display.full_render_dirty_pending()) {
        for (unsigned word = 0; word < 512u / 32u; ++word) {
            uint32_t bits = pg_vram_row_dirty[word];
            while (bits) {
                unsigned bit = (unsigned)__builtin_ctz(bits);
                bits &= bits - 1u;
                unsigned row = word * 32u + bit;
                unsigned rel = (row - geom.fby) & 511u;
                if (rel < vres) {
                    display.mark_line_range_dirty(rel, rel + 1u);
                }
            }
        }
    }
    memset(pg_vram_row_dirty, 0, sizeof(pg_vram_row_dirty));

    unsigned canvas_w;
    unsigned canvas_h;
    scanout::canvas_size(&canvas_w, &canvas_h,
                         PICOGRAPH_DISPLAYLINK_WIDTH,
                         PICOGRAPH_DISPLAYLINK_HEIGHT);
    display.publish_frame(0,
                          hres,
                          std::min<unsigned>(vres * geom.scale, kMaxDisplayLines),
                          geom.scale,
                          canvas_w,
                          canvas_h);

    if (!ctx) {
        return;
    }

    scanout_active = true;
    scanout_atomic = resume_display;
    scanout_invalidated = false;
    scanout_service_us = 0;
#if PICOGRAPH_PSX_DEBUG
    uint32_t scanout_start = time_us_32();
#endif

    // Partial (dirty-line) renders are capped so one frame boundary never
    // occupies core 0 long enough to starve the command drain; leftover
    // lines keep their dirty versions and re-arm the next frame. Resume
    // at the next row so newly dirtied top rows cannot starve the bottom.
    // Full renders run to completion (a partial full frame would be dropped by
    // drop_partial_full_frames and start over forever).
    unsigned line_budget = display.render_full_frame ? vres : 96u;
    unsigned first_line = display.render_full_frame ? 0u : next_render_line % vres;
    bool out_of_budget = false;
    bool cancelled = false;
    for (unsigned n = 0; n < vres; ++n) {
        unsigned y = (first_line + n) % vres;
        if (display.render_frame) {
            display.ensure_draw_page_ready_for_partial(ctx);
        }
        if (display.should_skip_line(y)) {
            continue;
        }
        if (line_budget == 0) {
            next_render_line = y;
            out_of_budget = true;
            break;
        }
        --line_budget;
        uint32_t version = display.line_dirty_version(y);
        render_display_line(geom, y);
        display.draw_line(ctx, y, y * geom.scale, geom.scale, hres, version);
        next_render_line = (y + 1u) % vres;
#if PICOGRAPH_PSX_DEBUG
        ++lines_rendered;
#endif
        // The idle hook covers USB waits; this covers the CPU-side work
        // between them so a streaming host never waits a whole render.
        bus_service_hook();
        if (scanout_invalidated || GPU.DisplayOff ||
            dtl::state.display_epoch != display_epoch) {
            cancelled = true;
            break;
        }
        if (!display.render_full_frame &&
            dtl::state.cmd_head - dtl::state.cmd_tail > dtl::kCmdRingSize / 4u) {
            out_of_budget = true;
            break;
        }
    }
    if (out_of_budget) {
        display.set_content_dirty();
    }
    // GC end-access can wait on USB and run the service hook too. Finish
    // that flush before the final validity check and device page flip.
    display.end_access(ctx);
    cancelled |= scanout_invalidated || GPU.DisplayOff ||
                 dtl::state.display_epoch != display_epoch;
    if (cancelled) {
        display.discard_frame(ctx);
        display_was_off = true;
        scanout_active = false;
        scanout_atomic = false;
        return;
    }
#if PICOGRAPH_PSX_DEBUG
    uint32_t generation = display.content_generation;
#endif
    display.queue_frame(ctx, resume_display);
#if PICOGRAPH_PSX_DEBUG
    if (display.content_generation != generation) PSX_DBG_INC(presentations);
    PSX_DBG_INC(scanouts);
    uint32_t scanout_us = time_us_32() - scanout_start;
    picograph_psx_debug.scanout_us[0] += scanout_us;
    if (scanout_us > picograph_psx_debug.scanout_max_us[0])
        PSX_DBG_SET(scanout_max_us, scanout_us);
#endif
    scanout_active = false;
    scanout_atomic = false;
    if (display_epoch == dtl::state.display_epoch &&
        display.pages_ready && display.page_is_current(display.visible_page)) {
        if (GCDisplayLinkSetBlankFor(ctx->pGC, GCFALSE) &&
            display_epoch == dtl::state.display_epoch && !GPU.DisplayOff) {
            dtl::state.display_redraw_pending = false;
            display_was_off = false;
        }
    }
}

/* ---- core 0: tick ---------------------------------------------------------- */

void advance_timestamp()
{
    uint32_t now = time_us_32();
    if (!time_started) {
        time_started = true;
        last_time_us = now;
        return;
    }
    uint32_t dt = now - last_time_us;
    last_time_us = now;
    ts_accum_us += (uint64_t)dt * kPsxClocksPer10kUs;
    uint64_t advance = ts_accum_us / 10000u;
    ts_accum_us -= (uint64_t)advance * 10000u;
    // GPU_Update returns its next scanline-phase deadline. Honor those
    // deadlines even after a long tick/USB gap, acknowledging each frame
    // before another boundary can be crossed. Do not drain here: catching
    // up elapsed scanlines must not dispatch hundreds of drawing quanta.
    int32_t next_event = GPU_Update(dtl::state.ts);
    while (advance != 0) {
        uint32_t step = (uint32_t)std::min<uint64_t>(advance, (uint32_t)(next_event - dtl::state.ts));
        dtl::state.ts += (int32_t)step;
        advance -= step;
#if PICOGRAPH_PSX_DEBUG && PICOGRAPH_LOGGING
        if (step > max_sysclocks_window) {
            max_sysclocks_window = step;
        }
        uint32_t update_start_us = time_us_32();
#endif
        next_event = GPU_Update(dtl::state.ts);
#if PICOGRAPH_PSX_DEBUG && PICOGRAPH_LOGGING
        uint32_t update_us = time_us_32() - update_start_us;
        if (update_us > max_update_us_window) {
            max_update_us_window = update_us;
        }
#endif
        if (GPU.sl_zero_reached) {
#if PICOGRAPH_PSX_DEBUG
            ++frame_boundaries;
#endif
            frame_pending = true;
            next_event -= dtl::state.ts;
            GPU_ResetTS();
            dtl::state.ts = 0;
            GPU_StartFrame(&gpu_espec);
        }
    }
}

void tick()
{
    PSX_DBG_INC(ticks);
    PGC pGC = GCDisplay();
    RenderContext ctx = {pGC, false, false};
    RenderContext *pctx =
        (pGC && pGC->bitmap.handle && GCWidth(pGC) > 0 && GCHeight(pGC) > 0) ? &ctx : nullptr;

#if PICOGRAPH_PSX_DEBUG && PICOGRAPH_LOGGING
    uint32_t tick_enter_us = time_us_32();
    if (tick_exit_valid) {
        uint32_t gap = tick_enter_us - last_tick_exit_us;
        if (gap > max_gap_us_window) {
            max_gap_us_window = gap;
        }
    }
    ++tick_count_window;
#endif

    bus_service_hook();

    if (frame_pending) {
        // Rendering is deferred while a StoreImage drains (the host is
        // polling GPUREAD against the prefetch ring) or while the command
        // backlog is deep — core 0's latency is what the ISA side is
        // waiting on in both cases.
        bool defer = (GPU.InCmd == INCMD_FBREAD) ||
                     (dtl::state.cmd_head - dtl::state.cmd_tail > dtl::kCmdRingSize / 8u);
        if (defer) {
#if PICOGRAPH_PSX_DEBUG
            ++frames_deferred;
#endif
        } else {
            frame_pending = false;
            frame_out(pctx);
        }
    }

    dtl::drain_cmd_ring();
    dtl::fill_prefetch();
    dtl::refresh_shadows();
    drive_irq_line();

#if PICOGRAPH_PSX_DEBUG && PICOGRAPH_LOGGING
    // Periodic bring-up status: one line every ~2 s summarizing the state
    // a stuck screen or dropped words would implicate.
    static uint32_t next_diag_us;
    uint32_t now_us = time_us_32();
    if ((int32_t)(now_us - next_diag_us) >= 0) {
        next_diag_us = now_us + 2000000u;
        printf("dtlh201a: frames=%lu def=%lu lines=%lu ring=%lu drops=%lu rdto=%lu stray=%lu "
               "incmd=%02x cc=%02x dta=%ld vram[160,100]=%04x gc=%d init=%d pages=%d\n",
               (unsigned long)frame_boundaries,
               (unsigned long)frames_deferred,
               (unsigned long)lines_rendered,
               (unsigned long)(dtl::state.cmd_head - dtl::state.cmd_tail),
               (unsigned long)dtl::state.cmd_dropped,
               (unsigned long)dtl::state.gpuread_timeouts,
               (unsigned long)dtl::state.stray_io,
               (unsigned)GPU.InCmd,
               (unsigned)GPU.InCmd_CC,
               (long)GPU.DrawTimeAvail,
               pg_vram_read16((100u << 10) | 160u),
               pctx != nullptr,
               (int)display.initialized,
               (int)display.pages_ready);

        // Wedge forensics: if the parser sits mid-command across two diag
        // windows with the ring drained, dump the last words fed — the
        // exact stream that caused it (oldest first; '*' marks GP1).
        static uint8_t prev_diag_incmd;
        static bool trace_dumped;
        uint8_t incmd_now = GPU.InCmd;
        if (incmd_now == INCMD_NONE) {
            trace_dumped = false;
        } else if (incmd_now == prev_diag_incmd && !trace_dumped &&
                   dtl::state.cmd_head == dtl::state.cmd_tail) {
            trace_dumped = true;
            uint32_t n = dtl::state.trace_idx < dtl::kTraceSize
                             ? dtl::state.trace_idx
                             : dtl::kTraceSize;
            printf("dtlh201a: parser wedged (incmd=%02x cc=%02x), last %lu words:\n",
                   (unsigned)incmd_now, (unsigned)GPU.InCmd_CC, (unsigned long)n);
            for (uint32_t i = 0; i < n; ++i) {
                uint64_t e = dtl::state.trace[(dtl::state.trace_idx - n + i) &
                                              (dtl::kTraceSize - 1u)];
                printf("%08lx%s%s", (unsigned long)(uint32_t)e,
                       (e & dtl::kCmdGp1Flag) ? "*" : " ",
                       ((i & 7u) == 7u || i + 1u == n) ? "\n" : " ");
            }
        }
        prev_diag_incmd = incmd_now;
        printf("dtlh201a: ticks=%lu maxgap=%luus maxtick=%luus maxupd=%luus maxsys=%lu cal=%luus\n",
               (unsigned long)tick_count_window,
               (unsigned long)max_gap_us_window,
               (unsigned long)max_tick_us_window,
               (unsigned long)max_update_us_window,
               (unsigned long)max_sysclocks_window,
               (unsigned long)calibration_us());
        tick_count_window = 0;
        max_gap_us_window = 0;
        max_tick_us_window = 0;
        max_update_us_window = 0;
        max_sysclocks_window = 0;
    }
#endif

    if (ctx.access_open) {
        display.end_access(&ctx);
    }
    display.present_pending(pGC);

#if PICOGRAPH_PSX_DEBUG && PICOGRAPH_LOGGING
    uint32_t tick_exit_us = time_us_32();
    uint32_t tick_us = tick_exit_us - tick_enter_us;
    if (tick_us > max_tick_us_window) {
        max_tick_us_window = tick_us;
    }
    last_tick_exit_us = tick_exit_us;
    tick_exit_valid = true;
#endif
}

void init()
{
    if (!psram_available()) {
        printf("dtlh201a: PSRAM unavailable; VRAM tier cannot start\n");
    }
    pg_vram_tier_init();

    display.reset(kMaxLineWidth, kMaxDisplayLines, line_buffer, "dtlh201a");

    gpu_surface.pixels = surface_pixels;
    gpu_surface.w = kMaxLineWidth;
    gpu_surface.h = kSurfaceRows;
    gpu_surface.pitchinpix = kMaxLineWidth;
    memset(&gpu_espec, 0, sizeof(gpu_espec));
    gpu_espec.surface = &gpu_surface;
    gpu_espec.LineWidths = surface_line_widths;

    // Minimal visible readout window (the module scans out of VRAM
    // itself), native resolution.
    if (!GPU_Init(PICOGRAPH_DTLH201A_PAL != 0, 0, 0, 0)) {
        printf("dtlh201a: GPU_Init failed\n");
        return;
    }
    GPU_Power();
    GPU_StartFrame(&gpu_espec);
#if PICOGRAPH_PSX_BENCHMARK
    picograph_psx_run_benchmark();
    GPU_Power();
    GPU_StartFrame(&gpu_espec);
#endif

    // GPUSTAT bit-31 extrapolation period (see dtlh201a_bridge.h).
    dtl::state.line_period_ns = PICOGRAPH_DTLH201A_PAL ? 64000u : 63556u;

#if PICOGRAPH_DTLH201A_IRQ_GPIO >= 0
    gpio_init((uint)PICOGRAPH_DTLH201A_IRQ_GPIO);
    gpio_set_dir((uint)PICOGRAPH_DTLH201A_IRQ_GPIO, GPIO_OUT);
    gpio_put((uint)PICOGRAPH_DTLH201A_IRQ_GPIO, 0);
    printf("dtlh201a: legacy vsync IRQ on GPIO %d\n", PICOGRAPH_DTLH201A_IRQ_GPIO);
#endif

    // Keep the ISA side serviced while DisplayLink bulk writes wait on the
    // wire (tusb_libdlo invokes this during dlo_usb_wait_idle).
    dlo_usb_set_idle_callback(&bus_service_hook);

    // StratixPSX boot triangle, queued through the same ring host words
    // take; it stays on screen until the host starts issuing commands.
    for (uint32_t word : kDtlh201aBootGp1) {
        dtl::cmd_push(word, true);
    }
    for (uint32_t word : kDtlh201aBootGp0) {
        dtl::cmd_push(word, false);
    }

    dtl::state.ts = 0;
    dtl::refresh_shadows();
    printf("dtlh201a: PSX GPU at 0x%03x, %uKB VRAM cache, %uMB PSRAM%s\n",
           kIoBase,
           (unsigned)PICOGRAPH_DTLH201A_CACHE_KB,
           psram_size_mb(),
           PICOGRAPH_DTLH201A_PAL ? ", PAL" : "");
}

const IoTrap io_traps[] = {
    // Low ten bits select the shared dispatch bucket. The callbacks
    // qualify the complete port, so no other alias responds.
    {kIoBase & 0x3ffu, kIoSize, true, psx_io_read, psx_io_write},
};

const Module module = {
    "dtlh201a-displaylink",
    io_traps,
    sizeof(io_traps) / sizeof(io_traps[0]),
    nullptr,
    0,
    nullptr,
    0,
    nullptr,
    0,
    init,
    tick,
};

}  // namespace

const Module &dtlh201a_module()
{
    return module;
}

}  // namespace picograph

/* ---- hooks the vendored GPU calls into the module ------------------------- */

extern "C" {

void IRQ_Assert(int which, bool asserted)
{
    if (which == IRQ_VBLANK) {
        static bool prev_vblank;
        if (asserted && !prev_vblank) {
            dtl::state.vbl_latch = 1;
            if (dtl::state.legacy_armed) {
                dtl::state.legacy_pending = 1;
            }
            dtl::state.parity_anchor_us = time_us_32();
#if PICOGRAPH_PSX_DEBUG
            picograph::vblank_edges = picograph::vblank_edges + 1u;
#endif
        }
        prev_vblank = asserted;
    }
    // IRQ_GPU (GP0(1F)) is visible to the host as GPUSTAT bit 24, which
    // the GPU model maintains itself.
    (void)which;
    (void)asserted;
}

void PSX_SetEventNT(const int type, const int32_t next_timestamp)
{
    // advance_timestamp uses GPU_Update's returned deadline directly.
    (void)type;
    (void)next_timestamp;
}

void PSX_RequestMLExit(void)
{
}

}  // extern "C"
