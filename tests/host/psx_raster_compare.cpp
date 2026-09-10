// Emit complete VRAM plus drawing budgets for flat-vs-tier differential testing.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "gpu.h"
#include "modules/psx/picograph_vram.h"
extern "C" PS_GPU GPU;
static uint8_t backing[PG_VRAM_WORDS * 2];
extern "C" {
void pg_test_psram_read(uint32_t a, uint8_t *p, unsigned n) { memcpy(p, backing + a, n); }
void pg_test_psram_write(uint32_t a, const uint8_t *p, unsigned n) { memcpy(backing + a, p, n); }
void IRQ_Assert(int, bool) {}
void PSX_SetEventNT(int, int32_t) {}
void PSX_RequestMLExit() {}
}
static void gp0(uint32_t v) { GPU_Write(0, 0, v); }
static uint32_t random_state = 0x73453621;
static uint32_t random_word() {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    return random_state ^= random_state << 5;
}
int main(int argc, char **argv) {
    assert(argc == 2);
    assert(GPU_Init(false, 0, 0, 0));
    pg_vram_tier_init();
    GPU_Power();
    for (unsigned a = 0; a < PG_VRAM_WORDS; ++a) {
        uint16_t value = random_word();
#if PICOGRAPH_EXTERNAL_VRAM
        pg_vram_write16(a, value);
#else
        GPU_get_vram()[a] = value;
#endif
    }
    FILE *out = fopen(argv[1], "wb"); assert(out);
    for (unsigned i = 0; i < 512; ++i) {
        GPU.DrawTimeAvail = 32768;
        GPU_Write(0, 4, 0x03000000);
        GPU_Write(0, 4, 0x08000000 | (i & 1 ? 0x24 : 0));
        GPU.field_ram_readout = (i >> 1) & 1;
        gp0(0xe1000000 | ((i % 3) << 7) | ((i & 3) << 5) | (i & 4 ? 0x400 : 0));
        gp0(0xe3000000 | (7 << 10) | 5);
        gp0(0xe4000000 | (500 << 10) | 1010);
        gp0(0xe5000000 | ((i & 8 ? 2040 : 5) << 11) | (i & 16 ? 2040 : 3));
        gp0(0xe6000000 | (i & 3));
        unsigned x = random_word() & 1023, y = random_word() & 511;
        unsigned width = random_word() % 513, height = random_word() % 65;
        gp0((i & 32 ? 0x62000000 : 0x60000000) | (random_word() & 0xffffff));
        gp0((y << 16) | x);
        gp0((height << 16) | width);
        int32_t draw_time = GPU.DrawTimeAvail;
        fwrite(&draw_time, sizeof(draw_time), 1, out);
        GPU.DrawTimeAvail = 32768;
        // Textured 8x8 sprite exercises the unchanged destination paths.
        gp0(0x74000000 | (random_word() & 0xffffff));
        gp0((y << 16) | x);
        gp0(random_word() & 0xffff);
        // Flat triangle exercises native texel writes outside span fills.
        GPU.DrawTimeAvail = 32768;
        gp0(0x20000000 | (random_word() & 0xffffff));
        gp0((y << 16) | x);
        gp0((y << 16) | ((x + 31) & 1023));
        gp0((((y + 23) & 511) << 16) | x);
    }
    for (unsigned a = 0; a < PG_VRAM_WORDS; ++a) {
#if PICOGRAPH_EXTERNAL_VRAM
        uint16_t value = pg_vram_read16(a);
#else
        uint16_t value = GPU_get_vram()[a];
#endif
        fwrite(&value, sizeof(value), 1, out);
    }
    assert(fclose(out) == 0);
}
