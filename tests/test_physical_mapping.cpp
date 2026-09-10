#include <algorithm>
#include <array>
#include <bitset>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <limits>
#include "framework/vram_dirty.h"

constexpr int kDirtyUnmapped = -1;
constexpr int kDirtyNoVisibleChange = 0;
constexpr int kDirtyMapped = 1;

struct DloDirtyDisplay {
    bool frame_valid = true;
    unsigned source_height = 400, vertical_scale = 1;
    int first_line = 0;
    unsigned full_requests = 0;
    std::bitset<512> lines;
    void request_dirty() { ++full_requests; }
    void mark_line_range_dirty(unsigned first, unsigned end) {
        assert(first < end && end <= lines.size());
        for (unsigned i = first; i < end; ++i) lines.set(i);
    }
};

#include "physical_mapping_under_test.h"
namespace scanout {
using ::PlanarDirtyLayout;
using ::planar_dirty_layout;
}

using GCCOLOR = uint32_t;
constexpr unsigned kMaxVgaWidth = 1024, kMaxEgaWidth = 1024, kMaxVgaLines = 512;
struct Device {
    uint8_t crtc[128]{}, seqregs[64]{}, gdcreg[16]{}, attrregs[32]{};
    uint8_t chain2_write = 0, chain4 = 0, plane_mask = 15;
    int hdisp = 80, rowoffset = 40, split = 1024, dispend = 400;
    int scrollcache = 0, lowres = 1, sc = 0;
    uint32_t vram_limit = 262144, vrammask = 262143, ma = 0;
    GCCOLOR active_palette[16]{}, render_pallook[256]{};
    Device() { crtc[0x17] = 0xe3; crtc[9] = 1; gdcreg[6] = 1; seqregs[1] = 1; }
};
using Vga = Device;
using Ega = Device;
GCCOLOR line_buffer[1024]{};
uint8_t edatlookup[4][4]{};
std::bitset<64> read_blocks;
uint64_t fetches = 0;
uint8_t vram_load(uint32_t address) {
    assert(address < 262144);
    read_blocks.set(address >> 12);
    ++fetches;
    return 0;
}
void put_visible_pixel(int x, unsigned width, GCCOLOR color) {
    if (x >= 0 && (unsigned)x < width && (unsigned)x < 1024) line_buffer[x] = color;
}
namespace vga_renderer {
Device vga;
DloDirtyDisplay display;
#include "vga_fetch_under_test.h"
}
namespace ega_renderer {
#include "ega_fetch_under_test.h"
}

// Track actual VRAM loads from the production renderers. Every fetched block
// must mark the line it supplies; extra dirty lines from block granularity are
// allowed. This checks the mapping against the consumer, not a second copy of
// the dirty-row arithmetic. Pixel production and ISA semantics are unchanged.
void check_fetch_coverage(Device dev, DloDirtyDisplay display, unsigned bpp, bool ega)
{
    unsigned width = ega ? ega_renderer::current_line_width(&dev) :
                           vga_renderer::current_line_width(&dev);
    vga_renderer::vga = dev;
    vga_renderer::display = display;
    auto layout = ega ? planar_dirty_layout(dev, display, 512, false) :
                        vga_renderer::current_dirty_layout();
    if (!layout.valid) return; // Covered by full fallback tests below.
    std::array<std::bitset<512>, 64> marked;
    for (unsigned block = 0; block < 64; ++block) {
        display.lines.reset();
        mark_planar_dirty_range(layout, display, block * 4096, (block + 1) * 4096);
        marked[block] = display.lines;
    }
    uint32_t ma = (((uint32_t)dev.crtc[12] << 8) | dev.crtc[13]) << 2;
    unsigned row_scan = 0;
    for (unsigned line = 0; line < display.source_height / display.vertical_scale; ++line) {
        dev.ma = ma;
        dev.sc = row_scan;
        read_blocks.reset();
        if (ega) {
            if (bpp == 2) ega_renderer::ega_draw_2bpp(&dev, width);
            else ega_renderer::ega_draw_4bpp(&dev, width);
        } else {
            if (bpp == 2) vga_renderer::vga_draw_2bpp(&dev, width);
            else if (bpp == 4) vga_renderer::vga_draw_4bpp(&dev, width);
            else vga_renderer::vga_draw_8bpp(&dev, width);
        }
        for (unsigned block = 0; block < 64; ++block) {
            if (read_blocks[block]) assert(marked[block][display.first_line + line]);
        }
        // The unmodified poller's scan-row transition, restricted to the
        // simple nonwrapping layout the shared mapper accepts.
        if (row_scan == (dev.crtc[9] & 31u)) {
            row_scan = 0;
            ma = (ma + ((uint32_t)dev.rowoffset << 3)) & dev.vrammask;
        } else {
            ++row_scan;
        }
    }
}

void check_full_fallback(Device dev, DloDirtyDisplay display, bool inactive = false,
                         uint32_t fetched_bytes = 0)
{
    auto layout = planar_dirty_layout(dev, display, 512, inactive, fetched_bytes);
    assert(!layout.valid);
    picograph::PhysicalVramDirty<262144> dirty;
    dirty.mark(0); dirty.mark(65536); dirty.mark(262143);
    unsigned calls = 0;
    assert(consume_vram_dirty(dirty, display, [&](uint32_t first, uint32_t end) {
        ++calls;
        return mark_planar_dirty_range(layout, display, first, end);
    }));
    assert(calls == 1 && display.full_requests == 1);
    assert(!dirty.consume([](uint32_t, uint32_t) { assert(false); }));
}

