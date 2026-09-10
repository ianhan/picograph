// Behavioral flow tests for the DTL-H201A bridge: drives the exact board
// logic (modules/psx/dtlh201a_bridge.h) + vendored Beetle GPU + VRAM tier
// with LIBGPU-shaped call flows, byte-by-byte through the 0x1340 window,
// with poll budgets — so flow-control starvation, deadlocks, and GP0
// stream desynchronization fail here instead of on the bench.
//
// Core-0 concurrency is simulated: bounded waits inside the bridge
// (DTL_BRIDGE_RELAX) step the simulated core 0, so IOCHRDY-stretch paths
// make progress exactly as the real second core would provide.

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "gpu.h"
#include "psx.h"

extern "C" {
#include "irq.h"
}

/* ---- fake PSRAM for the VRAM tier -------------------------------------- */

static uint8_t fake_psram[1024 * 1024];

extern "C" void pg_test_psram_read(uint32_t address, uint8_t *data, unsigned length)
{
    memcpy(data, fake_psram + address, length);
}

extern "C" void pg_test_psram_write(uint32_t address, const uint8_t *data, unsigned length)
{
    memcpy(fake_psram + address, data, length);
}

/* ---- fake time + simulated core 0 -------------------------------------- */

static uint32_t fake_now_us;
static bool relax_steps_core0 = true;
// Device regressions install the real module timing/service path here.
static void (*core0_service)(unsigned us);
static void core0_step(unsigned us);

static uint32_t fake_time_us()
{
    return fake_now_us;
}

static void host_relax()
{
    if (relax_steps_core0) {
        core0_step(50);
    }
}

#define DTL_BRIDGE_RELAX() host_relax()
#define DTL_BRIDGE_TIME_US() fake_time_us()
#include "modules/psx/dtlh201a_bridge.h"
#if PICOGRAPH_PSX_DEBUG
extern "C" { PsxDebug picograph_psx_debug = {}; }
#endif

/* ---- frame plumbing ------------------------------------------------------ */

static uint32_t surface_pixels[1024 * 4];
static int32_t line_widths[576];
static MDFN_Surface surface;
static EmulateSpecStruct espec;

static bool in_core0;

static void core0_step(unsigned us)
{
    if (in_core0) {
        return;
    }
    in_core0 = true;
    if (core0_service) {
        core0_service(us);
        in_core0 = false;
        return;
    }
    fake_now_us += us;
    static uint64_t accum;
    accum += (uint64_t)us * 338688u;
    dtl::state.ts += (int32_t)(accum / 10000u);
    accum %= 10000u;
    dtl::drain_cmd_ring();
    GPU_Update(dtl::state.ts);
    if (GPU.sl_zero_reached) {
        GPU_ResetTS();
        dtl::state.ts = 0;
        GPU_StartFrame(&espec);
    }
    dtl::fill_prefetch();
    dtl::refresh_shadows();
    in_core0 = false;
}

/* ---- module-owned GPU hooks --------------------------------------------- */

extern "C" void IRQ_Assert(int which, bool asserted)
{
    if (which == IRQ_VBLANK) {
        static bool prev;
        if (asserted && !prev) {
            dtl::state.vbl_latch = 1;
            if (dtl::state.legacy_armed) {
                dtl::state.legacy_pending = 1;
            }
        }
        prev = asserted;
    }
}

extern "C" void PSX_SetEventNT(const int type, const int32_t next_timestamp)
{
    (void)type;
    (void)next_timestamp;
}

extern "C" void PSX_RequestMLExit(void) {}

/* ---- host-side port access (the DLL's view) ------------------------------ */

static void outb(unsigned off, uint8_t v)
{
    dtl::io_write((uint16_t)(0x1340 + off), v);
}

static uint8_t inb(unsigned off)
{
    uint8_t d = 0;
    dtl::io_read((uint16_t)(0x1340 + off), &d);
    return d;
}

static void out16(unsigned off, uint16_t v)
{
    outb(off, (uint8_t)v);
    outb(off + 1, (uint8_t)(v >> 8));
}

static uint16_t in16(unsigned off)
{
    uint16_t lo = inb(off);
    return (uint16_t)(lo | ((uint16_t)inb(off + 1) << 8));
}

static void gp0(uint32_t w)
{
    out16(2, (uint16_t)(w >> 16));
    out16(0, (uint16_t)w);
}

static void gp1(uint32_t w)
{
    out16(6, (uint16_t)(w >> 16));
    out16(4, (uint16_t)w);
}

static uint32_t stat32()
{
    uint16_t lo = in16(4);
    uint16_t hi = in16(6);
    return (uint32_t)lo | ((uint32_t)hi << 16);
}

