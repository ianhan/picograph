/* Host test for the PSX VRAM tier (packed write-back tiles over PSRAM).
 *
 * Runs the real tier code (psx_vram_tier.cpp compiled with
 * PICOGRAPH_VRAM_TIER_HOST) against a fake PSRAM and checks every access
 * pattern the module uses against a flat reference model: random
 * single-word traffic, sequential fills (LoadImage/FillRect shape),
 * row sweeps (scanout shape), and a full readback that forces every
 * eviction/merge path.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "modules/psx/picograph_vram.h"

static uint8_t fake_psram[PG_VRAM_WORDS * 2u];
static uint16_t reference[PG_VRAM_WORDS];
static unsigned psram_reads, psram_writes;

void pg_test_psram_read(uint32_t address, uint8_t *data, unsigned length)
{
    ++psram_reads;
    memcpy(data, fake_psram + address, length);
}

void pg_test_psram_write(uint32_t address, const uint8_t *data, unsigned length)
{
    ++psram_writes;
    memcpy(fake_psram + address, data, length);
}

static uint32_t rng_state = 0x12345678u;

static uint32_t rng(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state;
}

static int failures;

static void model_write(uint32_t waddr, uint16_t v)
{
    reference[waddr] = v;
    pg_vram_write16(waddr, v);
}

static void model_check(uint32_t waddr, const char *what)
{
    uint16_t got = pg_vram_read16(waddr);
    if (got != reference[waddr]) {
        if (failures < 10) {
            printf("MISMATCH %s at waddr=%lu: got %04x want %04x\n",
                   what, (unsigned long)waddr, got, reference[waddr]);
        }
        failures++;
    }
}

int main(void)
{
    /* Non-zero PSRAM so "never written" readback bugs show. */
    for (uint32_t i = 0; i < sizeof(fake_psram); i++) {
        fake_psram[i] = (uint8_t)(i * 2654435761u >> 24);
    }
    pg_vram_tier_init();
    picograph_psx_vram_clear();
    memset(reference, 0, sizeof(reference));

    unsigned zeros_ok = 1;
    for (uint32_t i = 0; i < sizeof(fake_psram); i++) {
        if (fake_psram[i] != 0) {
            zeros_ok = 0;
            break;
        }
    }
    printf("%-44s %s\n", "clear zeroes backing store", zeros_ok ? "ok" : "FAIL");
    if (!zeros_ok) {
        failures++;
    }

    /* Random single-word traffic: aliasing lines, read-after-write. */
    for (unsigned i = 0; i < 2000000; i++) {
        uint32_t waddr = rng() & (PG_VRAM_WORDS - 1u);
        if (rng() & 1u) {
            model_write(waddr, (uint16_t)rng());
        } else {
            model_check(waddr, "random");
        }
    }
    printf("%-44s %s\n", "2M random ops vs reference", failures ? "FAIL" : "ok");

    // Span writes exercise arbitrary tile/segment edges, VRAM x wrapping,
    // untouched destination pixels and bit 15, against the scalar model.
    for (unsigned i = 0; i < 20000; ++i) {
        unsigned x = rng() & 1023u, y = rng() & 511u;
        unsigned width = rng() % 1025u;
        uint16_t color = rng();
        pg_vram_fill_span(x, y, width, color);
        for (unsigned n = 0; n < width; ++n)
            reference[y * 1024u + ((x + n) & 1023u)] = color;
        for (unsigned n = 0; n < 1024; ++n) model_check(y * 1024u + n, "span edges");
    }

    /* Sequential fills: FillRect/LoadImage shape (full lines, no reads). */
    for (unsigned rect = 0; rect < 64; rect++) {
        uint32_t x0 = rng() % 900u;
        uint32_t y0 = rng() % 450u;
        uint32_t w = 16u + rng() % 120u;
        uint32_t h = 8u + rng() % 60u;
        uint16_t color = (uint16_t)rng();
        for (uint32_t y = y0; y < y0 + h; y++) {
            for (uint32_t x = x0; x < x0 + w; x++) {
                model_write(((y & 511u) << 10) | (x & 1023u), color);
            }
        }
    }
    /* Row sweeps over the filled region: scanout shape. */
    for (uint32_t y = 0; y < 512; y += 3) {
        for (uint32_t x = 0; x < 1024; x += 7) {
            model_check((y << 10) | x, "sweep");
        }
    }
    printf("%-44s %s\n", "fills + scanout sweeps", failures ? "FAIL" : "ok");

    /* Full readback: every word, forcing every eviction/merge. */
    for (uint32_t waddr = 0; waddr < PG_VRAM_WORDS; waddr++) {
        model_check(waddr, "full");
    }
    printf("%-44s %s\n", "full 512K-word readback", failures ? "FAIL" : "ok");

    /* Byte reads used by the 24bpp decode. */
    unsigned byte_ok = 1;
    for (unsigned i = 0; i < 100000; i++) {
        uint32_t ba = rng() & (PG_VRAM_WORDS * 2u - 1u);
        uint8_t want = (uint8_t)(reference[ba >> 1] >> ((ba & 1u) * 8u));
        if (pg_vram_read8(ba) != want) {
            byte_ok = 0;
            failures++;
            break;
        }
    }
    printf("%-44s %s\n", "byte reads (24bpp path)", byte_ok ? "ok" : "FAIL");

    /* The measured workload's framebuffer, palette at row 511, and font
     * texture must coexist despite the 1024-pixel stride. Repeated draws,
     * blending reads and scanout of that working set need no PSRAM I/O.
     */