int main()
{
    unsigned layouts = 0;
    for (bool ega : {false, true}) for (unsigned bpp : {2u, 4u, 8u}) {
        if (ega && bpp == 8) continue;
        for (unsigned page : {0u, 16000u, 32000u})
        for (int pan : {0, 1, 6, 7})
        for (unsigned height : {199u, 399u, 400u})
        for (unsigned rowheight : {1u, 2u, 8u})
        for (unsigned lowres : {0u, 1u}) {
            Device dev; DloDirtyDisplay display;
            dev.gdcreg[5] = bpp == 2 ? 0x20 : bpp == 8 ? 0x40 : 0;
            dev.crtc[12] = page >> 8; dev.crtc[13] = page;
            dev.crtc[9] = rowheight - 1;
            dev.scrollcache = pan; dev.lowres = lowres;
            dev.seqregs[1] = lowres ? 9 : 1;
            dev.rowoffset = bpp == 8 ? 161 : 41;
            display.source_height = height;
            check_fetch_coverage(dev, display, bpp, ega);
            ++layouts;
        }
    }
    // Doom's exact packed planar stride and page flips, including partial
    // block overlap at the 64000-byte page boundary.
    for (unsigned page : {0u, 16000u, 32000u}) {
        Device dev; DloDirtyDisplay display;
        dev.crtc[12] = page >> 8; dev.crtc[13] = page; dev.gdcreg[5] = 0x40;
        check_fetch_coverage(dev, display, 8, false);
        auto layout = planar_dirty_layout(dev, display, 512, false, 320);
        assert(layout.valid && layout.start == page * 4 && layout.end == page * 4 + 64000);
        display.lines.reset();
        assert(mark_planar_dirty_range(layout, display, layout.end, layout.end + 4096) == 0);
        assert(display.lines.none());
        assert(mark_planar_dirty_range(layout, display, layout.end - 1, layout.end) == 1);
        assert(display.lines[398] && display.lines[399]);
        assert(mark_planar_dirty_range(layout, display, 100, 99) == 0);
    }
    // Scaling and output clipping retain the final partial row.
    {
        Device dev; DloDirtyDisplay display;
        display.source_height = 798; display.vertical_scale = 2; display.first_line = 3;
        auto layout = planar_dirty_layout(dev, display, 512, false);
        assert(layout.valid);
        assert(mark_planar_dirty_range(layout, display, 63680, 64000) == 1);
        assert(display.lines.count() == 1 && display.lines[401]);
    }
    for (unsigned reg : {8u, 9u, 20u, 23u}) {
        Device dev; DloDirtyDisplay display;
        dev.crtc[reg] = reg == 8 ? 1 : reg == 9 ? 0x80 : reg == 20 ? 0x40 : 0x23;
        check_full_fallback(dev, display);
    }
    { Device d; d.chain2_write = 1; check_full_fallback(d, {}); }
    { Device d; d.seqregs[1] |= 4; check_full_fallback(d, {}); }
    { Device d; d.split = 200; check_full_fallback(d, {}); }
    { Device d; d.dispend = 600; check_full_fallback(d, {}); }
    { Device d; d.scrollcache = 1; check_full_fallback(d, {}); } // visible group exceeds stride
    { Device d; check_full_fallback(d, {}, false, 324); }
    { Device d; d.rowoffset = 0; check_full_fallback(d, {}); }
    { Device d; d.hdisp = -1; check_full_fallback(d, {}); }
    { Device d; d.rowoffset = INT32_MAX; check_full_fallback(d, {}); }
    { Device d; d.vram_limit = 63999; check_full_fallback(d, {}); }
    { Device d; d.crtc[12] = 255; check_full_fallback(d, {}); }
    { Device d; check_full_fallback(d, {}, true); } // text/chained mode
    { DloDirtyDisplay d; d.frame_valid = false; check_full_fallback({}, d); }
    { DloDirtyDisplay d; d.vertical_scale = 0; check_full_fallback({}, d); }
    { DloDirtyDisplay d; d.source_height = UINT32_MAX; check_full_fallback({}, d); }
    { DloDirtyDisplay d; d.first_line = -1; check_full_fallback({}, d); }
    // Consuming an offscreen page does not request redraw; a view change is
    // independently invalidated by each module's existing register handler.
    {
        Device dev; DloDirtyDisplay display;
        auto layout = planar_dirty_layout(dev, display, 512, false);
        picograph::PhysicalVramDirty<262144> dirty;
        dirty.mark(131072);
        assert(consume_vram_dirty(dirty, display, [&](uint32_t first, uint32_t end) {
            return mark_planar_dirty_range(layout, display, first, end);
        }));
        assert(display.lines.none() && display.full_requests == 0);
    }
    // Idle ticks do not read display geometry; one dirty batch prepares it
    // exactly once even when multiple blocks/producers were active.
    {
        Device dev; DloDirtyDisplay display;
        picograph::PhysicalVramDirty<262144> dirty;
        unsigned prepared = 0;
        auto consume = [&] {
            return consume_planar_vram_dirty(dirty, display, [&] {
                ++prepared;
                return planar_dirty_layout(dev, display, 512, false);
            });
        };
        assert(!consume() && prepared == 0);
        dirty.mark(0, 0); dirty.mark(8192, 1); dirty.mark(12288, 1);
        assert(consume() && prepared == 1);
        assert(!consume() && prepared == 1);
    }
    std::printf("Physical mapping: %u layouts, %llu production-renderer VRAM fetches covered\n",
                layouts, (unsigned long long)fetches);
}