static uint32_t gpuread32()
{
    uint16_t lo = in16(0);
    uint16_t hi = in16(2);
    return (uint32_t)lo | ((uint32_t)hi << 16);
}

// Poll the DLL's hot flow-control port (B+6, GPUSTAT high half) for a mask
// bit, stepping core 0 between polls. Returns polls used, -1 on budget
// exhaustion.
static int poll_hi(uint16_t mask, int budget)
{
    for (int i = 0; i < budget; i++) {
        if (in16(6) & mask) {
            return i;
        }
        core0_step(50);
    }
    return -1;
}

static int failures;

static void check(const char *what, bool ok)
{
    printf("%-52s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) {
        failures++;
    }
}

static uint16_t vram_at(unsigned x, unsigned y)
{
    return pg_vram_read16(((y & 511u) << 10) | (x & 1023u));
}

static uint32_t vram_checksum()
{
    uint32_t h = 2166136261u;
    for (uint32_t w = 0; w < PG_VRAM_WORDS; w++) {
        h ^= pg_vram_read16(w);
        h *= 16777619u;
    }
    return h;
}

static void pump_ms(unsigned ms)
{
    for (unsigned i = 0; i < ms * 4; i++) {
        core0_step(250);
    }
}

/* ---- the command stream used by the differential desync test ------------- */

static const uint32_t kXY = 1;  // marker for readability below

static void emit_stream(void (*put0)(uint32_t), void (*put1)(uint32_t))
{
    // A sprite-editor-shaped workload: environment churn, texture upload,
    // sprites, quads, polylines with terminators, fills — the mix that
    // desynchronizes if any word is lost, duplicated, or reordered.
    (void)kXY;
    put1(0x02000000u);
    put0(0xE1000600u);  // dither on, draw-to-display
    put0(0xE2000000u);
    put0(0xE3000000u);
    put0(0xE4000000u | 1023u | (511u << 10));
    put0(0xE5000000u);
    put0(0xE6000000u);

    // CLUT + 4bpp texture at (640,0): 64x16 texture = 16 words/row.
    put0(0xA0000000u);
    put0((0u << 16) | 640u);
    put0((17u << 16) | 16u);
    for (unsigned i = 0; i < (16u * 17u) / 2u; i++) {
        put0(0x12345678u + i * 0x01010101u);
    }

    for (unsigned n = 0; n < 40; n++) {
        unsigned bx = (n * 7u) % 240u;
        unsigned by = (n * 11u) % 180u;

        // flat rect fill
        put0(0x60000000u | (0x101010u + n * 0x030201u));
        put0((by << 16) | bx);
        put0((9u << 16) | 13u);

        // 16x16 sprite, textured (clut at 640,16)
        put0(0xE1000608u | ((n & 1u) << 4));  // vary texpage y
        put0(0x7C808080u);
        put0(((by + 3u) << 16) | (bx + 2u));
        put0((((640u >> 4) + ((16u >> 4) << 6)) << 16) | 0x0000u);

        // gouraud triangle
        put0(0x300000FFu);
        put0((by << 16) | (bx + 20u));
        put0(0x0000FF00u);
        put0(((by + 30u) << 16) | bx);
        put0(0x00FF0000u);
        put0(((by + 30u) << 16) | (bx + 40u));

        // textured gouraud quad
        put0(0x3C8080FFu);
        put0((by << 16) | bx);
        put0(0x00000000u | ((640u >> 4) + ((0u >> 4) << 6)) << 16);
        put0(0x0080FF80u);
        put0((by << 16) | (bx + 24u));
        put0((0u << 16) | 0x1800u);
        put0(0x00FF8080u);
        put0(((by + 24u) << 16) | bx);
        put0((0u << 16) | 0x0018u);
        put0(0x00FFFFFFu);
        put0(((by + 24u) << 16) | (bx + 24u));
        put0((0u << 16) | 0x1818u);

        // polyline with terminator at a varying position
        put0(0x48FF00FFu);
        put0((by << 16) | bx);
        put0(((by + 5u) << 16) | (bx + 5u));
        if (n & 1u) {
            put0(((by + 9u) << 16) | (bx + 1u));
        }
        put0(0x55555555u);

        // occasional display churn mid-stream, like a tool would
        if ((n % 8u) == 0u) {
            put1(0x05000000u | ((n & 3u) << 10));
            put1(0x05000000u);
        }
    }
}

static void feed0_direct(uint32_t w)
{
    // The known-good reference feeder: same safety policy, no bridge.
    while (!dtl::gp0_can_feed()) {
        fake_now_us += 250;
        static uint64_t accum;
        accum += 250ull * 338688u;
        dtl::state.ts += (int32_t)(accum / 10000u);
        accum %= 10000u;
        GPU_Update(dtl::state.ts);
        if (GPU.sl_zero_reached) {
            GPU_ResetTS();
            dtl::state.ts = 0;
            GPU_StartFrame(&espec);
        }
    }
    GPU_Write(dtl::state.ts, 0, w);
}

