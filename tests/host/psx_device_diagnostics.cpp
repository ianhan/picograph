// Display and timing regressions, separate from the legacy host suite.
// The runner extracts the production device functions without changing them
// and links the real DloDirtyDisplay, bridge, Beetle GPU, and VRAM tier.
// Only PSRAM, the clock, and the GC/DisplayLink transport are simulated.
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "modules/dlodirty.h"
#include "gpu.h"

static uint8_t fake_psram[1024 * 1024];
static uint32_t fake_now_us;
static void __mem_fence_release() {}
static uint32_t time_us_32() { return fake_now_us; }
static bool expensive_rectangles;
static void timed_gpu_write(int32_t timestamp, uint32_t address, uint32_t value)
{
    GPU_Write(timestamp, address, value);
    // Model the measured indivisible 33ms rectangle. The real GPU still
    // executes and produces the pixels; only elapsed CPU time is injected.
    if (expensive_rectangles && address == 0 && value == 0x00f00140u)
        fake_now_us += 33000;
}
#define GPU_Write timed_gpu_write
#define DTL_BRIDGE_TIME_US() time_us_32()
#include "modules/psx/dtlh201a_bridge.h"
#undef GPU_Write
#if PICOGRAPH_PSX_DEBUG
extern "C" { PsxDebug picograph_psx_debug = {}; }
#endif

extern "C" {
void pg_test_psram_read(uint32_t address, uint8_t *data, unsigned length)
{
    assert(address + length <= sizeof(fake_psram));
    std::memcpy(data, fake_psram + address, length);
}
void pg_test_psram_write(uint32_t address, const uint8_t *data, unsigned length)
{
    assert(address + length <= sizeof(fake_psram));
    std::memcpy(fake_psram + address, data, length);
}
void IRQ_Assert(int, bool) {}
void PSX_SetEventNT(int, int32_t) {}
void PSX_RequestMLExit() {}
}

// Recording transport: device bases use the real 16bpp byte layout;
// colors are retained as RGBX8 so comparisons do not depend on USB packing.
static constexpr unsigned panel_width = 640;
static constexpr unsigned panel_height = 480;
static constexpr unsigned frame_bytes = panel_width * panel_height * 2;
static std::vector<GCCOLOR> panel(3 * panel_width * panel_height);
static unsigned presented_base;
static unsigned transport_writes;
static bool panel_blanked;
static unsigned blank_commands;
static void (*transport_idle)();
static void (*transport_end)();
static GCCOLOR *device_pixel(GC *gc, long x, long y)
{
    assert(x >= 0 && y >= 0 && x < gc->bitmap.width && y < gc->bitmap.height);
    unsigned index = gc->bitmap.deviceBase / 2 + y * panel_width + x;
    assert(index < panel.size());
    return &panel[index];
}
static GCCOLOR visible_pixel(unsigned x, unsigned y)
{
    return panel[presented_base / 2 + y * panel_width + x];
}

