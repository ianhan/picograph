#ifndef PICOGRAPH_PSX_VRAM_H
#define PICOGRAPH_PSX_VRAM_H

/* Full 1024x512 PSX VRAM backed by PSRAM, with packed 32x8-pixel tiles
 * resident in SRAM. A VRAM-to-slot map removes the framebuffer-stride
 * conflicts of a linear direct-mapped cache. A 320x240 drawing surface
 * occupies 150 KiB regardless of its position in VRAM.
 *
 * Only core 0 accesses this tier. All rasterization, textures, transfers
 * and scanout use these same accessors. Per-eight-pixel validity masks
 * let writes allocate without reading PSRAM, preserving unwritten pixels
 * on a later read or eviction. Replacement is a second-chance clock.
 */
#include <stdint.h>

#ifdef PICOGRAPH_EXTERNAL_VRAM
#undef __SSE2__
#undef GPU_HAVE_NEON
#undef __ARM_NEON
#undef __ARM_NEON__
#endif

#ifdef __cplusplus
extern "C" {
#endif

#ifndef PICOGRAPH_DTLH201A_CACHE_KB
#define PICOGRAPH_DTLH201A_CACHE_KB 176
#endif
#if PICOGRAPH_DTLH201A_CACHE_KB < 16 || PICOGRAPH_DTLH201A_CACHE_KB > 256
#error "PICOGRAPH_DTLH201A_CACHE_KB out of range (16..256)"
#endif
#define PG_VRAM_WORDS (1024u * 512u)
#define PG_VRAM_TILE_WORDS 256u
#define PG_VRAM_TILE_COUNT 2048u
#define PG_VRAM_CACHE_TILES (PICOGRAPH_DTLH201A_CACHE_KB * 2u)
#define PG_VRAM_INVALID_SLOT 0xffffu

typedef struct {
    uint32_t dirty;       /* One bit per eight-pixel segment. */
    uint16_t tile;
    uint8_t used;
    uint8_t valid[32];    /* One bit per pixel; no read on write allocation. */
} PgVramTile;

extern uint16_t pg_vram_map[PG_VRAM_TILE_COUNT];
extern PgVramTile pg_vram_tiles[PG_VRAM_CACHE_TILES];
extern uint16_t pg_vram_cache[PG_VRAM_CACHE_TILES * PG_VRAM_TILE_WORDS];
extern uint32_t pg_vram_row_dirty[512u / 32u];

uint16_t pg_vram_miss_read(uint32_t waddr);
void pg_vram_miss_write(uint32_t waddr, uint16_t value);
void pg_vram_tier_init(void);
void pg_vram_flush(void);
void pg_vram_fill_span(uint32_t x, uint32_t y, uint32_t count, uint16_t value);
void picograph_psx_vram_clear(void);
uint16_t *picograph_psx_vram_alloc(uint8_t shift);

static inline uint32_t pg_vram_tile(uint32_t waddr)
{
    return ((waddr >> 13) << 5) | ((waddr >> 5) & 31u);
}
static inline uint32_t pg_vram_offset(uint32_t waddr)
{
    return ((waddr >> 5) & 224u) | (waddr & 31u);
}
static inline uint16_t pg_vram_read16(uint32_t waddr)
{
    uint32_t slot = pg_vram_map[pg_vram_tile(waddr)];
    uint32_t offset = pg_vram_offset(waddr);
    if (slot != PG_VRAM_INVALID_SLOT &&
        (pg_vram_tiles[slot].valid[offset >> 3] & (1u << (offset & 7u)))) {
        pg_vram_tiles[slot].used = 1;
        return pg_vram_cache[slot * PG_VRAM_TILE_WORDS + offset];
    }
    return pg_vram_miss_read(waddr);
}
static inline void pg_vram_write16(uint32_t waddr, uint16_t value)
{
    uint32_t row = waddr >> 10;
    pg_vram_row_dirty[row >> 5] |= 1u << (row & 31u);
    uint32_t slot = pg_vram_map[pg_vram_tile(waddr)];
    uint32_t offset = pg_vram_offset(waddr);
    if (slot != PG_VRAM_INVALID_SLOT) {
        pg_vram_cache[slot * PG_VRAM_TILE_WORDS + offset] = value;
        pg_vram_tiles[slot].valid[offset >> 3] |= (uint8_t)(1u << (offset & 7u));
        pg_vram_tiles[slot].dirty |= 1u << (offset >> 3);
        pg_vram_tiles[slot].used = 1;
        return;
    }
    pg_vram_miss_write(waddr, value);
}
static inline uint8_t pg_vram_read8(uint32_t byte_addr)
{
    uint16_t word = pg_vram_read16((byte_addr >> 1) & (PG_VRAM_WORDS - 1u));
    return (uint8_t)(word >> ((byte_addr & 1u) * 8u));
}

#ifdef PICOGRAPH_EXTERNAL_VRAM
#define vram_fetch(gpu, x, y) pg_vram_read16((((uint32_t)(y) & 511u) << 10) | ((uint32_t)(x) & 1023u))
#define texel_fetch(gpu, x, y) vram_fetch(gpu, x, y)
#define vram_put(gpu, x, y, v) pg_vram_write16((((uint32_t)(y) & 511u) << 10) | ((uint32_t)(x) & 1023u), (uint16_t)(v))
#endif
#ifdef __cplusplus
}
#endif
#endif