static void feed1_direct(uint32_t w)
{
    if (((w >> 24) == 0x10u) && ((w & 0xfu) == 7u)) {
        return;  // mirror the bridge's board-conformance filter
    }
    GPU_Write(dtl::state.ts, 4, w);
}

static unsigned bridge_stall_interval;
static unsigned bridge_word_count;

static void feed0_bridge(uint32_t w)
{
    gp0(w);
    if (bridge_stall_interval && (++bridge_word_count % bridge_stall_interval) == 0) {
        core0_step(200);
    }
}

static void feed1_bridge(uint32_t w)
{
    gp1(w);
    if (bridge_stall_interval && (++bridge_word_count % bridge_stall_interval) == 0) {
        core0_step(200);
    }
}

static void reset_world()
{
    memset(fake_psram, 0, sizeof(fake_psram));
    pg_vram_tier_init();
    picograph_psx_vram_clear();
    GPU_Power();
    GPU_StartFrame(&espec);
    dtl::state.ts = 0;
    // Drain any leftover bridge state.
    memset((void *)&dtl::state, 0, sizeof(dtl::state));
    dtl::refresh_shadows();
}

int main(void)
{
    pg_vram_tier_init();

    surface.pixels = surface_pixels;
    surface.w = 1024;
    surface.h = 4;
    surface.pitchinpix = 1024;
    memset(&espec, 0, sizeof(espec));
    espec.surface = &surface;
    espec.LineWidths = line_widths;

    check("GPU_Init", GPU_Init(false, 0, 0, 0));
    GPU_Power();
    GPU_StartFrame(&espec);
    dtl::refresh_shadows();

    /* -- board probe: AssertAboard() ------------------------------------- */
    outb(0xE, 0x2A);
    outb(0xE, 0x55);
    outb(0xE, 0x9A);
    outb(0xE, 0xEE);
    check("signature bank 2A/15/1A",
          inb(0x8) == 0x2A && inb(0xA) == 0x15 && inb(0xC) == 0x1A);

    /* -- GPUSTAT reset value through the port protocol -------------------- */
    gp1(0x00000000u);
    pump_ms(2);
    // Bit 31 is the live displayed-line parity — variable by nature.
    check("GPUSTAT after reset == 0x14802000", (stat32() & 0x7FFFFFFFu) == 0x14802000u);

    /* -- boot triangle stream + display geometry from GP1(06)/(07) -------- */
    {
        static const uint32_t boot_gp1[] = {0x00000000u, 0x04000000u, 0x05000000u,
                                            0x06C60260u, 0x0703FC10u, 0x08000001u,
                                            0x03000000u};
        static const uint32_t boot_gp0[] = {
            0xE1000400u, 0xE2000000u, 0xE3000000u,
            0xE4000000u | (239u << 10) | 319u, 0xE5000000u, 0xE6000000u,
            0x02000000u, 0x00000000u, (240u << 16) | 320u,
            0x300000FFu, (30u << 16) | 160u, 0x0000FF00u,
            (200u << 16) | 60u, 0x00FF0000u, (200u << 16) | 260u};
        for (uint32_t w : boot_gp1) {
            gp1(w);
        }
        for (uint32_t w : boot_gp0) {
            gp0(w);
        }
        pump_ms(40);
        dtl::DisplayGeometry g = dtl::display_geometry();
        // The boot painter's GP1(07) is 0x10..0xFF: 239 visible lines.
        check("boot geometry 320x239p from display ranges",
              g.width == 320 && g.height == 239 && g.scale == 2 && !g.interlaced);
        uint16_t apex = vram_at(160, 40);
        check("boot triangle rendered through the bridge",
              (apex & 31u) > 20u && vram_at(10, 10) == 0);
    }

    /* -- PutDispEnv: the resolution-setting regression scenario ----------- */
    {
        int worst = 0;
        static const uint32_t seq[] = {0x03000001u, 0x05000000u, 0x06C60260u,
                                       0x0703FC10u, 0x08000027u, 0x03000000u};
        bool ok = true;
        for (uint32_t w : seq) {
            int polls = poll_hi(0x0400, 200);  // DLL gates commands on bit 26
            if (polls < 0) {
                ok = false;
                break;
            }
            if (polls > worst) {
                worst = polls;
            }
            gp1(w);
        }
        pump_ms(5);
        dtl::DisplayGeometry g = dtl::display_geometry();
        check("PutDispEnv 640x480i completes within poll budget", ok);
        printf("    (worst flow-control poll count: %d)\n", worst);
        // 239 range lines x 2 fields.
        check("geometry 640x478i", g.width == 640 && g.height == 478 &&
                                       g.scale == 1 && g.interlaced);
    }

    /* -- display ranges narrow the visible window ------------------------- */
    {
        gp1(0x08000001u);                          // back to 320 mode
        gp1(0x06000000u | (0x260u + 160u * 8u) << 12 | 0x260u);
        gp1(0x07000000u | (0x10u + 100u) << 10 | 0x10u);
        pump_ms(2);
        dtl::DisplayGeometry g = dtl::display_geometry();
        check("GP1(06) narrows width to 160", g.width == 160);
        check("GP1(07) narrows height to 100", g.height == 100);
        gp1(0x06C60260u);
        gp1(0x0703FC10u);
        pump_ms(2);
    }

    /* -- LoadImage with per-block flow-control polls ----------------------- */
    {
        bool budget_ok = true;
        gp0(0xA0000000u);
        gp0((100u << 16) | 400u);
        gp0((16u << 16) | 32u);
        for (unsigned i = 0; i < (32u * 16u) / 2u; i++) {
            if ((i & 7u) == 0u && poll_hi(0x1000, 200) < 0) {
                budget_ok = false;
                break;
            }
            uint32_t px0 = 0x8000u | (i * 2u + 1u);
            uint32_t px1 = 0x8000u | (i * 2u + 2u);
            gp0(px0 | (px1 << 16));
        }
        pump_ms(10);
        bool data_ok = true;
        for (unsigned i = 0; i < 32u * 16u; i++) {
            unsigned x = 400u + (i % 32u);
            unsigned y = 100u + (i / 32u);
            if (vram_at(x, y) != (0x8000u | (i + 1u))) {
                data_ok = false;
                break;
            }
        }
        check("LoadImage streams within poll budget", budget_ok);
        check("LoadImage data lands exactly", data_ok);
    }

    /* -- StoreImage with per-word polls + bit 27 lifecycle ------------------ */
    {
        gp0(0xC0000000u);
        gp0((100u << 16) | 400u);
        gp0((16u << 16) | 32u);
        bool budget_ok = true;
        bool data_ok = true;
        for (unsigned i = 0; i < (32u * 16u) / 2u; i++) {
            if (poll_hi(0x0800, 200) < 0) {
                budget_ok = false;
                break;
            }
            uint32_t w = gpuread32();
            uint32_t want = (0x8000u | (i * 2u + 1u)) | ((0x8000u | (i * 2u + 2u)) << 16);
            if (w != want) {
                data_ok = false;
                break;
            }
        }
        pump_ms(2);
        check("StoreImage readback within poll budget", budget_ok);
        check("StoreImage data matches", data_ok);
        check("bit 27 clear after last word", (in16(6) & 0x0800u) == 0);
    }

    /* -- GPUInfo through the window + board's index-7 behavior ------------- */
    {
        gp0(0xE3000000u | (20u << 10) | 10u);
        pump_ms(1);
        gp1(0x10000003u);
        uint32_t tl = gpuread32();
        check("GPUInfo(3) returns draw area TL", (tl & 0xFFFFFu) == ((20u << 10) | 10u));
        gp1(0x10000007u);
        pump_ms(1);
        uint32_t v7 = gpuread32();
        check("GPUInfo(7) preserves GPUREAD (board behavior)",
              (v7 & 0xFFFFFu) == ((20u << 10) | 10u));
    }

    /* -- GP1 6-bit mirror decode (board: bits 29:24) ------------------------ */
    {
        gp1(0x45000000u | 320u | (240u << 10));  // mirror of GP1(05)
        pump_ms(2);
        dtl::DisplayGeometry g = dtl::display_geometry();
        check("GP1(0x45) mirrors GP1(05) display address",
              g.fbx == 320 && g.fby == 240);
        gp1(0x05000000u);
        pump_ms(2);
    }

    /* -- GPUInfo 3-bit index aliasing (board behavior) ----------------------- */
    {
        gp0(0xE2000000u | 0x357ABu);  // texture window register
        pump_ms(1);
        gp1(0x1000000Au);  // idx 0xA & 7 = 2 -> texture window on the board
        pump_ms(1);
        uint32_t tw = gpuread32();
        check("GPUInfo(0xA) aliases to texture window", (tw & 0xFFFFFu) == 0x357ABu);
        gp1(0x10000003u);
        pump_ms(1);
        uint32_t seed = gpuread32();
        gp1(0x10000008u);  // idx 8 -> preserved on the board
        pump_ms(1);
        check("GPUInfo(8) preserves GPUREAD", gpuread32() == seed);
        gp0(0xE2000000u);
        pump_ms(1);
    }

    /* -- ResetGraph(1) recovers an abandoned LoadImage ---------------------- */
    {
        gp0(0xA0000000u);
        gp0((300u << 16) | 200u);
        gp0((2u << 16) | 16u);
        gp0(0xDEADBEEFu);  // 1 of 16 data words, then the host gives up
        pump_ms(2);
        gp1(0x02000000u);
        gp1(0x01000000u);
        pump_ms(2);
        check("ResetGraph(1) clears the stuck transfer", GPU.InCmd == INCMD_NONE);
        // Blue rect inside the (boot-painter) draw area proves the parser
        // is realigned after recovery.
        gp0(0x60FF0000u);
        gp0((60u << 16) | 200u);
        gp0((4u << 16) | 8u);
        pump_ms(5);
        bool realigned = vram_at(200, 60) == 0x7C00u;
        check("stream realigned after recovery", realigned);
    }

    /* -- vblank latch + legacy IRQ arm/ack ---------------------------------- */
    {
        outb(9, 0);  // arm + ack
        check("latch clear after ack", (inb(9) & 1u) == 0);
        pump_ms(40); // more than one frame
        check("vblank latch set after a frame", (inb(9) & 1u) == 1);
        check("legacy IRQ pending while armed", dtl::state.legacy_pending == 1);
        outb(9, 0);
        check("ack clears latch and pending",
              (inb(9) & 1u) == 0 && dtl::state.legacy_pending == 0);
    }

    /* -- 24bpp display decode ------------------------------------------------ */
    {
        // 4 pixels of raw 24bpp = 6 halfwords starting at (600,200).
        static const uint8_t rgb[12] = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60,
                                        0x70, 0x80, 0x90, 0xA0, 0xB0, 0xC0};
        gp0(0xA0000000u);
        gp0((200u << 16) | 600u);
        gp0((1u << 16) | 6u);
        for (unsigned i = 0; i < 3; i++) {
            uint32_t w = rgb[i * 4] | (rgb[i * 4 + 1] << 8) |
                         ((uint32_t)rgb[i * 4 + 2] << 16) |
                         ((uint32_t)rgb[i * 4 + 3] << 24);
            gp0(w);
        }
        pump_ms(5);
        gp1(0x05000000u | 600u | (200u << 10));
        gp1(0x08000011u);  // 320-mode, 24bpp
        pump_ms(2);
        dtl::DisplayGeometry g = dtl::display_geometry();
        static uint32_t out[1024];
        dtl::decode_display_line(g, 0, out,
                                 [](uint8_t r, uint8_t gg, uint8_t b) -> uint32_t {
                                     return ((uint32_t)r << 16) | ((uint32_t)gg << 8) | b;
                                 });
        check("24bpp decode pixel 0", out[0] == 0x102030u);
        check("24bpp decode pixel 3", out[3] == 0xA0B0C0u);
        gp1(0x08000001u);
        gp1(0x05000000u);
        pump_ms(2);
    }

    /* -- GP1 bypasses a blocked GP0 backlog (board: GP1 skips fifoIn) ------- */
    {
        reset_world();
        gp1(0x00000000u);
        pump_ms(2);
        gp0(0xE1000600u);
        gp0(0xE3000000u | (7u << 10) | 9u);  // draw area TL = (9,7)
        gp0(0xE4000000u | 1023u | (511u << 10));
        gp0(0xE6000000u);
        pump_ms(2);

        // Queue far more GPU time than the drain can retire: 400 large
        // shaded triangles, pushed without stepping core 0, sit in the
        // ring gated by DrawTimeAvail — the board-equivalent of a
        // backed-up fifoIn.
        for (unsigned n = 0; n < 400; ++n) {
            gp0(0x300000FFu);
            gp0((0u << 16) | 0u);
            gp0(0x0000FF00u);
            gp0((200u << 16) | 0u);
            gp0(0x00FF0000u);
            gp0((200u << 16) | 300u);
        }
        // Behind them, a rect that must never execute once GP1(01) flushes.
        gp0(0x60FF0000u);
        gp0((400u << 16) | 700u);
        gp0((8u << 16) | 16u);
        core0_step(50);
        check("backlog held behind draw time",
              dtl::state.cmd_head - dtl::state.cmd_tail > 1000u);
        check("bit 28 reads busy over the fifoIn watermark",
              (in16(6) & 0x1000u) == 0);
        check("bit 26 reads busy over the fifoIn watermark",
              (in16(6) & 0x0400u) == 0);

        // GPUInfo must answer through the backlog: on the board GP1 never
        // enters fifoIn, and the DLL reads straight back, unpolled.
        gp1(0x10000003u);
        uint32_t tl = gpuread32();
        check("GPUInfo(3) answers correctly through a GP0 backlog",
              (tl & 0xFFFFFu) == ((7u << 10) | 9u));

        // Display control likewise takes effect ahead of queued drawing.
        gp1(0x05000000u | 320u | (128u << 10));
        core0_step(50);
        check("GP1(05) takes effect ahead of queued GP0 work",
              GPU.DisplayFB_XStart == 320 && GPU.DisplayFB_YStart == 128);
        check("GP0 backlog still pending while GP1s ran",
              dtl::state.cmd_head != dtl::state.cmd_tail);

        // GP1(01) discards the admitted-but-unexecuted GP0 words, exactly
        // as the RTL clears fifoIn.
        gp1(0x01000000u);
        core0_step(50);
        check("GP1(01) discards the queued GP0 backlog",
              dtl::state.cmd_head == dtl::state.cmd_tail);
        pump_ms(30);
        check("discarded rect never drew", vram_at(700, 400) == 0);
#if PICOGRAPH_PSX_DEBUG
        check("no words dropped by the backlog flow",
              dtl::state.cmd_dropped == 0);
#endif
    }

    /* -- ResetGraph(1) recovers a jammed FBREAD pipe ------------------------- */
    {
        reset_world();
        gp1(0x00000000u);
        pump_ms(2);
        gp0(0xE1000000u);
        gp0(0xE3000000u);
        gp0(0xE4000000u | 1023u | (511u << 10));
        gp0(0xE5000000u);
        pump_ms(2);

        // Known data at two rects (64x16 = 512 words each: bigger than the
        // prefetch ring, so an abandoned readback keeps FBREAD active).
        gp0(0xA0000000u); gp0((50u << 16) | 100u); gp0((16u << 16) | 64u);
        for (unsigned i = 0; i < 512u; ++i) gp0(0xAA000000u | i);
        pump_ms(10);
        gp0(0xA0000000u); gp0((80u << 16) | 300u); gp0((16u << 16) | 64u);
        for (unsigned i = 0; i < 512u; ++i) gp0(0xBB000000u | i);
        pump_ms(10);

        // StoreImage the first rect, read two words, abandon the rest.
        gp0(0xC0000000u); gp0((50u << 16) | 100u); gp0((16u << 16) | 64u);
        check("bit 27 sets for the readback", poll_hi(0x0800, 200) >= 0);
        check("abandoned readback starts with its own data",
              gpuread32() == 0xAA000000u);
        (void)gpuread32();

        // The host, believing itself done, queues drawing: it jams behind
        // the still-active FBREAD.
        gp0(0x6000FF00u);
        gp0((300u << 16) | 500u);
        gp0((4u << 16) | 8u);
        pump_ms(5);
        check("GP0 jams behind the abandoned FBREAD",
              GPU.InCmd == INCMD_FBREAD &&
              dtl::state.cmd_head != dtl::state.cmd_tail);

        // ResetGraph(1): the ack + clear-FIFO pair must execute despite the
        // jam and discard the words admitted before it — this is the DLL's
        // own timeout recovery path.
        gp1(0x02000000u);
        gp1(0x01000000u);
        pump_ms(2);
        check("ResetGraph(1) recovers the jammed pipe",
              GPU.InCmd == INCMD_NONE);
        check("jammed words were discarded",
              dtl::state.cmd_head == dtl::state.cmd_tail);
        pump_ms(10);
        check("discarded rect never drew", vram_at(500, 300) == 0);
        check("leftover readback words survive GP1(01) (drawer_reset keeps the fifo)",
              (in16(6) & 0x0800u) != 0);

        // A fresh StoreImage serves fresh data from word one: the RTL
        // resets the vram2cpu fifo as the new C0 starts, discarding the
        // abandoned transfer's leftovers.
        gp0(0xC0000000u); gp0((80u << 16) | 300u); gp0((16u << 16) | 64u);
        check("bit 27 sets again after recovery", poll_hi(0x0800, 200) >= 0);
        check("fresh StoreImage starts at its own first word",
              gpuread32() == 0xBB000000u);
        for (unsigned i = 1; i < 512u; ++i) {
            if (poll_hi(0x0800, 200) < 0) {
                break;
            }
            (void)gpuread32();
        }
        pump_ms(2);
        check("readback fully consumed", (in16(6) & 0x0800u) == 0);
    }

    /* -- 16-bit alias qualification --------------------------------------- */
    // Only the original H200 window responds. Check every rejected port
    // against the actual bridge, including low aliases and A10/A11.
    {
        uint8_t d = 0xa5;
        check("H200 port 0x1348 answers", dtl::io_read(0x1348, &d) && d == 0x2a);
#if PICOGRAPH_PSX_DEBUG
        uint32_t strays = dtl::state.stray_io;
#endif
        uint32_t head = dtl::state.cmd_head;
        uint16_t hi = dtl::state.io_hi;
        uint8_t gp0_lo = dtl::state.gp0_lo, gp1_lo = dtl::state.gp1_lo;
        bool rejected = true;
        for (uint32_t port = 0; port <= 0xffffu; ++port) {
            if ((port & 0xfff0u) == 0x1340u) continue;
            d = 0xa5;
            rejected &= !dtl::io_read((uint16_t)port, &d) && d == 0xa5;
            dtl::io_write((uint16_t)port, 0x12);
        }
        check("all ports outside 0x1340-0x134f reject reads", rejected);
#if PICOGRAPH_PSX_DEBUG
        check("rejected cycles counted", dtl::state.stray_io == strays + 2u * (65536u - 16u));
#endif
        check("rejected writes preserve queue and byte assembly",
              dtl::state.cmd_head == head && dtl::state.io_hi == hi &&
              dtl::state.gp0_lo == gp0_lo && dtl::state.gp1_lo == gp1_lo);
    }

    /* -- sprite.exe replica (disassembled seg3 board layer, 1995 tool) ------- */
    // The artist tool carries its own port layer (no LIBGPU.DLL): ready =
    // GPUSTAT bits 28 AND 26, a ~41k-poll wait that fires GP1(01) on
    // timeout and proceeds, unpaced bursts for packets and TIM data, and a
    // B+9 poll-then-ack VSync. Mode table: 0-3 = 240p, 4-7 = 480i.
    {
        auto spr_wait_ready = [](void) -> int {
            for (int i = 0; i < 40960; ++i) {
                uint16_t hi = in16(6);
                if ((hi & 0x1000u) && (hi & 0x0400u)) {
                    uint16_t lo = in16(4);
                    (void)lo;
                    return i;
                }
                core0_step(10);
            }
            gp1(0x01000000u);  // the tool's last-resort reset
            return -1;
        };
        auto spr_send = [&](const uint32_t *w, unsigned n) -> bool {
            bool ok = spr_wait_ready() >= 0;
            for (unsigned i = 0; i < n; ++i) {
                gp0(w[i]);
            }
            ok = spr_wait_ready() >= 0 && ok;
            return ok;
        };

        for (unsigned mode = 0; mode < 2; ++mode) {
            const uint32_t mode_bits = mode ? 0x27u : 0x01u;  // 640x480i / 320x240p
            reset_world();

            // init (0x268) + SetDispMode (0x2A4) + display on (0x286)
            gp1(0x00000000u);
            gp1(0x01000000u);
            gp1(0x00000000u);
            gp1(0x08000000u | mode_bits);
            gp1(0x05000000u);
            gp0(0xE3000000u);
            gp0(0xE407FFFFu);
            gp1(0x03000000u);
            pump_ms(2);
            // The tool's draw-area helpers (0x2F2/0x31A) then clip drawing
            // to the preview region so clears don't eat texture space.
            gp0(0xE3000000u);
            gp0(0xE4000000u | (479u << 10) | 639u);

            // TIM transmit (0x14E): 4bpp 64x64 texture -> 16x64 halfwords at
            // (640,0), every texel index 3; CLUT at (640,300) — outside the
            // clipped preview region, as real TIMs keep CLUTs off-screen.
            bool ready_ok = spr_wait_ready() >= 0;
            gp0(0xA0000000u);
            gp0((0u << 16) | 640u);
            gp0((64u << 16) | 16u);
            for (unsigned i = 0; i < (16u * 64u) / 2u; ++i) {
                gp0(0x33333333u);
            }
            ready_ok = spr_wait_ready() >= 0 && ready_ok;
            gp0(0xA0000000u);
            gp0((300u << 16) | 640u);
            gp0((1u << 16) | 16u);
            for (unsigned i = 0; i < 8u; ++i) {
                // CLUT entries: index 3 = 0x7C1F (magenta-ish, opaque)
                gp0(0x7C1F7C1Fu);
            }
            ready_ok = spr_wait_ready() >= 0 && ready_ok;

            // Three editor refreshes: full-VRAM clear (0x412), texpage +
            // cache clear + textured sprite 0x65 (0x48E), VSync (0x254).
            bool send_ok = true;
            for (unsigned frame = 0; frame < 3; ++frame) {
                static const uint32_t clear_pkt[5] = {
                    0x28000000u,
                    (0u << 16) | 0u,
                    (0u << 16) | 0x3FFu,
                    (0x1FFu << 16) | 0u,
                    (0x1FFu << 16) | 0x3FFu,
                };
                send_ok = spr_send(clear_pkt, 5) && send_ok;

                gp0(0xE1000600u | 10u);  // texpage x=640, 4bpp, dfe+dtd
                gp0(0x01000000u);        // clear cache (GP0, as the tool does)
                const uint32_t clut = ((300u << 6) | (640u >> 4)) << 16;
                const uint32_t spr_pkt[4] = {
                    0x65000000u,
                    (50u << 16) | 50u,
                    clut | (0u << 8) | 0u,
                    (64u << 16) | 64u,
                };
                send_ok = spr_send(spr_pkt, 4) && send_ok;

                // VSync: poll B+9 bit0, then ack (poll-first, unlike the DLL)
                int guard = 20000;
                while ((inb(9) & 1u) == 0 && guard--) {
                    core0_step(50);
                }
                outb(9, 0);
            }
            pump_ms(30);

            check(mode ? "sprite.exe flow: no ready-timeouts (480i)"
                       : "sprite.exe flow: no ready-timeouts (240p)",
                  ready_ok && send_ok);
#if PICOGRAPH_PSX_DEBUG
            check(mode ? "sprite.exe flow: no drops/timeouts (480i)"
                       : "sprite.exe flow: no drops/timeouts (240p)",
                  dtl::state.cmd_dropped == 0 && dtl::state.gpuread_timeouts == 0);
#endif
            check(mode ? "sprite.exe flow: parser idle after run (480i)"
                       : "sprite.exe flow: parser idle after run (240p)",
                  GPU.InCmd == INCMD_NONE &&
                  dtl::state.cmd_head == dtl::state.cmd_tail);

            // The sprite must have landed complete: every row of the 64x64
            // rect is CLUT[3], including both field parities (dfe=1 disables
            // the interlaced line skip, exactly as the RTL's
            // GPUSTAT_DrawToDisplay gate does on StratixPSX).
            bool sprite_ok = true;
            for (unsigned y = 50; y < 50 + 64 && sprite_ok; ++y) {
                if (vram_at(50, y) != 0x7C1Fu || vram_at(113, y) != 0x7C1Fu) {
                    sprite_ok = false;
                }
            }
            check(mode ? "sprite lands complete on every line (480i)"
                       : "sprite lands complete on every line (240p)",
                  sprite_ok);
            if (!sprite_ok) {
                printf("    [dbg] vram rows at x=50: ");
                for (unsigned y = 48; y < 56; ++y) printf("y%u=%04x ", y, vram_at(50, y));
                printf("\n    [dbg] tex at (640,0)=%04x (641,0)=%04x clut row300 x0=%04x x3=%04x\n",
                       vram_at(640,0), vram_at(641,0), vram_at(0,300), vram_at(3,300));
                printf("    [dbg] sprite row50: ");
                for (unsigned x = 48; x < 58; ++x) printf("%04x ", vram_at(x, 50));
                printf("\n");
            }
            // And the clear must have blacked the surroundings on every line.
            bool clear_ok = true;
            for (unsigned y = 0; y < 480 && clear_ok; ++y) {
                if (vram_at(400, y) != 0) {
                    clear_ok = false;
                }
            }
            check(mode ? "clear covers every line (480i)"
                       : "clear covers every line (240p)",
                  clear_ok);
        }
    }

    /* -- differential desync hunt (the sprite-editor bug class) ------------- */
    {
        // Reference: the whole workload fed directly into the GPU.
        reset_world();
        gp1(0x00000000u);
        pump_ms(2);
        emit_stream(feed0_direct, feed1_direct);
        pump_ms(50);
        uint32_t ref = vram_checksum();

        // Bridge, tight interleave (core 0 steps inside every bounded wait).
        reset_world();
        gp1(0x00000000u);
        pump_ms(2);
        bridge_stall_interval = 1;
        bridge_word_count = 0;
        emit_stream(feed0_bridge, feed1_bridge);
        pump_ms(50);
        uint32_t tight = vram_checksum();
#if PICOGRAPH_PSX_DEBUG
        uint32_t drops_tight = dtl::state.cmd_dropped;
#endif

        // Bridge, stalled core 0 (services only every 200 words, like a
        // render-blocked tick; the ring and stretch must absorb it).
        reset_world();
        gp1(0x00000000u);
        pump_ms(2);
        bridge_stall_interval = 200;
        bridge_word_count = 0;
        emit_stream(feed0_bridge, feed1_bridge);
        pump_ms(50);
        uint32_t stalled = vram_checksum();
#if PICOGRAPH_PSX_DEBUG
        uint32_t drops_stalled = dtl::state.cmd_dropped;
#endif

        check("bridge(tight) == direct VRAM checksum", tight == ref);
        check("bridge(stalled) == direct VRAM checksum", stalled == ref);
#if PICOGRAPH_PSX_DEBUG
        check("no words dropped in either bridge run",
              drops_tight == 0 && drops_stalled == 0);
#endif
    }

    printf("\n%s (%d failure%s)\n",
           failures ? "FLOWS TEST FAILED" : "FLOWS TEST PASSED", failures,
           failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
