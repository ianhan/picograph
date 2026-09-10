#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <tuple>
#include <vector>
#include "framework/vram_dirty.h"

#define __time_critical_func(name) name
#define PICOGRAPH_SCANOUT_INLINE inline

namespace production_storage {
#include "production_storage.h"
}

struct Registers {
    std::array<uint8_t, 16> gdcreg{};
    uint8_t writemode = 0;
    uint8_t writemask = 15;
    uint8_t chain4 = 0;
    uint8_t chain2_write = 0;
    uint8_t la = 0, lb = 0, lc = 0, ld = 0;
    uint32_t vram_limit = 262144;
    uint32_t vrammask = 262143;

    bool operator==(const Registers &other) const {
        return std::tie(gdcreg, writemode, writemask, chain4, chain2_write,
                        la, lb, lc, ld, vram_limit, vrammask) ==
               std::tie(other.gdcreg, other.writemode, other.writemask, other.chain4,
                        other.chain2_write, other.la, other.lb, other.lc, other.ld,
                        other.vram_limit, other.vrammask);
    }
};

struct Vga : Registers {
    std::array<uint8_t, 262144> vram{};
};

struct StoreCall {
    uint32_t address;
    uint8_t value;
    bool track;

    bool operator==(const StoreCall &other) const {
        return std::tie(address, value, track) ==
               std::tie(other.address, other.value, other.track);
    }
};

uint8_t vga_rotate[8][256];

namespace original {
Vga vga;
std::vector<StoreCall> stores;
std::array<bool, 64> expected_blocks{};
void vram_store_write(uint32_t address, uint8_t value, bool track, bool *changed)
{
    stores.push_back({address, value, track});
    uint32_t offset = address & vga.vrammask;
    if (!track || vga.vram[offset] != value) {
        expected_blocks[offset >> 12] = true;
    }
    production_storage::vram_store_write(vga, address, value, track, changed);
}
#include "original_writer.h"
}

namespace candidate {
Vga vga;
std::vector<StoreCall> stores;
picograph::PhysicalVramDirty<262144> dirty;
void vram_store_write(uint32_t address, uint8_t value, bool track, bool *changed)
{
    stores.push_back({address, value, track});
    production_storage::vram_store_write(vga, address, value, track, changed, dirty);
}
#include "candidate_writer.h"
}

