#include <algorithm>
#include <array>
#include <bitset>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "framework/vram_dirty.h"
#define __time_critical_func(name) name

constexpr unsigned kMaxVgaWidth = 1024, kMaxVgaLines = 1024;
constexpr uint32_t kVgaVramSize = TEST_VRAM_BYTES;
constexpr unsigned kBlocks = kVgaVramSize / 4096;
constexpr int kDirtyUnmapped = -1, kDirtyNoVisibleChange = 0, kDirtyMapped = 1;
using GCCOLOR = uint32_t;

struct DloDirtyDisplay {
    enum Event { check_line, prepare_page, fetch_vram, draw_pixels };
    struct RenderContext { void *pGC; };
    bool frame_valid = true, render_frame = true;
    unsigned source_height = 200, vertical_scale = 1;
    int first_line = 0;
    unsigned full_requests = 0, draws = 0;
    bool pending_content = false, record_order = false, fetch_started = false;
    std::vector<Event> events;
    std::bitset<kMaxVgaLines> lines;
    void request_dirty() { ++full_requests; }
    void mark_line_range_dirty(unsigned first, unsigned end) {
        assert(first < end && end <= lines.size());
        for (unsigned line = first; line < end; ++line) lines.set(line);
        pending_content = true;
    }
    bool should_skip_line(unsigned) {
        if (record_order) {
            events.push_back(check_line);
            // Model the DloDirtyDisplay lifecycle exercised separately by its
            // own tests: checking line state activates pending content before
            // the module decides whether its draw page needs preparation.
            if (pending_content) { render_frame = true; pending_content = false; }
        }
        return false;
    }
    void ensure_draw_page_ready_for_partial(RenderContext *) {
        if (record_order) { assert(render_frame); events.push_back(prepare_page); }
    }
    void queue_frame(RenderContext *) {}
    void draw_line(RenderContext *, unsigned, unsigned, unsigned, unsigned, uint32_t) {
        ++draws;
        if (record_order) events.push_back(draw_pixels);
    }
};
using RenderContext = DloDirtyDisplay::RenderContext;

namespace scanout {
#include "physical_mapping_under_test.h"
template <typename Dev> uint32_t delay_us(Dev *, uint64_t) { return 0; }
template <typename Dev> uint64_t load_dispofftime(Dev *) { return 0; }
template <typename Dev> uint64_t load_dispontime(Dev *) { return 0; }
template <typename Dev> void note_frame_anchor(Dev &) {}
}

namespace cl {
#include "cl_vga_under_test.h"
Vga vga{};
Vga::Cursor hwcursor_frame{};
DloDirtyDisplay display;
// Forward to the real tracker unchanged, while exposing whether the void
// production consumer drained anything for idle/batch assertions below.
struct ObservedDirty : picograph::PhysicalVramDirty<kVgaVramSize> {
    bool consumed = false;
    template <typename Callback> bool consume(Callback &&callback) {
        consumed = picograph::PhysicalVramDirty<kVgaVramSize>::consume(callback);
        return consumed;
    }
} vram_dirty;
GCCOLOR line_buffer[kMaxVgaWidth]{};
uint8_t edatlookup[4][4]{};
int xsize = 640, ysize = 200;
std::bitset<kBlocks> read_blocks;
std::vector<unsigned> touched_blocks;
uint64_t fetches = 0, rendered_lines = 0;

uint8_t vram_load(uint32_t address)
{
    if (display.record_order && !display.fetch_started) {
        display.events.push_back(DloDirtyDisplay::fetch_vram);
        display.fetch_started = true;
    }
    // The production loader applies the physical memory mask after display
    // address remapping, including multi-byte reads crossing that boundary.
    address &= vga.vrammask;
    assert(address < kVgaVramSize);
    unsigned block = address >> 12;
    if (!read_blocks.test(block)) touched_blocks.push_back(block);
    read_blocks.set(block);
    ++fetches;
    return (uint8_t)(address ^ (address >> 8));
}
GCCOLOR makecol(uint8_t r, uint8_t g, uint8_t b) {
    return (uint32_t{r} << 16) | (uint32_t{g} << 8) | b;
}
uint32_t display_line_dirty_version(unsigned) { return 0; }
void vga_draw_text(Vga *) { assert(false && "text layouts must use full fallback"); }
void request_display_dirty() { display.request_dirty(); }
void publish_frame(Vga *) {} // Preserve the test's established display extent.
void refresh_active_palette(Vga *) {}
#include "cl_scanout_under_test.h"

bool consume()
{
    consume_display_vram_dirty();
    return vram_dirty.consumed;
}
}

