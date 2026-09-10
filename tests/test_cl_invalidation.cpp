#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>
#include "framework/vram_dirty.h"

#define __time_critical_func(name) name
#define PICOGRAPH_ENABLE_PSRAM 0
using GCCOLOR = uint32_t;
constexpr unsigned kVramInternalSize = 16384;
constexpr unsigned kMaxVgaLines = 1024;
constexpr uint8_t kClGrbWriteModeExt = 1u << 2;
#include "cl_state.h"

struct Events {
    unsigned full = 0, timing = 0, mapping = 0, banking = 0;
    std::vector<std::pair<uint32_t, uint8_t>> mmio, stores;
};
struct Display {
    std::vector<std::pair<unsigned, unsigned>> spans;
    void mark_line_range_dirty(unsigned first, unsigned end) { spans.emplace_back(first, end); }
};

namespace original {
#include "cl_support.h"
#include "original_cl.h"
}
namespace candidate {
#include "cl_support.h"
#include "candidate_cl.h"
}

uint32_t random_word()
{
    static uint32_t state = 0x5429cafe;
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

void reset(const Vga &initial)
{
    std::memcpy(&original::vga, &initial, sizeof(initial));
    std::memcpy(&candidate::vga, &initial, sizeof(initial));
    original::events = {};
    candidate::events = {};
    original::display.spans.clear();
    candidate::display.spans.clear();
    original::cpu_blit_line_done = candidate::cpu_blit_line_done = false;
    original::vram_dirty.reset();
    candidate::vram_dirty.reset();
}

void equal_architecture()
{
    assert(std::memcmp(&original::vga, &candidate::vga, sizeof(Vga)) == 0);
    assert(original::events.timing == candidate::events.timing);
    assert(original::events.mapping == candidate::events.mapping);
    assert(original::events.banking == candidate::events.banking);
    assert(original::events.mmio == candidate::events.mmio);
    assert(original::events.stores == candidate::events.stores);
    assert(original::display.spans == candidate::display.spans);
    assert(original::cpu_blit_line_done == candidate::cpu_blit_line_done);
}

uint64_t graphics_cases = 0, sequencer_cases = 0, blit_cases = 0;

void check_graphics(Vga initial, uint8_t index, uint8_t old, uint8_t value)
{
    initial.gdcaddr = index;
    initial.gdcreg[index & 63] = old;
    reset(initial);
    original::cl_write_graphics_data(value);
    candidate::cl_write_graphics_data(value);
    equal_architecture();
    bool pixel_change = ((index & 63) == 5 && ((old ^ value) & 0x60)) ||
                        ((index & 63) == 6 && ((old ^ value) & 1));
    assert(candidate::events.full == unsigned(pixel_change));
    ++graphics_cases;
}

void check_sequencer(Vga initial, uint8_t index, uint8_t value)
{
    initial.seqaddr = index;
    uint8_t stored = index > 5 ? index & 31 : index;
    uint8_t old = initial.seqregs[stored];
    reset(initial);
    original::cl_write_sequencer_data(value);
    candidate::cl_write_sequencer_data(value);
    equal_architecture();
    bool pixel_change = old != value &&
                        ((index <= 5 && (index == 1 || index == 3)) ||
                         (index > 5 && (stored == 7 || stored == 1)));
    assert(candidate::events.full == unsigned(pixel_change));
    ++sequencer_cases;
}

void assert_damage_matches_stores()
{
    std::array<bool, kVramInternalSize / 4096> expected{}, actual{};
    for (auto [address, value] : candidate::events.stores) {
        (void)value;
        expected[address >> 12] = true;
    }
    candidate::vram_dirty.consume([&](uint32_t first, uint32_t end) {
        assert(end == first + 4096);
        actual[first >> 12] = true;
    });
    assert(actual == expected);
    assert(!candidate::vram_dirty.consume([](uint32_t, uint32_t) { assert(false); }));
}

void check_blit(Vga initial, uint8_t feed = 0xa5)
{
    reset(initial);
    original::producer = candidate::producer = unsigned(blit_cases & 1);
    original::cl_blit_exec(original::vga.blt, 0, -1);
    candidate::cl_blit_exec(candidate::vga.blt, 0, -1);
    equal_architecture();
    if (initial.blt.mode & 4) {
        unsigned steps = 0;
        while (candidate::vga.blt.height_internal != 0xffffu) {
            assert(++steps < 8192);
            original::cpu_blit_line_done = candidate::cpu_blit_line_done = false;
            original::cl_blit_exec(original::vga.blt, feed, 8);
            candidate::cl_blit_exec(candidate::vga.blt, feed, 8);
            equal_architecture();
        }
    }
    assert(candidate::vga.blt.height_internal == 0xffffu);
    assert(candidate::events.full == 0);
    assert(original::events.full == 1);
    assert_damage_matches_stores();
    // Resuming an already completed CPU-fed operation has no effects.
    if (initial.blt.mode & 4) {
        auto count = candidate::events.stores.size();
        original::cl_blit_exec(original::vga.blt, feed, 8);
        candidate::cl_blit_exec(candidate::vga.blt, feed, 8);
        equal_architecture();
        assert(candidate::events.stores.size() == count);
    }
    ++blit_cases;
}

int main()
{
    Vga initial{};
    initial.vrammask = kVramInternalSize - 1;
    initial.vram_limit = kVramInternalSize;
    initial.hwcursor.ena = 1;
    initial.hwcursor.y = 10;
    initial.hwcursor.ysize = 32;

    // Every GR index, including mirrored aliases, unchanged values, and each
    // individual changed bit: bank/read/write/blitter registers remain cheap.
    for (unsigned index = 0; index < 256; ++index) {
        for (unsigned pattern : {0u, 0x55u, 0xaau, 0xffu}) {
            check_graphics(initial, uint8_t(index), uint8_t(pattern), uint8_t(pattern));
            for (unsigned bit = 0; bit < 8; ++bit) {
                check_graphics(initial, uint8_t(index), uint8_t(pattern), uint8_t(pattern ^ (1u << bit)));
            }
        }
    }
    for (unsigned n = 0; n < 12000; ++n) {
        initial.gdcreg[0xb] = uint8_t(random_word());
        check_graphics(initial, uint8_t(random_word()), uint8_t(random_word()), uint8_t(random_word()));
    }

    for (unsigned index = 0; index < 256; ++index) {
        for (unsigned value : {0u, 1u, 5u, 0x40u, 0xffu}) {
            check_sequencer(initial, uint8_t(index), uint8_t(value));
        }
    }
    // Cursor movement, disable/resize, and bitmap selection keep their original
    // bounded line invalidations, including clipped/offscreen cursor spans.
    for (int y : {-80, -1, 0, 1000, 1100}) {
        initial.hwcursor.y = y;
        for (unsigned index : {0x10u, 0x11u, 0x12u, 0x13u, 0xf0u, 0xf1u}) {
            check_sequencer(initial, uint8_t(index), 5);
        }
    }
    initial.hwcursor.y = 10;
    check_sequencer(initial, 0x10, 20);
    assert(!candidate::display.spans.empty());
    check_sequencer(initial, 7, 1);
    assert(candidate::events.full == 1);
    initial.seqregs[7] = 1;
    check_sequencer(initial, 7, 1);
    assert(candidate::events.full == 0);

    initial.blt.width = 0;
    initial.blt.height = 0;
    initial.blt.src_addr = 100;
    initial.blt.dst_addr = 4095;
    initial.blt.src_pitch = initial.blt.dst_pitch = 16;
    initial.blt.rop = 0x0d;
    initial.vram[100] = 0x5a;
    check_blit(initial);
    assert(candidate::vga.vram[4095] == 0x5a);
    assert(candidate::events.stores.size() == 1);

    // Identical-value and destination-only ROP stores still publish physical
    // damage, while transparent/clipped writes publish no nonexistent writes.
    initial.blt.rop = 0x06;
    check_blit(initial);
    assert(candidate::events.stores.size() == 1);
    initial.blt.mode = 0x8c;
    initial.blt.width = 7;
    check_blit(initial, 0);
    assert(candidate::events.stores.empty());
    initial.blt.mode = 0;
    initial.blt.width = 0;
    initial.blt.mask = 7;
    check_blit(initial);
    assert(candidate::events.stores.empty());

    constexpr uint8_t rops[] = {0x00, 0x05, 0x06, 0x09, 0x0b, 0x0d, 0x0e, 0x50,
        0x59, 0x6d, 0x90, 0x95, 0xad, 0xd0, 0xd6, 0xda, 0xff};
    for (unsigned n = 0; n < 3000; ++n) {
        for (auto &value : initial.vram) value = uint8_t(random_word());
        initial.blt = {};
        initial.blt.mode = uint8_t(random_word() & 0xcdu);
        initial.blt.depth = random_word() & 1;
        initial.blt.width = random_word() % 33;
        initial.blt.height = random_word() % 4;
        initial.blt.src_pitch = uint16_t(random_word() % 80);
        initial.blt.dst_pitch = uint16_t(random_word() % 80);
        initial.blt.src_addr = random_word();
        initial.blt.dst_addr = random_word();
        initial.blt.bg_col = random_word();
        initial.blt.fg_col = random_word();
        initial.blt.mask = uint8_t(random_word());
        initial.blt.rop = rops[random_word() % std::size(rops)];
        check_blit(initial, uint8_t(random_word()));
    }
    std::printf("CL invalidation: %llu GR, %llu SR, %llu blit cases passed\n",
                (unsigned long long)graphics_cases, (unsigned long long)sequencer_cases,
                (unsigned long long)blit_cases);
}