uint32_t random_word()
{
    static uint32_t state = 0xBA77F00D;
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

uint64_t cases = 0;

bool check(const Registers &registers, uint32_t address, uint8_t value, bool track)
{
    static_cast<Registers &>(original::vga) = registers;
    static_cast<Registers &>(candidate::vga) = registers;
    original::stores.clear();
    original::expected_blocks.fill(false);
    candidate::stores.clear();
    int old_mask = registers.writemask, new_mask = registers.writemask;
    uint32_t base = original::normalize_vram_write_address(address, &old_mask);
    assert(base == candidate::normalize_vram_write_address(address, &new_mask));
    assert(old_mask == new_mask);
    for (unsigned plane = 0; plane < 4; ++plane) {
        // Frequently exercise unchanged values and aliases as well as writes.
        uint8_t previous = (cases & 1) ? value : (uint8_t)random_word();
        uint32_t offset = (base | plane) & registers.vrammask;
        original::vga.vram[offset] = previous;
        candidate::vga.vram[offset] = previous;
    }
    bool old_result = original::vga_write(address, value, track);
    bool new_result = candidate::vga_write(address, value, track);
    std::array<bool, 64> actual_blocks{};
    candidate::dirty.consume([&](uint32_t first, uint32_t end) {
        assert(end - first == 4096);
        actual_blocks[first >> 12] = true;
    });
    ++cases;
    bool match = old_result == new_result && original::stores == candidate::stores &&
                 original::expected_blocks == actual_blocks &&
                 static_cast<Registers &>(original::vga) == static_cast<Registers &>(candidate::vga);
    for (const StoreCall &call : original::stores) {
        uint32_t offset = call.address & registers.vrammask;
        match &= original::vga.vram[offset] == candidate::vga.vram[offset];
    }
    if (!match) {
        std::fprintf(stderr, "VGA writer mismatch case %llu address=%08x data=%02x "
                     "mode=%u mask=%02x chain4=%u chain2=%u gdc1=%02x gdc3=%02x gdc8=%02x\n",
                     (unsigned long long)cases, address, value, registers.writemode,
                     registers.writemask, registers.chain4, registers.chain2_write,
                     registers.gdcreg[1], registers.gdcreg[3], registers.gdcreg[8]);
        std::abort();
    }
    return new_result;
}

int main()
{
    for (unsigned rotate = 0; rotate < 8; ++rotate) {
        for (unsigned value = 0; value < 256; ++value) {
            vga_rotate[rotate][value] = (value >> rotate) | (value << (8 - rotate));
        }
    }
    Registers r;
    r.gdcreg[8] = 255;
    // Chain-4 intentionally ignores the sequencer mask in this implementation.
    r.chain4 = 8; r.writemask = 0;
    check(r, 0xA0002, 0xA5, false);
    assert(candidate::stores.size() == 1);
    assert(candidate::stores.front().address == 2);
    assert(candidate::vga.vram[2] == 0xA5);
    r = Registers(); r.gdcreg[8] = 255;
    assert(!check(r, 0xA0000, 0x5A, false)); // tracking disabled returns false

    // All write modes, logical/rotate operations, normalized plane selections,
    // and set/reset-enable combinations. This spans every guard boundary.
    for (unsigned chain = 0; chain < 3; ++chain) {
        r.chain4 = chain == 2 ? 8 : 0;
        r.chain2_write = chain == 1;
        for (unsigned mode = 0; mode < 4; ++mode) {
            r.writemode = mode;
            for (unsigned mask = 0; mask < 16; ++mask) {
                r.writemask = mask;
                for (unsigned reset = 0; reset < 16; ++reset) {
                    r.gdcreg[1] = reset;
                    for (unsigned operation = 0; operation < 32; ++operation) {
                        r.gdcreg[3] = operation;
                        r.gdcreg[0] = random_word();
                        r.la = random_word(); r.lb = random_word();
                        r.lc = random_word(); r.ld = random_word();
                        for (unsigned low = 0; low < 4; ++low) {
                            for (bool track : {false, true}) {
                                check(r, 0xA0000 | low, random_word(), track);
                            }
                        }
                    }
                }
            }
        }
    }
    // Random masks/addresses/VRAM sizes cover aliasing, out-of-range addresses,
    // unused high register bits, arbitrary latches, and mode-3 mask restoration.
    constexpr uint32_t limits[] = {0, 1, 3, 65536, 131072, 262144};
    constexpr uint32_t boundaries[] = {0x9FFFF, 0xA0000, 0xAFFFF, 0xB0000,
                                      0xB7FFF, 0xB8000, 0xBFFFF, UINT32_MAX};
    for (unsigned i = 0; i < 200000; ++i) {
        r = Registers();
        for (uint8_t &reg : r.gdcreg) reg = random_word();
        r.writemode = random_word() % 6;
        r.writemask = random_word();
        r.chain4 = (random_word() & 1) ? 8 : 0;
        r.chain2_write = random_word() & 1;
        r.la = random_word(); r.lb = random_word();
        r.lc = random_word(); r.ld = random_word();
        r.vram_limit = limits[random_word() % 6];
        r.vrammask = (65536u << (random_word() % 3)) - 1;
        if (i % 4 == 0) {
            r.writemode = 0;
            r.gdcreg[3] &= 0xE0;
            r.gdcreg[8] = 255;
            r.gdcreg[1] = 0;
        }
        uint32_t address = i % 2 ? random_word() : boundaries[random_word() % 8];
        check(r, address, random_word(), random_word() & 1);
    }
    assert(original::vga.vram == candidate::vga.vram);
    std::printf("VGA writer: %llu differential cases passed\n", (unsigned long long)cases);
}