enum class Mode { planar2, planar4, planar8, packed8, packed15, packed16, packed24 };
const char *mode_name(Mode mode)
{
    return std::array<const char *, 7>{"planar2", "planar4", "planar8", "packed8",
                                      "packed15", "packed16", "packed24"}[(unsigned)mode];
}

// Encode a start address in actual CRTC registers. Its expected physical value
// is supplied independently; the production poller performs the decoding.
void set_start(cl::Vga &dev, uint32_t start, unsigned byte_pan = 0)
{
    assert((start & 3) == 0 && start <= 0x1ffffcu && byte_pan <= 3);
    uint32_t latch = start >> 2;
    dev.crtc[12] = latch >> 8;
    dev.crtc[13] = latch;
    dev.crtc[8] = (dev.crtc[8] & ~0x60u) | (byte_pan << 5);
    dev.crtc[0x1b] = (dev.crtc[0x1b] & ~0x0du) |
        ((latch >> 16) & 1) | ((latch >> 15) & 0x0c);
}

cl::Vga fixture(Mode mode, unsigned width_groups = 40, unsigned row_height = 1,
                unsigned pan = 0, bool doubled_dots = false, bool lowres = false)
{
    cl::Vga dev{};
    dev.hdisp = width_groups;
    dev.gdcreg[6] = 1;
    dev.attr_palette_enable = 1;
    dev.plane_mask = 15;
    dev.crtc[0x17] = 0xe3;
    dev.crtc[9] = row_height - 1;
    dev.rowcount = row_height - 1;
    dev.crtc[0x1b] = 2;
    dev.seqregs[1] = doubled_dots ? 9 : 1;
    dev.attrregs[0x13] = dev.scrollcache = pan;
    dev.lowres = lowres;
    dev.vram_limit = kVgaVramSize;
    dev.vrammask = dev.vram_display_mask = kVgaVramSize - 1;
    dev.split = 2047;
    dev.dispend = 200;
    dev.vsyncstart = 210;
    dev.vtotal = 220;
    if (mode == Mode::planar2) dev.gdcreg[5] = 0x20;
    if (mode == Mode::planar8) dev.gdcreg[5] = 0x40;
    if (mode >= Mode::packed8) {
        dev.seqregs[7] = 1;
        dev.chain4 = 8;
        dev.packed_chain4 = 1;
    }
    if (mode == Mode::packed15) dev.truecolor_bpp = 15;
    if (mode == Mode::packed16) dev.truecolor_bpp = 16;
    if (mode == Mode::packed24) dev.truecolor_bpp = 24;
    // Leave room for panning and entire fetch groups at both pixel clocks.
    unsigned width = cl::current_line_width(&dev);
    unsigned row_bytes = mode <= Mode::planar4 ? (width_groups + 1) * 4 :
        (mode <= Mode::packed8 ? width + 8 : (width + 4) * cl::truecolor_bytes_per_pixel(&dev));
    dev.rowoffset = (row_bytes + 7) / 8;
    return dev;
}

// Run the actual production vsync and vtotal branches to latch CRTC start,
// preset scan row, pixel pan and cursor state, then render a frame with the
// actual production poller and dispatch. Clock/DLO transport alone are stubbed.
void latch_frame()
{
    auto &dev = cl::vga;
    dev.linepos = 1;
    dev.dispon = 0;
    dev.vc = dev.vsyncstart - 1;
    cl::vga_poll(&dev, nullptr);
    dev.linepos = 1;
    dev.vc = dev.vtotal - 1;
    cl::vga_poll(&dev, nullptr);
    dev.displine = cl::display.first_line;
}