#if PICOGRAPH_DTLH201A_CACHE_KB >= 176
    picograph_psx_vram_clear();
    memset(reference, 0, sizeof(reference));
    for (unsigned y = 0; y < 53; ++y)
        for (unsigned x = 640; x < 768; ++x)
            model_write(y * 1024u + x, (uint16_t)(y + x));
    for (unsigned x = 0; x < 256; ++x) model_write(511u * 1024u + x, x);
    for (unsigned y = 240; y < 480; ++y)
        for (unsigned x = 0; x < 320; ++x) model_write(y * 1024u + x, x + y);
    psram_reads = psram_writes = 0;
    for (unsigned pass = 0; pass < 3; ++pass) {
        for (unsigned y = 240; y < 480; ++y)
            for (unsigned x = 0; x < 320; ++x) {
                model_check(y * 1024u + x, "resident destination");
                model_write(y * 1024u + x, (uint16_t)(x + y + pass));
            }
        for (unsigned y = 0; y < 53; ++y)
            for (unsigned x = 640; x < 768; ++x) model_check(y * 1024u + x, "resident texture");
        for (unsigned x = 0; x < 256; ++x) model_check(511u * 1024u + x, "resident palette");
    }
    if (psram_reads || psram_writes) ++failures;
    printf("resident framebuffer + font + palette: %u reads, %u writes\n", psram_reads, psram_writes);
    // Switch frames, force all evictions, and check physical backing,
    // including untouched words in partially valid tiles.
    for (unsigned y = 0; y < 240; ++y)
        for (unsigned x = 0; x < 320; ++x) model_write(y * 1024u + x, 0x8000u | x);
    pg_vram_flush();
    if (memcmp(fake_psram, reference, sizeof(fake_psram))) ++failures;
    for (unsigned i = 0; i < PG_VRAM_WORDS; ++i) model_check(i, "page switch");
    pg_vram_write16(511u * 1024u + 1023u, 0xffffu);
    picograph_psx_vram_clear();
    if (pg_vram_read16(511u * 1024u + 1023u) != 0) ++failures;
#endif

    printf("\n%s (%d failure%s)\n", failures ? "VRAM TIER TEST FAILED" : "VRAM TIER TEST PASSED",
           failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
