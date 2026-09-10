/* Host smoke test for the vendored Beetle GPU + picograph shim.
 *
 * Drives the GPU exactly as the DTL-H201A module will: GP1/GP0 words in,
 * GPU_Update pacing, VRAM and GPUREAD out. Verifies a fill, a flat
 * triangle (PSX right/bottom-exclusive rule), LoadImage, and StoreImage
 * readback through GPUREAD.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <boolean.h>

#include "gpu.h"
#include "psx.h"

#include "../../src/modules/psx/dtlh201a_boot.h"

/* Module-owned hooks: the test stands in for the dtlh201a module. */
static int irq_gpu_asserts;
static int irq_vblank_asserts;
static int32_t last_event_ts = -1;

void IRQ_Assert(int which, bool asserted)
{
    if (which == 1 && asserted) {
        irq_gpu_asserts++;
    }
    if (which == 0 && asserted) {
        irq_vblank_asserts++;
    }
}

void PSX_SetEventNT(const int type, const int32_t next_timestamp)
{
    (void)type;
    last_event_ts = next_timestamp;
}

void PSX_RequestMLExit(void)
{
}

static int failures;

static void check(const char *what, int ok)
{
    printf("%-40s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) {
        failures++;
    }
}

static int32_t ts;

static void gp0(uint32_t word)
{
    GPU_Write(ts++, 0, word);
}

static void gp1(uint32_t word)
{
    GPU_Write(ts++, 4, word);
}

/* The frame protocol the module will follow: GPU_Update advances video
 * state until scanline 0 is reached (frame complete); the caller then
 * rebases timestamps with GPU_ResetTS and opens the next frame with
 * GPU_StartFrame. gpu.c exports its instance as `PS_GPU GPU`, which is
 * how upstream's own frontend observes frame completion. */
extern PS_GPU GPU;

static EmulateSpecStruct espec;

static void pump(void)
{
    /* Grant the GPU plenty of DrawTimeAvail and advance video state. */
    for (int i = 0; i < 256; i++) {
        ts += 3000;
        GPU_Update(ts);
        if (GPU.sl_zero_reached) {
            GPU_ResetTS();
            ts = 0;
            GPU_StartFrame(&espec);
        }
    }
}

static uint16_t vram_at(unsigned x, unsigned y)
{
    return GPU_get_vram()[(y << 10) | x];
}