uint64_t covered_layouts = 0, rejected_layouts = 0;
std::array<unsigned, 7> mode_coverage{};
void check_coverage(cl::Vga dev, DloDirtyDisplay disp, Mode mode, bool require_valid = false)
{
    cl::vga = dev;
    cl::hwcursor_frame = {};
    cl::display = disp;
    cl::vram_dirty.reset();
    auto layout = cl::current_dirty_layout();
    if (!layout.valid) {
        ++rejected_layouts;
        assert(!require_valid);
        return;
    }
    ++covered_layouts;
    ++mode_coverage[(unsigned)mode];
    std::array<std::bitset<kMaxVgaLines>, kBlocks> marked{};
    for (unsigned block = 0; block < kBlocks; ++block) {
        cl::display.lines.reset();
        scanout::mark_planar_dirty_range(layout, cl::display, block * 4096, (block + 1) * 4096);
        marked[block] = cl::display.lines;
    }
    latch_frame();
    assert(cl::vga.ma == layout.start);
    RenderContext ctx{&cl::display};
    unsigned visible = disp.source_height / disp.vertical_scale;
    for (unsigned line = 0; line < visible && line + (unsigned)disp.first_line < kMaxVgaLines; ++line) {
        assert(cl::vga.linepos == 0 && cl::vga.dispon);
        unsigned output_line = cl::vga.displine;
        cl::read_blocks.reset();
        cl::touched_blocks.clear();
        unsigned old_draws = cl::display.draws;
        cl::vga_poll(&cl::vga, &ctx);
        assert(cl::display.draws == old_draws + 1 && !cl::touched_blocks.empty());
        for (unsigned block : cl::touched_blocks) {
            if (!marked[block][output_line]) {
                std::fprintf(stderr, "unmapped CL read: VRAM=%u mode=%s start=%u pitch=%u "
                    "row_height=%u width=%u pan=%d line=%u block=%u\n", kVgaVramSize,
                    mode_name(mode), layout.start, layout.row_bytes, layout.row_height,
                    cl::current_line_width(&dev), dev.scrollcache, output_line, block);
                std::abort();
            }
        }
        ++cl::rendered_lines;
        cl::vga_poll(&cl::vga, &ctx);
    }
    assert(cl::display.full_requests == 0);
}

void check_fallback(cl::Vga dev, DloDirtyDisplay disp = {})
{
    cl::vga = dev;
    cl::hwcursor_frame = {};
    cl::display = disp;
    cl::vram_dirty.reset();
    assert(!cl::current_dirty_layout().valid);
    cl::vram_dirty.mark(0, 1);
    cl::vram_dirty.mark(8192, 0);
    cl::vram_dirty.mark(kVgaVramSize - 1, 1);
    assert(cl::consume());
    assert(cl::display.full_requests == 1 && cl::display.lines.none());
    assert(!cl::consume()); // Entire batch drained even after the first fallback.
}

void selective_damage()
{
    cl::vga = fixture(Mode::packed8);
    cl::hwcursor_frame = {};
    cl::display = {};
    cl::vram_dirty.reset();
    auto layout = cl::current_dirty_layout();
    assert(layout.valid);
    assert(!cl::consume() && cl::display.full_requests == 0);
    for (unsigned producer : {0u, 1u}) {
        cl::display.lines.reset();
        cl::vram_dirty.mark(4096 + 7, producer);
        assert(cl::consume());
        assert(cl::display.full_requests == 0);
        assert(cl::display.lines.any() && cl::display.lines.count() < layout.visible_lines);
        DloDirtyDisplay expected;
        scanout::mark_planar_dirty_range(layout, expected, 4096, 8192);
        assert(cl::display.lines == expected.lines);
    }
    cl::display.lines.reset();
    cl::vram_dirty.mark(4096, 1); // ISA and core-0 blit damage in one batch.
    cl::vram_dirty.mark(16384, 0);
    cl::vram_dirty.mark(4097, 0); // Same page in both producer banks coalesces.
    assert(cl::consume());
    DloDirtyDisplay expected;
    scanout::mark_planar_dirty_range(layout, expected, 4096, 8192);
    scanout::mark_planar_dirty_range(layout, expected, 16384, 20480);
    assert(cl::display.lines == expected.lines && cl::display.full_requests == 0);
    cl::display.lines.reset();
    cl::vram_dirty.mark(kVgaVramSize - 1, 1);
    cl::vram_dirty.mark(kVgaVramSize - 4096, 0);
    assert(cl::consume());
    assert(cl::display.lines.none() && cl::display.full_requests == 0);
    assert(!cl::consume());
}