extern "C" {
GCBOOL GCDisplayLinkSetBlankFor(GC *, GCBOOL blank)
{
    if (panel_blanked != bool(blank)) ++blank_commands;
    panel_blanked = blank;
    return GCTRUE;
}
long GCWidth(GC *gc) { return gc->bitmap.width; }
long GCHeight(GC *gc) { return gc->bitmap.height; }
unsigned long GCDeviceFrameBytes(GC *) { return frame_bytes; }
unsigned long GCDeviceBase(GC *gc) { return gc->bitmap.deviceBase; }
void GCSetDeviceBase(GC *gc, unsigned long base) { gc->bitmap.deviceBase = base; }
GCBOOL GCPresentDeviceBase(GC *, unsigned long base)
{
    presented_base = base;
    return GCTRUE;
}
GCBOOL GCPresentDeviceDrawBase(GC *gc)
{
    return GCPresentDeviceBase(gc, gc->bitmap.deviceBase);
}
unsigned long GCDisplayLinkDeviceMemoryFor(GC *) { return frame_bytes * 3; }
GCBOOL GCDisplayLinkPickModeFor(GC *, unsigned, unsigned, unsigned *, unsigned *, unsigned *)
{
    return GCFALSE;
}
GCBOOL GCDisplayLinkSetModeFor(GC *, unsigned, unsigned, unsigned) { return GCFALSE; }
void GCPBeginAccess(GC *) {}
void GCPEndAccess(GC *) { if (transport_end) transport_end(); }
void GCSetOffset(GC *gc, long x, long y) { gc->offsetX = x; gc->offsetY = y; }
void GCDelete(GC *) {}
GCBOOL GCCreateWithDeviceMemory(GC *source, long width, long height, GC *out)
{
    *out = *source;
    out->bitmap.width = width;
    out->bitmap.height = height;
    out->bitmap.disposition = GCDeviceMemory;
    return GCTRUE;
}
GCBOOL GCCreateWithPreallocatedMemory(GC *source, long width, long height,
                                     GCCOLOR *pixels, GC *out)
{
    GCCreateWithDeviceMemory(source, width, height, out);
    out->bitmap.disposition = GCSystemMemoryPreAllocated;
    out->bitmap.prgBits = pixels;
    return GCTRUE;
}
void GCFastFill(GC *gc, long x, long y, long width, long height, GCCOLOR color)
{
    ++transport_writes;
    for (long row = y; row < y + height; ++row)
        for (long col = x; col < x + width; ++col)
            *device_pixel(gc, col, row) = color;
    if (transport_idle) transport_idle();
}
void GCCopyBits2(GC *dest, GC *source, GCRECT *rect, GCPOINT *point)
{
    ++transport_writes;
    const long width = rect->right - rect->left;
    const long height = rect->bottom - rect->top;
    std::vector<GCCOLOR> copy(width * height);
    for (long y = 0; y < height; ++y) {
        for (long x = 0; x < width; ++x) {
            if (source->bitmap.disposition == GCSystemMemoryPreAllocated)
                copy[y * width + x] = source->bitmap.prgBits[
                    (rect->top + y) * source->bitmap.width + rect->left + x];
            else
                copy[y * width + x] = *device_pixel(source, rect->left + x, rect->top + y);
        }
    }
    for (long y = 0; y < height; ++y)
        for (long x = 0; x < width; ++x)
            *device_pixel(dest, point->x + x, point->y + y) = copy[y * width + x];
    if (transport_idle) transport_idle();
}
}

static uint32_t surface_pixels[1024 * 4];
static int32_t line_widths[576];
static MDFN_Surface surface;
static EmulateSpecStruct espec;

namespace picograph {
namespace scanout {
// The panel is fixed at the production default dimensions in this harness.
void canvas_size(unsigned *width, unsigned *height, unsigned w, unsigned h)
{
    *width = w;
    *height = h;
}
}
static constexpr unsigned kMaxDisplayLines = 512;
static constexpr uint64_t kPsxClocksPer10kUs = 338688;
static DloDirtyDisplay display;
static GCCOLOR line_buffer[1024];
static dtl::DisplayGeometry last_geom;
static bool last_geom_valid;
static unsigned next_render_line;
static unsigned lines_rendered;
static uint32_t last_time_us;
static uint64_t ts_accum_us;
static bool time_started;
static bool frame_pending;
static uint32_t frame_boundaries, max_sysclocks_window, max_update_us_window;
static volatile bool in_bus_service_hook;
static bool scanout_active;
static bool scanout_atomic;
static bool scanout_invalidated;
static bool display_was_off;
static uint32_t scanout_service_us;
static auto &gpu_espec = espec;
static void drive_irq_line() {}
using RenderContext = DloDirtyDisplay::RenderContext;

// Generated with #line references to the actual production source.
#include "psx_device_functions.inc"
}

static void gpu_init()
{
    pg_vram_tier_init();
    surface.pixels = surface_pixels;
    surface.w = 1024;
    surface.h = 4;
    surface.pitchinpix = 1024;
    espec.surface = &surface;
    espec.LineWidths = line_widths;
    assert(GPU_Init(false, 0, 0, 0));
    GPU_Power();
    GPU_StartFrame(&espec);
}

