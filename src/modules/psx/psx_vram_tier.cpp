// PSRAM backing and replacement for the shared PSX SRAM tile cache.
#include "modules/psx/picograph_vram.h"

#include <cstring>

#ifdef PICOGRAPH_VRAM_TIER_HOST
extern "C" {
void pg_test_psram_read(uint32_t address, uint8_t *data, unsigned length);
void pg_test_psram_write(uint32_t address, const uint8_t *data, unsigned length);
}
#define PG_VRAM_FUNC(name) name
namespace pgvt {
inline void psram_read(uint32_t address, uint8_t *data, unsigned length)
{
    pg_test_psram_read(address, data, length);
}
inline void psram_write(uint32_t address, const uint8_t *data, unsigned length)
{
    pg_test_psram_write(address, data, length);
}
}  // namespace pgvt
using pgvt::psram_read;
using pgvt::psram_write;
#else
#include "pico/platform/sections.h"
#include "picograph/psram.h"
#define PG_VRAM_FUNC(name) __time_critical_func(name)
using picograph::psram_read;
using picograph::psram_write;
#endif

extern "C" {
uint16_t pg_vram_map[PG_VRAM_TILE_COUNT];
PgVramTile pg_vram_tiles[PG_VRAM_CACHE_TILES];
alignas(4) uint16_t pg_vram_cache[PG_VRAM_CACHE_TILES * PG_VRAM_TILE_WORDS];
uint32_t pg_vram_row_dirty[512u / 32u];
}

namespace {
unsigned next_victim;
uint16_t vram_sentinel[8];

uint32_t segment_address(unsigned tile, unsigned segment)
{
    unsigned row = (tile >> 5) * 8u + segment / 4u;
    unsigned col = (tile & 31u) * 32u + (segment & 3u) * 8u;
    return (row * 1024u + col) * 2u;
}

void PG_VRAM_FUNC(merge_segment)(unsigned slot, unsigned segment)
{
    auto &meta = pg_vram_tiles[slot];
    uint16_t *cached = &pg_vram_cache[slot * PG_VRAM_TILE_WORDS + segment * 8u];
    alignas(4) uint16_t fetched[8];
    psram_read(segment_address(meta.tile, segment), (uint8_t *)fetched, sizeof(fetched));
    for (unsigned w = 0; w < 8; ++w)
        if (!(meta.valid[segment] & (1u << w))) cached[w] = fetched[w];
    meta.valid[segment] = 0xffu;
}

void PG_VRAM_FUNC(flush_tile)(unsigned slot)
{
    auto &meta = pg_vram_tiles[slot];
    uint32_t dirty = meta.dirty;
    while (dirty) {
        unsigned first = (unsigned)__builtin_ctz(dirty);
        unsigned end = first + 1u;
        // Adjacent segments in a tile row are also contiguous in PSRAM.
        while ((end & 3u) && (dirty & (1u << end))) ++end;
        for (unsigned s = first; s < end; ++s) {
            if (meta.valid[s] != 0xffu) merge_segment(slot, s);
            dirty &= ~(1u << s);
        }
        psram_write(segment_address(meta.tile, first),
                    (const uint8_t *)&pg_vram_cache[slot * PG_VRAM_TILE_WORDS + first * 8u],
                    (end - first) * 16u);
    }
    meta.dirty = 0;
}

unsigned PG_VRAM_FUNC(allocate_tile)(unsigned tile)
{
    while (pg_vram_tiles[next_victim].used) {
        pg_vram_tiles[next_victim].used = 0;
        if (++next_victim == PG_VRAM_CACHE_TILES) next_victim = 0;
    }
    unsigned slot = next_victim;
    if (++next_victim == PG_VRAM_CACHE_TILES) next_victim = 0;
    auto &meta = pg_vram_tiles[slot];
    flush_tile(slot);
    if (meta.tile != PG_VRAM_INVALID_SLOT) pg_vram_map[meta.tile] = PG_VRAM_INVALID_SLOT;
    std::memset(meta.valid, 0, sizeof(meta.valid));
    meta.tile = tile;
    meta.used = 1;
    pg_vram_map[tile] = slot;
    return slot;
}
}

extern "C" {
void PG_VRAM_FUNC(pg_vram_fill_span)(uint32_t x, uint32_t y, uint32_t count, uint16_t value)
{
    if (!count) return;
    y &= 511u;
    pg_vram_row_dirty[y >> 5] |= 1u << (y & 31u);
    while (count) {
        x &= 1023u;
        unsigned waddr = (y << 10) | x;
        unsigned tile = pg_vram_tile(waddr);
        unsigned slot = pg_vram_map[tile];
        if (slot == PG_VRAM_INVALID_SLOT) slot = allocate_tile(tile);
        unsigned offset = pg_vram_offset(waddr);
        unsigned n = 32u - (x & 31u);
        if (n > count) n = count;
        uint16_t *dest = &pg_vram_cache[slot * PG_VRAM_TILE_WORDS + offset];
        for (unsigned i = 0; i < n; ++i) dest[i] = value;
        auto &meta = pg_vram_tiles[slot];
        unsigned end = offset + n;
        for (unsigned pos = offset; pos < end;) {
            unsigned bits = 8u - (pos & 7u);
            if (bits > end - pos) bits = end - pos;
            meta.valid[pos >> 3] |= ((1u << bits) - 1u) << (pos & 7u);
            meta.dirty |= 1u << (pos >> 3);
            pos += bits;
        }
        meta.used = 1;
        x += n;
        count -= n;
    }
}
uint16_t PG_VRAM_FUNC(pg_vram_miss_read)(uint32_t waddr)
{
    unsigned tile = pg_vram_tile(waddr);
    unsigned slot = pg_vram_map[tile];
    if (slot == PG_VRAM_INVALID_SLOT) slot = allocate_tile(tile);
    merge_segment(slot, pg_vram_offset(waddr) >> 3);
    pg_vram_tiles[slot].used = 1;
    return pg_vram_cache[slot * PG_VRAM_TILE_WORDS + pg_vram_offset(waddr)];
}
void PG_VRAM_FUNC(pg_vram_miss_write)(uint32_t waddr, uint16_t value)
{
    allocate_tile(pg_vram_tile(waddr));
    pg_vram_write16(waddr, value);
}
void pg_vram_flush(void)
{
    for (unsigned slot = 0; slot < PG_VRAM_CACHE_TILES; ++slot) flush_tile(slot);
}
void pg_vram_tier_init(void)
{
    std::memset(pg_vram_map, 0xff, sizeof(pg_vram_map));
    std::memset(pg_vram_tiles, 0, sizeof(pg_vram_tiles));
    for (auto &meta : pg_vram_tiles) meta.tile = PG_VRAM_INVALID_SLOT;
    next_victim = 0;
    std::memset(pg_vram_row_dirty, 0xff, sizeof(pg_vram_row_dirty));
}
void picograph_psx_vram_clear(void)
{
    static uint8_t zeros[512];
    std::memset(zeros, 0, sizeof(zeros));
    for (uint32_t addr = 0; addr < PG_VRAM_WORDS * 2u; addr += sizeof(zeros))
        psram_write(addr, zeros, sizeof(zeros));
    pg_vram_tier_init();
}
uint16_t *picograph_psx_vram_alloc(uint8_t shift)
{
    return shift == 0 ? vram_sentinel : nullptr;
}
}