unsigned cursor_frames = 0;
void cursor_fetch_coverage(unsigned size, uint32_t address, bool change_after_latch)
{
    cl::vga = fixture(Mode::packed8);
    cl::display = {};
    cl::hwcursor_frame = {};
    cl::vram_dirty.reset();
    cl::vga.hwcursor = {7, 11, (int)size, 1, address};
    latch_frame();
    const auto latched = cl::hwcursor_frame;
    assert(latched.addr == address && latched.ysize == (int)size);
    if (change_after_latch) {
        // A register write after frame start must not discard damage for the
        // old cursor bitmap still being read by this frame's production poller.
        cl::vga.hwcursor = {-9, 117, (int)size, 1, kVgaVramSize / 2};
    }
    std::array<std::bitset<kMaxVgaLines>, kBlocks> marked{};
    std::bitset<kBlocks> examined;
    RenderContext ctx{&cl::display};
    unsigned cursor_lines = 0;
    for (unsigned line = 0; line < 200; ++line) {
        cl::read_blocks.reset();
        cl::touched_blocks.clear();
        cl::vga_poll(&cl::vga, &ctx);
        for (unsigned block : cl::touched_blocks) {
            if (!examined[block]) {
                examined.set(block);
                cl::display.lines.reset();
                cl::vram_dirty.mark(block * 4096, line & 1); // alternate ISA/blit
                assert(cl::consume());
                marked[block] = cl::display.lines;
            }
            if (!marked[block][line]) {
                std::fprintf(stderr, "unmapped CL cursor read: VRAM=%u size=%u addr=%u "
                    "line=%u block=%u relatch=%d\n", kVgaVramSize, size, address,
                    line, block, change_after_latch);
                std::abort();
            }
        }
        if (line >= 11 && line < 11 + size) ++cursor_lines;
        ++cl::rendered_lines;
        cl::vga_poll(&cl::vga, &ctx);
    }
    assert(cursor_lines == size && cl::vga.hwcursor_on == 0);
    assert(cl::vga.hwcursor_latch.addr == address + size * (size == 64 ? 16u : 4u));
    assert(cl::hwcursor_frame.addr == address); // Immutable despite draw address advancement.
    assert(cl::display.full_requests == 0);
    ++cursor_frames;
}

void cursor_damage()
{
    for (unsigned size : {32u, 64u})
    for (uint32_t base : {kVgaVramSize - 4096, kVgaVramSize - 64,
                          kVgaVramSize * 2 - 4096})
    for (bool changed : {false, true}) {
        cursor_fetch_coverage(size, base, changed);
    }
    // A cursor-only bitmap write must transfer damage into persistent line
    // state, allowing DLO to prepare the page even when framebuffer rows did
    // not change. Both producer banks and current/frame cursor locations work.
    cl::vga = fixture(Mode::packed8);
    cl::vga.hwcursor = {7, 20, 32, 1, kVgaVramSize - 4096};
    cl::hwcursor_frame = {-4, 100, 64, 1, kVgaVramSize - 8192};
    cl::display = {};
    cl::vram_dirty.reset();
    for (unsigned producer : {0u, 1u}) {
        cl::display.lines.reset();
        cl::vram_dirty.mark(kVgaVramSize - 4096, producer);
        assert(cl::consume());
        assert(cl::display.full_requests == 0 && cl::display.lines.count() == 32);
        for (unsigned line = 20; line < 52; ++line) assert(cl::display.lines[line]);
        cl::display.lines.reset();
        cl::vram_dirty.mark(kVgaVramSize - 8192, producer);
        assert(cl::consume());
        assert(cl::display.full_requests == 0 && cl::display.lines.count() == 64);
        for (unsigned line = 100; line < 164; ++line) assert(cl::display.lines[line]);
    }
    cl::display.lines.reset();
    cl::vram_dirty.mark(kVgaVramSize / 2, 1);
    assert(cl::consume());
    assert(cl::display.lines.none() && cl::display.full_requests == 0);

    // Bitmap tail/head wrapping, disabled cursors, and clipped cursor spans.
    // Exact byte ranges isolate bitmap-boundary behavior from 4 KiB rounding.
    auto cursor = cl::vga.hwcursor;
    cursor.addr = kVgaVramSize - 64;
    for (unsigned size : {32u, 64u}) {
        cursor.ysize = size;
        unsigned bytes = size == 32 ? 256 : 1024;
        for (auto range : {std::pair<uint32_t, uint32_t>{kVgaVramSize - 1, kVgaVramSize},
                            {0, 1}, {bytes - 65, bytes - 64}}) {
            cl::display.lines.reset();
            assert(cl::mark_cursor_bitmap_dirty(range.first, range.second, cursor));
            assert(cl::display.lines.count() == size);
        }
        cl::display.lines.reset();
        assert(!cl::mark_cursor_bitmap_dirty(bytes - 64, bytes - 63, cursor));
        assert(!cl::mark_cursor_bitmap_dirty(kVgaVramSize - 65, kVgaVramSize - 64, cursor));
        assert(cl::display.lines.none());
    }
    cursor.addr = kVgaVramSize - 4096;
    cursor.ysize = 32;
    cursor.y = -7;
    cl::display.lines.reset();
    assert(cl::mark_cursor_bitmap_dirty(cursor.addr, cursor.addr + 1, cursor));
    assert(cl::display.lines.count() == 25 && cl::display.lines[0] && cl::display.lines[24]);
    cursor.y = kMaxVgaLines - 10;
    cl::display.lines.reset();
    assert(cl::mark_cursor_bitmap_dirty(cursor.addr, cursor.addr + 1, cursor));
    assert(cl::display.lines.count() == 10 && cl::display.lines[kMaxVgaLines - 1]);
    cursor.ena = 0;
    cl::display.lines.reset();
    assert(!cl::mark_cursor_bitmap_dirty(cursor.addr, cursor.addr + 1, cursor));
    assert(cl::display.lines.none());
    cursor.ena = 1; cursor.ysize = 0;
    assert(!cl::mark_cursor_bitmap_dirty(cursor.addr, cursor.addr + 1, cursor));
}