static void set_screen_color(uint16_t value)
{
    for (unsigned y = 0; y < 240; ++y)
        for (unsigned x = 0; x < 320; ++x)
            pg_vram_write16((y << 10) | x, value);
}

int main(int argc, char **argv)
{
    static_assert(sizeof(GCCOLOR) == sizeof(uint32_t), "Match the RP2350 GC pixel ABI");
    gpu_init();
    if (argc == 2 && std::strcmp(argv[1], "--long-tick") == 0) {
        // Compare long host gaps with short ones, including PAL/interlace
        // and timer wraparound. All GPU frame acknowledgments are done by
        // the extracted production scheduler, with debug assertions on.
        for (uint32_t mode : {0u, 8u, 0x24u, 0x2cu}) {
            uint64_t expected[7] = {};
            for (unsigned step_us : {50u, 20000u, 50000u, 200000u}) {
                GPU_Power();
                GPU_Write(0, 4, 0x08000000u | mode);
                GPU_StartFrame(&espec);
                dtl::state.ts = 0;
                fake_now_us = UINT32_MAX - 10000u;
                picograph::time_started = false;
                picograph::ts_accum_us = 0;
                picograph::frame_boundaries = 0;
                picograph::advance_timestamp();
                for (unsigned elapsed = 0; elapsed < 200000; elapsed += step_us) {
                    fake_now_us += step_us;
                    picograph::advance_timestamp();
                    assert(!GPU.sl_zero_reached);
                }
                uint64_t actual[] = {GPU.scanline, (uint64_t)GPU.LinePhase,
                    (uint64_t)GPU.LineClockCounter, GPU.GPUClockCounter,
                    GPU.field, picograph::frame_boundaries, (uint64_t)dtl::state.ts};
#if PICOGRAPH_PSX_DEBUG
                assert(picograph::frame_boundaries >= 9);
#endif
                if (step_us == 50)
                    std::copy(std::begin(actual), std::end(actual), expected);
                else
                    assert(std::equal(std::begin(actual), std::end(actual), expected));
            }
        }
        std::puts("Long-tick timing: PASS (50 us == 20/50/200 ms, NTSC/PAL/interlace/timer wrap)");
        return 0;
    }

    GC gc = {};
    gc.bitmap.width = panel_width;
    gc.bitmap.height = panel_height;
    gc.bitmap.handle = 1;
    gc.bitmap.disposition = GCDeviceMemory;
    picograph::RenderContext ctx = {&gc, false, false};
    picograph::display.reset(1024, 512, picograph::line_buffer, "diagnostic");
    // Configure through the real GPU GP1 port. 320x240p, display enabled.
    GPU_Write(0, 4, 0x05000000u);
    GPU_Write(0, 4, 0x06C60260u);
    GPU_Write(0, 4, 0x07040010u);
    GPU_Write(0, 4, 0x08000001u);
    GPU_Write(0, 4, 0x03000000u);
    set_screen_color(0x001fu);
    picograph::frame_out(&ctx);
    const GCCOLOR red = RGB(255, 0, 0);
    assert(visible_pixel(0, 0) == red && visible_pixel(0, 478) == red);

    // Captured map-editor redraw: GP1 display off, roughly 0.62s of GP0
    // drawing, then GP1 display on. The external display must retain the
    // completed picture through the bracket, including a cleared VRAM.
    dtl::cmd_push(0x03000001u, true);
    dtl::service();
    assert(GPU.DisplayOff && (GPU_Read(0, 4) & (1u << 23)));
    set_screen_color(0);
    unsigned writes_before_blank = transport_writes;
    for (unsigned step = 0; step < 31; ++step) {
        fake_now_us += 20000;
        picograph::bus_service_hook();
        picograph::frame_out(&ctx);
        assert(visible_pixel(0, 0) == red && visible_pixel(0, 478) == red);
        assert(panel_blanked && transport_writes == writes_before_blank);
    }
    assert(blank_commands == 1);
    set_screen_color(0x03e0);
    dtl::cmd_push(0x03000000u, true);
    dtl::service();
    unsigned redraw_rows = picograph::lines_rendered;
    picograph::frame_out(&ctx);
#if PICOGRAPH_PSX_DEBUG
    assert(picograph::lines_rendered - redraw_rows == 240);
#endif
    assert(visible_pixel(0, 0) == RGB(0, 255, 0));
    assert(visible_pixel(0, 478) == RGB(0, 255, 0));
    assert(!panel_blanked && blank_commands == 2);
    std::puts("Map-editor redraw bracket: PASS (blank op only, preserve bitmap, complete replacement)");

    unsigned toggle_writes = transport_writes;
    dtl::cmd_push(0x03000001u, true);
    dtl::service();
    picograph::frame_out(&ctx);
    dtl::cmd_push(0x03000000u, true);
    dtl::service();
    picograph::frame_out(&ctx);
    assert(!panel_blanked && blank_commands == 4);
    assert(transport_writes == toggle_writes);
    std::puts("Unchanged disable/enable: PASS (two output ops, zero bitmap writes)");

    // The live animation flips between Y=0 and Y=240. If the next flip
    // and reuse/clear of the old front buffer execute inside USB service,
    // a scanout can contain both its old pixels and the new clear.
    for (unsigned y = 240; y < 480; ++y)
        for (unsigned x = 0; x < 320; ++x)
            pg_vram_write16((y << 10) | x, 0x001f);
    dtl::cmd_push(0x0503c000u, true);
    dtl::service();
    dtl::cmd_push(0x05000000u, true);
    dtl::cmd_push(0x02000000u, false);
    dtl::cmd_push(0x00f00000u, false);
    dtl::cmd_push(0x00f00140u, false);
    unsigned saved_tail = dtl::state.cmd_tail;
    transport_idle = [] { picograph::bus_service_hook(); };
    picograph::frame_out(&ctx);
    transport_idle = nullptr;
    assert(dtl::state.cmd_tail == saved_tail);
    assert(visible_pixel(0, 0) == red && visible_pixel(0, 478) == red);
    dtl::service();
    fake_now_us += 20000;
    picograph::bus_service_hook();
    picograph::frame_out(&ctx);
    assert(visible_pixel(0, 0) == RGB(0, 255, 0));
    assert(visible_pixel(0, 478) == RGB(0, 255, 0));
    std::puts("Page-flip capture: PASS (next flip/clear waits until all rows are uploaded)");

    // New, distinguishable contents on every frame. Every row must
    // advance within three 96-row passes, even while all rows stay dirty.
    unsigned last_progress[240] = {};
    for (unsigned i = 1; i <= 12; ++i) {
        unsigned before = picograph::lines_rendered;
        uint16_t color = 0x4000u | i;
        set_screen_color(color);
        picograph::frame_out(&ctx);
        GCCOLOR expected = RGB((i << 3) | (i >> 2), 0, 132);
#if PICOGRAPH_PSX_DEBUG
        assert(picograph::lines_rendered - before <= 96);
#endif
        for (unsigned row = 0; row < 240; ++row) {
            if (visible_pixel(0, row * 2) == expected)
                last_progress[row] = i;
            assert(i - last_progress[row] < 3);
        }
    }
    std::puts("Partial scanout fairness: PASS (every row progresses within three frames)");

    // A degenerate range blanks while enabled. While disabled, even a
    // temporary invalid range must not replace the retained picture.
    for (unsigned off : {0u, 1u}) {
        GCCOLOR held_top = visible_pixel(0, 0);
        GCCOLOR held_bottom = visible_pixel(0, 478);
        GPU_Write(0, 4, 0x07004010u); // Vertical start == end == 16.
        GPU_Write(0, 4, 0x03000000u | off);
        picograph::frame_out(&ctx);
        if (off) {
            assert(visible_pixel(0, 0) == held_top);
            assert(visible_pixel(0, 478) == held_bottom);
        } else {
            for (unsigned y = 0; y < panel_height; ++y)
                for (unsigned x = 0; x < panel_width; ++x)
                    assert(visible_pixel(x, y) == RGB(0, 0, 0));
        }
        GPU_Write(0, 4, 0x07040010u);
        GPU_Write(0, 4, 0x03000000u);
        picograph::frame_out(&ctx);
        assert(visible_pixel(0, 478) != RGB(0, 0, 0));
    }
    std::puts("Zero-height blanking and restoration: PASS");

    // A real frame upload invokes idle service from inside GC transport.
    // Cross many emulated frame boundaries there, without recursively
    // entering rendering or forgetting that another frame is pending.
    unsigned boundaries_before = picograph::frame_boundaries;
    transport_idle = [] {
        static bool inside;
        assert(!inside);
        inside = true;
        fake_now_us += 5000;
        picograph::bus_service_hook();
        inside = false;
    };
    set_screen_color(0x03e0u);
    picograph::display.request_dirty();
    picograph::frame_out(&ctx);
#if PICOGRAPH_PSX_DEBUG
    assert(picograph::frame_boundaries > boundaries_before);
#endif
    assert(picograph::frame_pending && !GPU.sl_zero_reached);
    assert(visible_pixel(0, 0) == RGB(0, 255, 0));
    assert(visible_pixel(0, 478) == RGB(0, 255, 0));
    transport_idle = nullptr;
    std::puts("USB service during frame upload: PASS (no recursive scanout)");

    // A whole queue of expensive clears must not execute inside one
    // scanout. Also verify that advancing time alone cannot drain it.
    GPU_Write(0, 0, 0xe3000000u);
    GPU_Write(0, 0, 0xe403bd3fu);
    GPU_Write(0, 0, 0xe5000000u);
    dtl::state.cmd_head = 0;
    dtl::state.cmd_tail = 0;
    for (unsigned i = 0; i < 64; ++i) {
        dtl::cmd_push(0x6078783cu, false);
        dtl::cmd_push(0, false);
        dtl::cmd_push(0x00f00140u, false);
    }
    fake_now_us += 20000;
    picograph::advance_timestamp();
    assert(dtl::state.cmd_tail == 0);
    expensive_rectangles = true;
    picograph::display.request_dirty();
    unsigned rows_before = picograph::lines_rendered;
    unsigned start = fake_now_us;
    picograph::frame_out(&ctx);
#if PICOGRAPH_PSX_DEBUG
    assert(picograph::lines_rendered - rows_before == 240);
#endif
    assert(fake_now_us - start == 33000);
    assert(dtl::state.cmd_tail == 3);
    assert(!picograph::scanout_active);
    // Budget exhaustion must not block unpaced uploads or StoreImage.
    picograph::scanout_active = true;
    picograph::scanout_service_us = 33000;
    dtl::state.cmd_head = 0;
    dtl::state.cmd_tail = 0;
    GPU_Write(0, 0, 0xa0000000u);
    GPU_Write(0, 0, 0x01ff0000u);
    GPU_Write(0, 0, 0x00010002u);
    // Let the real GPU's draw budget recover if the upload header waited.
    fake_now_us += 20000;
    picograph::advance_timestamp();
    assert(GPU.InCmd == INCMD_FBWRITE);
    dtl::cmd_push(0x12345678u, false);
    picograph::bus_service_hook();
    assert(dtl::state.cmd_tail == 1 && GPU.InCmd == INCMD_NONE);
    assert(pg_vram_read16(511u * 1024u) == 0x5678);
    picograph::scanout_active = false;
    expensive_rectangles = false;
    std::puts("Expensive draw during scanout: PASS (240 rows, one 33ms draw, upload still flows)");

    // GP1 bypass is immediate even when older GP0 is blocked. It must not
    // expose the cleared/unfinished page. Exercise both enable and page
    // flips, including queue counter wrap across the presentation fence.
    for (uint32_t position : {0u, UINT32_MAX - 2u}) {
        for (bool page_flip : {false, true}) {
            assert(dtl::state.cmd_head == dtl::state.cmd_tail);
            dtl::state.cmd_head = position;
            dtl::state.cmd_tail = position;
            if (!page_flip) {
                dtl::cmd_push(0x03000001u, true);
                dtl::service();
                picograph::frame_out(&ctx);
                assert(panel_blanked);
            }
            unsigned y = page_flip ? (GPU.DisplayFB_YStart ^ 240u) : GPU.DisplayFB_YStart;
            dtl::cmd_push(0x02ff0000u, false); // blue fill
            dtl::cmd_push(y << 16, false);
            dtl::cmd_push(0x00f00140u, false);
            dtl::cmd_push(page_flip ? (0x05000000u | (y << 10)) : 0x03000000u, true);
            uint32_t blocked_tail = dtl::state.cmd_tail;
            GPU.DrawTimeAvail = -1;
            dtl::service();
            assert(!GPU.DisplayOff && dtl::state.cmd_tail == blocked_tail);
            unsigned before_writes = transport_writes;
            unsigned before_rows = picograph::lines_rendered;
            picograph::frame_out(&ctx);
            assert(transport_writes == before_writes);
#if PICOGRAPH_PSX_DEBUG
            assert(picograph::lines_rendered == before_rows);
#endif
            if (!page_flip) assert(panel_blanked);
            fake_now_us += 20000;
            picograph::bus_service_hook();
            fake_now_us += 20000;
            picograph::bus_service_hook();
            picograph::frame_out(&ctx);
            assert(dtl::state.cmd_head == dtl::state.cmd_tail);
            assert(!panel_blanked);
            assert(visible_pixel(0, 0) == RGB(0, 0, 255));
            assert(visible_pixel(0, 478) == RGB(0, 0, 255));
        }
    }
    std::puts("GP1 presentation fences: PASS (busy bypass, enable/page flip, counter wrap)");

    // Pressure can override capture protection. A changed source must
    // discard its hidden page even if the emergency happens in the final
    // USB flush, after all row callbacks have finished.
    for (bool final_flush : {false, true}) {
        dtl::cmd_push(0x03000001u, true);
        dtl::service();
        dtl::cmd_push(0x03000000u, true);
        dtl::service();
        unsigned y = GPU.DisplayFB_YStart;
        for (unsigned row = y; row < y + 240; ++row)
            for (unsigned x = 0; x < 320; ++x)
                pg_vram_write16((row << 10) | x, 0x03e0);
        unsigned held_base = presented_base;
        auto flood = [] {
            transport_idle = nullptr;
            transport_end = nullptr;
            dtl::cmd_push(0x02000000u, false); // overwrite capture with black
            dtl::cmd_push(GPU.DisplayFB_YStart << 16, false);
            dtl::cmd_push(0x00f00140u, false);
            for (unsigned i = 0; i < dtl::kCmdRingSize / 2; ++i)
                dtl::cmd_push(0, false);
            picograph::bus_service_hook();
        };
        if (final_flush) transport_end = flood;
        else transport_idle = flood;
        picograph::frame_out(&ctx);
        assert(picograph::scanout_invalidated);
        assert(presented_base == held_base);
        assert(visible_pixel(0, 0) == RGB(0, 0, 255));
        assert(visible_pixel(0, 478) == RGB(0, 0, 255));
        // Drain and recover the invalidated page with a complete new image.
        fake_now_us += 20000;
        picograph::bus_service_hook();
        for (unsigned row = y; row < y + 240; ++row)
            for (unsigned x = 0; x < 320; ++x)
                pg_vram_write16((row << 10) | x, 0x7c00);
        picograph::frame_out(&ctx);
        assert(!picograph::scanout_invalidated);
        assert(visible_pixel(0, 0) == RGB(0, 0, 255));
        assert(visible_pixel(0, 478) == RGB(0, 0, 255));
    }
    std::puts("Interrupted capture: PASS (row service/final flush, retain visible page, recover)");
    return 0;
}