int main(void)
{
    check("GPU_Init", GPU_Init(false, 0, 239, 0));
    GPU_Power();

    /* Frame plumbing as the libretro frontend would set it up. */
    static int32_t line_widths[1024];
    MDFN_Surface *surface = MDFN_Surface_New(1024, 1024, 1024);
    check("surface alloc", surface != NULL);
    espec.surface = surface;
    espec.LineWidths = line_widths;
    GPU_StartFrame(&espec);

    gp1(0x00000000u); /* reset */
    uint32_t stat = GPU_Read(ts++, 4);
    check("GPUSTAT after reset == 0x14802000", stat == 0x14802000u);

    /* Draw environment: full VRAM draw area, offset 0. */
    gp0(0xE1000000u);            /* draw mode: texpage 0, dither off */
    gp0(0xE2000000u);            /* texture window: none */
    gp0(0xE3000000u);            /* draw area top-left (0,0) */
    gp0(0xE4000000u | 1023u | (511u << 10)); /* draw area bottom-right */
    gp0(0xE5000000u);            /* draw offset (0,0) */

    /* Fill 64x32 at (32,40) in red. Fill ignores the mask and clip. */
    gp0(0x02000000u | 0x0000FFu); /* color 00BBGGRR = red */
    gp0((40u << 16) | 32u);
    gp0((32u << 16) | 64u);
    pump();
    check("fill inside (32,40) == 0x001F", vram_at(32, 40) == 0x001Fu);
    check("fill inside (95,71) == 0x001F", vram_at(95, 71) == 0x001Fu);
    check("fill outside (96,40) untouched", vram_at(96, 40) == 0x0000u);
    check("fill outside (32,72) untouched", vram_at(32, 72) == 0x0000u);

    /* Flat white opaque triangle (200,100) (250,100) (200,150). */
    gp0(0x20000000u | 0xFFFFFFu);
    gp0((100u << 16) | 200u);
    gp0((100u << 16) | 250u);
    gp0((150u << 16) | 200u);
    pump();
    check("tri interior (210,110) == 0x7FFF", vram_at(210, 110) == 0x7FFFu);
    check("tri top-left vertex covered", vram_at(200, 100) == 0x7FFFu);
    check("tri right edge exclusive", vram_at(250, 100) == 0x0000u);
    check("tri bottom vertex exclusive", vram_at(200, 150) == 0x0000u);
    check("tri outside diagonal", vram_at(240, 140) == 0x0000u);

    /* LoadImage: 4x1 pixels at (500,300). */
    gp0(0xA0000000u);
    gp0((300u << 16) | 500u);
    gp0((1u << 16) | 4u);
    gp0(0x56781234u); /* pixels (500,300)=0x1234 (501,300)=0x5678 */
    gp0(0xDEF09ABCu); /* pixels (502,300)=0x9ABC (503,300)=0xDEF0 */
    pump();
    check("LoadImage px0", vram_at(500, 300) == 0x1234u);
    check("LoadImage px1", vram_at(501, 300) == 0x5678u);
    check("LoadImage px2", vram_at(502, 300) == 0x9ABCu);
    check("LoadImage px3", vram_at(503, 300) == 0xDEF0u);

    /* StoreImage the same 4x1 back through GPUREAD. */
    gp0(0xC0000000u);
    gp0((300u << 16) | 500u);
    gp0((1u << 16) | 4u);
    pump();
    stat = GPU_Read(ts++, 4);
    check("GPUSTAT bit27 (ready to send VRAM)", (stat & (1u << 27)) != 0);
    uint32_t r0 = GPU_Read(ts++, 0);
    uint32_t r1 = GPU_Read(ts++, 0);
    check("StoreImage word0", r0 == 0x56781234u);
    check("StoreImage word1", r1 == 0xDEF09ABCu);
    stat = GPU_Read(ts++, 4);
    check("GPUSTAT bit27 clear after read", (stat & (1u << 27)) == 0);

    /* GP0(1F) raises the GPU IRQ. */
    int before = irq_gpu_asserts;
    gp0(0x1F000000u);
    pump();
    check("GP0(1F) asserted GPU IRQ", irq_gpu_asserts == before + 1);
    check("vblank IRQs seen during pumping", irq_vblank_asserts > 0);
    check("GPU scheduled events", last_event_ts >= 0);

    /* StratixPSX boot triangle: the dtlh201a module queues exactly these
     * words at init (src/modules/psx/dtlh201a_boot.h, word-for-word from
     * pattern_painter.sv). Verify the display setup latches and the
     * Gouraud triangle rasterizes with the right colors at each corner. */
    for (unsigned i = 0; i < sizeof(kDtlh201aBootGp1) / sizeof(kDtlh201aBootGp1[0]); i++)
        gp1(kDtlh201aBootGp1[i]);
    for (unsigned i = 0; i < sizeof(kDtlh201aBootGp0) / sizeof(kDtlh201aBootGp0[0]); i++)
        gp0(kDtlh201aBootGp0[i]);
    pump();

    check("boot: display on", !GPU.DisplayOff);
    check("boot: 320-wide 240p NTSC mode", GPU.DisplayMode == 0x01);
    check("boot: display base 0", GPU.DisplayFB_XStart == 0 && GPU.DisplayFB_YStart == 0);
    check("boot: background black (10,10)", vram_at(10, 10) == 0x0000u);
    check("boot: background black (300,220)", vram_at(300, 220) == 0x0000u);
    {
        uint16_t apex = vram_at(160, 40);
        uint16_t left = vram_at(70, 195);
        uint16_t right = vram_at(250, 195);
        unsigned ar = apex & 31u, ag = (apex >> 5) & 31u, ab = (apex >> 10) & 31u;
        unsigned lr = left & 31u, lg = (left >> 5) & 31u, lb = (left >> 10) & 31u;
        unsigned rr = right & 31u, rg = (right >> 5) & 31u, rb = (right >> 10) & 31u;
        check("boot: apex red-dominant", ar > 20 && ar > ag && ar > ab);
        check("boot: left base green-dominant", lg > 20 && lg > lr && lg > lb);
        check("boot: right base blue-dominant", rb > 20 && rb > rr && rb > rg);
        check("boot: centroid blends all three", vram_at(160, 140) != 0);
    }
    check("boot: flat bottom edge exclusive", vram_at(160, 200) == 0x0000u);

    /* Regression: sparse GPU_Update calls (one per module tick, ~20 ms of
     * emulated time each) must fully retire consumed clocks. The original
     * `gpu_clocks << 16` int32 overflow left clocks in GPUClockCounter,
     * re-emulated forever after (+459 us of update time per tick on
     * hardware). */
    for (int i = 0; i < 8; i++) {
        ts += 500000; /* ~15 ms at 33.8688 MHz: sparse like the module's
                         tick, but under one frame so at most one
                         sl_zero boundary per update */
        GPU_Update(ts);
        if (GPU.sl_zero_reached) {
            GPU_ResetTS();
            ts = 0;
            GPU_StartFrame(&espec);
        }
    }
    check("GPUClockCounter stays fractional after sparse updates",
          GPU.GPUClockCounter < 0x10000u);

    printf("\n%s (%d failure%s)\n", failures ? "SMOKE TEST FAILED" : "SMOKE TEST PASSED",
           failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