void cursor_line_zero_prepares_page()
{
    cl::vga = fixture(Mode::packed8);
    cl::vga.hwcursor = {7, 0, 32, 1, kVgaVramSize - 4096};
    cl::display = {};
    cl::hwcursor_frame = {};
    cl::vram_dirty.reset();
    latch_frame();
    cl::display.render_frame = false;
    cl::display.pending_content = false;
    cl::display.record_order = true;
    cl::vram_dirty.mark(cl::vga.hwcursor.addr, 1);
    assert(cl::consume());
    assert(cl::display.pending_content && !cl::display.render_frame);
    assert(cl::display.lines[0] && cl::display.full_requests == 0);
    RenderContext ctx{&cl::display};
    cl::vga_poll(&cl::vga, &ctx);
    const std::vector<DloDirtyDisplay::Event> expected{
        DloDirtyDisplay::check_line, DloDirtyDisplay::prepare_page,
        DloDirtyDisplay::fetch_vram, DloDirtyDisplay::draw_pixels,
    };
    assert(cl::display.events == expected);
    assert(cl::display.render_frame && !cl::display.pending_content);
    assert(cl::vga.hwcursor_on == 31 && cl::display.draws == 1);
    ++cl::rendered_lines;
}

int main()
{
    // Both CPU addressing classes share a physical mapper. Modes cover actual
    // dispatch, both pixel clocks and independent cached 8bpp pixel doubling.
    for (Mode mode : {Mode::planar2, Mode::planar4, Mode::planar8, Mode::packed8,
                      Mode::packed15, Mode::packed16, Mode::packed24})
    for (unsigned groups : {40u, 80u, 129u})
    for (unsigned height : {1u, 2u, 8u})
    for (unsigned pan : {0u, 1u, 6u, 7u})
    for (bool dot_double : {false, true}) {
        auto dev = fixture(mode, groups, height, pan, dot_double, !dot_double);
        DloDirtyDisplay disp;
        // Partial final character row and ordinary 200-line frames.
        disp.source_height = pan & 1 ? 199 : 200;
        check_coverage(dev, disp, mode);
    }
    for (unsigned count : mode_coverage) assert(count > 0);

    // The full Cirrus extended display start and byte-pan fields execute in
    // the production poller, including the low-latch carry at 0xffff.
    std::vector<uint32_t> starts{0u, 64000u, 128000u};
    if (kVgaVramSize > 262144) {
        starts.insert(starts.end(), {262144u, 524288u, 1048576u, 1572864u});
    }
    for (uint32_t start : starts)
    for (Mode mode : {Mode::planar2, Mode::planar4, Mode::planar8, Mode::packed8,
                      Mode::packed15, Mode::packed16, Mode::packed24})
    for (unsigned byte_pan : {0u, 1u, 3u}) {
        auto dev = fixture(mode, 40, 2, 6);
        set_start(dev, start, byte_pan);
        DloDirtyDisplay disp;
        disp.source_height = 198;
        check_coverage(dev, disp, mode, true);
    }
    if (kVgaVramSize > 262144) {
        auto dev = fixture(Mode::packed24);
        set_start(dev, 262140, 3);
        check_coverage(dev, {}, Mode::packed24, true);
    }

    // CRTC doubleword mode is physically linear only for packed_chain4.
    {
        auto dev = fixture(Mode::packed8);
        dev.crtc[0x14] = 0x40; dev.crtc[0x17] = 3;
        check_coverage(dev, {}, Mode::packed8, true);
        dev.packed_chain4 = 0; dev.crtc[0x17] = 0x43;
        check_fallback(dev);
    }
    // CPU chain/banking flags cannot exclude a physically linear display.
    {
        auto dev = fixture(Mode::planar8);
        dev.chain2_write = 1; dev.chain4 = 8;
        dev.bank[0] = kVgaVramSize / 2; dev.bank[1] = kVgaVramSize - 32768;
        check_coverage(dev, {}, Mode::planar8, true);
    }
    // Source scaling and the output limit clip damage at the same line used
    // by the production draw dispatcher; partial final row is still covered.
    {
        auto dev = fixture(Mode::packed8, 40, 8);
        DloDirtyDisplay disp;
        disp.first_line = 900; disp.source_height = 398; disp.vertical_scale = 2;
        check_coverage(dev, disp, Mode::packed8, true);
    }
    // Display wrapping is independent of CPU VRAM size. A full framebuffer
    // that crosses any effective mask/limit must conservatively fall back.
    for (unsigned limit : {262144u, kVgaVramSize}) {
        auto dev = fixture(Mode::packed8);
        dev.vram_display_mask = limit - 1;
        DloDirtyDisplay disp;
        set_start(dev, std::min(limit - 4, 0x1ffffcu));
        if (limit > 262144) {
            dev.rowoffset = 511;
            dev.dispend = disp.source_height = 1024;
        }
        check_fallback(dev, disp);
    }
    {
        auto dev = fixture(Mode::packed8);
        dev.vram_limit = 4096;
        check_fallback(dev);
        dev = fixture(Mode::packed8); dev.vrammask = 4095;
        check_fallback(dev);
    }
    // Unsupported addressing/timing modes preserve one full invalidation per
    // batch. Each rejection corresponds to behavior exercised by vga_poll.
    for (unsigned kind = 0; kind < 14; ++kind) {
        auto dev = fixture(Mode::packed8);
        switch (kind) {
        case 0: dev.gdcreg[6] = 0; break;
        case 1: dev.crtc[0x17] &= ~1u; break;
        case 2: dev.crtc[0x17] &= ~2u; break;
        case 3: dev.crtc[0x17] &= ~0x40u; break;
        case 4: dev.interlace = 1; break;
        case 5: dev.linedbl = 1; break;
        case 6: dev.crtc[8] = 1; break;
        case 7: dev.crtc[0x17] |= 4; break;
        case 8: dev.hdisp = 0; break;
        case 9: dev.rowoffset = 0; break;
        case 10: dev.rowoffset = INT32_MAX; break;
        case 11: dev.split = dev.dispend; break;
        case 12: dev.dispend = kMaxVgaLines + 1; break;
        case 13: dev.rowoffset = 1; break; // overlapping fetch/stride
        }
        check_fallback(dev);
    }
    for (unsigned kind = 0; kind < 5; ++kind) {
        DloDirtyDisplay disp;
        switch (kind) {
        case 0: disp.frame_valid = false; break;
        case 1: disp.source_height = 0; break;
        case 2: disp.vertical_scale = 0; break;
        case 3: disp.first_line = -1; break;
        case 4: disp.first_line = kMaxVgaLines; break;
        }
        check_fallback(fixture(Mode::packed8), disp);
    }
    selective_damage();
    cursor_damage();
    cursor_line_zero_prepares_page();
    std::printf("CL %u KiB dirty mapping: %llu valid layouts, %llu guarded layouts, "
                "%llu production scanlines, %llu physical VRAM reads; %u cursor frames; "
                "selective/dual-producer/fallback passed\n",
                kVgaVramSize / 1024, (unsigned long long)covered_layouts,
                (unsigned long long)rejected_layouts, (unsigned long long)cl::rendered_lines,
                (unsigned long long)cl::fetches, cursor_frames);
}
