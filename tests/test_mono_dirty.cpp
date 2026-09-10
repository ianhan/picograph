#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <utility>
#include <vector>

#include "framework/vram_dirty.h"

#define __time_critical_func(name) name

namespace mda_test {

constexpr uint32_t kMdaMemBase = 0xb0000;
constexpr uint32_t kMdaMemSize = 0x8000;
constexpr unsigned kCellCount = 2000;
constexpr unsigned kMdaCellStorage = kMdaMemSize / 2;
constexpr unsigned kMdaDirtyBlockShift = 12;
constexpr unsigned kCrtcAddressMask = 0x3fff;
constexpr unsigned kColumns = 80;
constexpr unsigned kNativeCellWidth = 9;
uint16_t mda_cells[kMdaCellStorage];
picograph::PhysicalVramDirty<kMdaMemSize, kMdaDirtyBlockShift> vram_dirty;
uint16_t rendered_cell_words[kCellCount];
volatile uint8_t dirty_cells[kCellCount];
uint16_t start_address;
unsigned start_reads;
uint8_t mda_control_reg = 8;
long origin_x = 0, origin_y = 0, cell_width = 1, cell_height = 1;
using GCCOLOR = uint32_t;
struct GC {};
struct DloDirtyDisplay {
    struct RenderContext { GC *pGC; };
    void fill(RenderContext *, long, long, long, long, GCCOLOR) {}
} display;
uint16_t crtc_start_address() { ++start_reads; return start_address; }
GCCOLOR mda_text_color(uint8_t color) { return color; }
unsigned character_height() { return 14; }
bool cell_cursor_row(uint16_t, unsigned, uint8_t) { return false; }
bool font_pixel(uint8_t, unsigned, unsigned) { return false; }

#include "mda_dirty_under_test.h"

void reset()
{
    vram_dirty.reset();
    std::fill_n(mda_cells, kMdaCellStorage, 0x0741);
    std::fill_n(rendered_cell_words, kCellCount, 0x0741);
    for (auto &dirty : dirty_cells) dirty = 0;
    start_address = 0;
    start_reads = 0;
}

unsigned dirty_count()
{
    unsigned count = 0;
    for (auto dirty : dirty_cells) count += dirty != 0;
    return count;
}

void write_character(unsigned physical_cell, uint8_t character)
{
    mda_mem_write(kMdaMemBase + physical_cell * 2, character);
}

void run()
{
    reset();
    write_character(17, 'B');
    assert(start_reads == 0 && dirty_count() == 0); // producer performs no display mapping
    assert(mda_cells[17] == 0x0742);
    consume_vram_dirty_cells();
    assert(dirty_count() == 1 && dirty_cells[17]);
    assert(rendered_cell_words[17] == 0x0741); // scanning is not drawing
    GC gc;
    DloDirtyDisplay::RenderContext ctx{&gc};
    dirty_cells[17] = 0;
    draw_cell(&ctx, 17, 0);
    assert(rendered_cell_words[17] == 0x0742);
    consume_vram_dirty_cells();
    assert(dirty_count() == 0);

    // A second publication for an identical visible word need not draw it.
    vram_dirty.mark(17 * 2);
    consume_vram_dirty_cells();
    assert(dirty_count() == 0);
    mda_mem_write(kMdaMemBase + 17 * 2 + 1, 0x8f);
    assert(mda_cells[17] == 0x8f42); // high-byte write retains the character
    consume_vram_dirty_cells();
    assert(dirty_count() == 1 && dirty_cells[17]);

    reset();
    start_address = 2030;
    write_character(2047, 'B');
    write_character(2048, 'C'); // adjacent cells straddle a 4 KiB page boundary
    consume_vram_dirty_cells();
    assert(dirty_count() == 2 && dirty_cells[17] && dirty_cells[18]);

    reset();
    start_address = 0x3fff;
    write_character(0x3fff, 'B');
    write_character(0, 'C');
    consume_vram_dirty_cells();
    assert(dirty_count() == 2 && dirty_cells[0] && dirty_cells[1]);

    reset();
    write_character(5000, 'B'); // offscreen physical damage cannot dirty visible cells
    consume_vram_dirty_cells();
    assert(dirty_count() == 0);
    mda_mem_write(kMdaMemBase - 1, 0xff);
    mda_mem_write(kMdaMemBase + kMdaMemSize, 0xff);
    assert(!vram_dirty.consume([](uint32_t, uint32_t) {}));

    // Change before drawing, then revert afterward. The comparison cache must
    // follow the word acquired by draw_cell, not its earlier damage scan.
    reset();
    write_character(0, 'B');
    consume_vram_dirty_cells();
    assert(dirty_cells[0]);
    write_character(0, 'C');
    dirty_cells[0] = 0;
    draw_cell(&ctx, 0, 0);
    assert(rendered_cell_words[0] == 0x0743);
    write_character(0, 'B');
    consume_vram_dirty_cells();
    assert(dirty_count() == 1 && dirty_cells[0]);

    // Existing cursor/blink marks survive a damage scan with no word change.
    reset();
    mark_cell_dirty(33);
    vram_dirty.mark(0);
    consume_vram_dirty_cells();
    assert(dirty_count() == 1 && dirty_cells[33]);
}

} // namespace mda_test

namespace herc_test {

constexpr uint32_t kHercMemBase = 0xb0000;
constexpr uint32_t kHercVramSize = 0x10000;
struct hercules_t { uint8_t vram[kHercVramSize]; } hercules;
picograph::PhysicalVramDirty<kHercVramSize> vram_dirty;
uint32_t mapped_size = 0x8000;
bool herc_mem_active(uint32_t address)
{
    return address >= kHercMemBase && address < kHercMemBase + mapped_size;
}

#include "herc_dirty_under_test.h"

void run()
{
    vram_dirty.reset();
    hercules_write(0x12345, 0x96, &hercules);
    assert(hercules.vram[0x2345] == 0x96);
    unsigned blocks = 0;
    assert(vram_dirty.consume([&](uint32_t first, uint32_t end) {
        assert(first == 0x2000 && end == 0x3000);
        ++blocks;
    }));
    assert(blocks == 1);
    assert(!vram_dirty.consume([](uint32_t, uint32_t) {}));

    herc_mem_write(0xb8000, 0x31); // disabled upper bank
    assert(hercules.vram[0x8000] == 0);
    assert(!vram_dirty.consume([](uint32_t, uint32_t) {}));
    mapped_size = kHercVramSize;
    herc_mem_write(0xbffff, 0x42);
    assert(hercules.vram[0xffff] == 0x42);
    assert(vram_dirty.consume([](uint32_t first, uint32_t end) {
        assert(first == 0xf000 && end == 0x10000);
    }));
}

} // namespace herc_test

int main()
{
    mda_test::run();
    herc_test::run();
    std::puts("MDA/Hercules physical dirty integration checks passed");
}
