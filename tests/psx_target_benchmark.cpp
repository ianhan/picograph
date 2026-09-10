// Opt-in boot benchmark, before ISA core 1 starts. Uses the real GPU and
// PSRAM transport; results survive GPU_Power in SRAM for read-only SWD.
#include <cstdint>
#include "hardware/timer.h"
#include "modules/psx/picograph_vram.h"
#include "gpu.h"
extern "C" PS_GPU GPU;

struct PsxBenchmark {
    uint32_t magic, done, cache_kb, errors;
    uint32_t hot_us[4];
    uint32_t flip_us[8];
    uint32_t wide_us[4];
    uint32_t read_us[16];
};
extern "C" {
volatile PsxBenchmark picograph_psx_benchmark = {0x5053424du};
}

static uint32_t rectangle(unsigned y, unsigned width, unsigned color, unsigned sample)
{
    GPU.DrawTimeAvail = 32768;
    GPU_Write(0, 0, 0xe3000000u | (y << 10));
    GPU_Write(0, 0, 0xe4000000u | ((y + 239) << 10) | (width - 1));
    GPU_Write(0, 0, 0xe5000000u | (y << 11));
    GPU_Write(0, 0, 0xe100060au);
    GPU_Write(0, 0, 0xe2000000u);
    GPU_Write(0, 0, 0xe6000000u);
    uint32_t start = time_us_32();
    GPU_Write(0, 0, 0x60000000u | color);
    GPU_Write(0, 0, 0);
    GPU_Write(0, 0, 0x00f00000u | width);
    uint32_t elapsed = time_us_32() - start;
    uint32_t read_start = time_us_32();
    uint16_t expected = ((color >> 3) & 31u) | ((color >> 6) & 992u) | ((color >> 9) & 31744u);
    // Full scanout/readback, outside the timed draw. Catch PSRAM writes or
    // cache aliases corrupting even a single destination pixel.
    for (unsigned row = y; row < y + 240; ++row)
        for (unsigned x = 0; x < width; ++x)
            if (pg_vram_read16(row * 1024 + x) != expected)
                picograph_psx_benchmark.errors = picograph_psx_benchmark.errors + 1;
    if (sample < 16) picograph_psx_benchmark.read_us[sample] = time_us_32() - read_start;
    return elapsed;
}

extern "C" void picograph_psx_run_benchmark(void)
{
    picograph_psx_benchmark.cache_kb = PICOGRAPH_DTLH201A_CACHE_KB;
    rectangle(0, 320, 0x78783c, 16); // Warm the working surface.
    for (unsigned i = 0; i < 4; ++i)
        picograph_psx_benchmark.hot_us[i] = rectangle(0, 320, 0x78783c + (i + 1) * 0x030509, i);
    for (unsigned i = 0; i < 8; ++i)
        picograph_psx_benchmark.flip_us[i] = rectangle((i & 1) ? 0 : 240, 320, 0x78783c + (i + 1) * 0x030509, i + 4);
    for (unsigned i = 0; i < 4; ++i)
        picograph_psx_benchmark.wide_us[i] = rectangle((i & 1) ? 0 : 240, 512, 0x78783c + (i + 1) * 0x030509, i + 12);
    picograph_psx_benchmark.done = 1;
}
