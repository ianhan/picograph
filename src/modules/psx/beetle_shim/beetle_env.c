/* picograph environment for the vendored Beetle GPU (lib/beetle-psx-gpu).
 *
 * The GPU translation unit references libretro-core configuration globals
 * and subsystems that don't exist on the DTL-H201A board: the hardware
 * renderer interface (rhi), PGXP, the PSX root-counter timers, FrontIO
 * (lightguns), and the savestate engine. This file pins the globals to the
 * plain-software-renderer configuration and provides no-op implementations,
 * so the vendored sources stay byte-identical to upstream.
 *
 * Deliberately NOT here (the module or test harness owns them for real):
 *   IRQ_Assert, PSX_SetEventNT, PSX_RequestMLExit.
 */

#include <stdint.h>

#include <boolean.h>

#include "beetle_psx_globals.h"
#include "psx.h"
#include "rhi_intf.h"
#include "state.h"
#include "pgxp_main.h"
#include "pgxp_gpu.h"
#include "timer.h"
#include "gpu.h"

/* ---- beetle_psx_globals.h: core-option state, software-renderer needs -- */

bool content_is_pal = false;
uint8_t widescreen_hack = 0;
uint8_t widescreen_hack_aspect_ratio_setting = 0;
uint8_t psx_gpu_upscale_shift = 0;
uint8_t psx_gpu_upscale_shift_hw = 0;
bool psx_gpu_rasterize_both_fields = false;
int line_render_mode = 0;
int filter_mode = 0;
int crop_overscan = 0;
enum core_timing_fps_modes core_timing_fps_mode = AUTO_TOGGLE_TIMING;
bool currently_interlaced = false;
bool interlace_setting_dirty = false;
uint8_t startup_frame_count = 0;
int aspect_ratio_setting = 0;
bool aspect_ratio_dirty = false;
bool is_monkey_hero = false;

/* Core option owned by libretro.c upstream; the PSX applies dithering by
 * default (gpu->dtd still gates it per draw-mode word). */
enum dither_mode psx_gpu_dither_mode = DITHER_NATIVE;

/* libretro.c globals the GPU's update loop reads. EventCycles bounds the
 * DrawTimeAvail regeneration per GPU_Update call (cap = 2*EventCycles):
 * upstream runs GPU_Update every <=128 CPU cycles from the event loop, but
 * picograph calls it once per module tick (~1 ms), so the upstream value of
 * 128 would discard almost all elapsed draw budget and throttle the GPU to
 * ~256 cycles per tick. 16384 caps one call at ~1 ms of GPU time, which
 * restores real-time throughput at our tick cadence; the only semantic
 * difference is coarser bursting after idle gaps, irrelevant on a host-fed
 * artist board. fast_pal stays off: authentic timing. */
int32_t EventCycles = 16384;
bool fast_pal = false;

/* ---- psx_events.h / psx.h shim globals -------------------------------- */

int32_t psx_overclock_factor = 0;
unsigned psx_gpu_overclock_shift = 0;

/* ---- PGXP: gMode = 0 keeps PGXP_enabled() false ------------------------ */

uint32_t gMode = 0;
int psx_pgxp_2d_tol = -1;

void PGXP_WriteFIFO(PGXP_value *pV, uint32_t pos)
{
    (void)pV;
    (void)pos;
}

PGXP_value *PGXP_ReadFIFO(uint32_t pos)
{
    (void)pos;
    return NULL;
}

void PGXP_WriteCB(PGXP_value *pV, uint32_t pos)
{
    (void)pV;
    (void)pos;
}

PGXP_value *PGXP_ReadCB(uint32_t pos)
{
    (void)pos;
    return NULL;
}

int PGXP_GetVertex(const uint32_t offset, const uint32_t *addr, OGLVertex *pOutput, int xOffs, int yOffs)
{
    (void)offset;
    (void)addr;
    (void)pOutput;
    (void)xOffs;
    (void)yOffs;
    return 0;
}

PGXP_value *ReadMem(uint32_t addr)
{
    (void)addr;
    return NULL;
}

/* ---- rhi: permanently the software renderer ---------------------------- */

enum rhi_renderer_type rhi_intf_is_type(void)
{
    return RHI_SOFTWARE;
}

bool rhi_intf_has_software_renderer(void)
{
    return true;
}

bool rhi_intf_context_ready(void)
{
    /* Gates the GPU's own per-scanline surface readout (its only call
     * site). picograph scans the display area out of VRAM itself, and the
     * vendored readout dereferences GPU.vram directly -- which is a
     * sentinel under PICOGRAPH_EXTERNAL_VRAM -- so this path must never
     * run on target. */
    return false;
}

bool rhi_intf_read_vram(uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint16_t *vram)
{
    (void)x;
    (void)y;
    (void)w;
    (void)h;
    (void)vram;
    return false;
}

void rhi_intf_set_tex_window(uint8_t tww, uint8_t twh, uint8_t twx, uint8_t twy)
{
    (void)tww;
    (void)twh;
    (void)twx;
    (void)twy;
}

void rhi_intf_set_mask_setting(uint32_t mask_set_or, uint32_t mask_eval_and)
{
    (void)mask_set_or;
    (void)mask_eval_and;
}

void rhi_intf_set_draw_offset(int16_t x, int16_t y)
{
    (void)x;
    (void)y;
}

void rhi_intf_set_draw_area(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    (void)x0;
    (void)y0;
    (void)x1;
    (void)y1;
}

void rhi_intf_set_vram_framebuffer_coords(uint32_t xstart, uint32_t ystart)
{
    (void)xstart;
    (void)ystart;
}

void rhi_intf_set_horizontal_display_range(uint16_t x1, uint16_t x2)
{
    (void)x1;
    (void)x2;
}

void rhi_intf_set_vertical_display_range(uint16_t y1, uint16_t y2)
{
    (void)y1;
    (void)y2;
}

void rhi_intf_set_display_mode(bool depth_24bpp, bool is_pal, bool is_480i, int width_mode)
{
    (void)depth_24bpp;
    (void)is_pal;
    (void)is_480i;
    (void)width_mode;
}

void rhi_intf_push_triangle(float p0x, float p0y, float p0w,
                            float p1x, float p1y, float p1w,
                            float p2x, float p2y, float p2w,
                            uint32_t c0, uint32_t c1, uint32_t c2,
                            uint16_t t0x, uint16_t t0y,
                            uint16_t t1x, uint16_t t1y,
                            uint16_t t2x, uint16_t t2y,
                            uint16_t min_u, uint16_t min_v,
                            uint16_t max_u, uint16_t max_v,
                            uint16_t texpage_x, uint16_t texpage_y,
                            uint16_t clut_x, uint16_t clut_y,
                            uint8_t texture_blend_mode,
                            uint8_t depth_shift,
                            bool dither,
                            int blend_mode,
                            bool mask_test,
                            bool set_mask)
{
    (void)p0x; (void)p0y; (void)p0w;
    (void)p1x; (void)p1y; (void)p1w;
    (void)p2x; (void)p2y; (void)p2w;
    (void)c0; (void)c1; (void)c2;
    (void)t0x; (void)t0y; (void)t1x; (void)t1y; (void)t2x; (void)t2y;
    (void)min_u; (void)min_v; (void)max_u; (void)max_v;
    (void)texpage_x; (void)texpage_y; (void)clut_x; (void)clut_y;
    (void)texture_blend_mode; (void)depth_shift; (void)dither;
    (void)blend_mode; (void)mask_test; (void)set_mask;
}

void rhi_intf_push_quad(float p0x, float p0y, float p0w,
                        float p1x, float p1y, float p1w,
                        float p2x, float p2y, float p2w,
                        float p3x, float p3y, float p3w,
                        uint32_t c0, uint32_t c1, uint32_t c2, uint32_t c3,
                        uint16_t t0x, uint16_t t0y,
                        uint16_t t1x, uint16_t t1y,
                        uint16_t t2x, uint16_t t2y,
                        uint16_t t3x, uint16_t t3y,
                        uint16_t min_u, uint16_t min_v,
                        uint16_t max_u, uint16_t max_v,
                        uint16_t texpage_x, uint16_t texpage_y,
                        uint16_t clut_x, uint16_t clut_y,
                        uint8_t texture_blend_mode,
                        uint8_t depth_shift,
                        bool dither,
                        int blend_mode,
                        bool mask_test,
                        bool set_mask,
                        bool is_sprite,
                        bool may_be_2d)
{
    (void)p0x; (void)p0y; (void)p0w;
    (void)p1x; (void)p1y; (void)p1w;
    (void)p2x; (void)p2y; (void)p2w;
    (void)p3x; (void)p3y; (void)p3w;
    (void)c0; (void)c1; (void)c2; (void)c3;
    (void)t0x; (void)t0y; (void)t1x; (void)t1y;
    (void)t2x; (void)t2y; (void)t3x; (void)t3y;
    (void)min_u; (void)min_v; (void)max_u; (void)max_v;
    (void)texpage_x; (void)texpage_y; (void)clut_x; (void)clut_y;
    (void)texture_blend_mode; (void)depth_shift; (void)dither;
    (void)blend_mode; (void)mask_test; (void)set_mask;
    (void)is_sprite; (void)may_be_2d;
}

void rhi_intf_push_line(int16_t p0x, int16_t p0y,
                        int16_t p1x, int16_t p1y,
                        uint32_t c0, uint32_t c1,
                        bool dither,
                        int blend_mode,
                        bool mask_test,
                        bool set_mask)
{
    (void)p0x; (void)p0y; (void)p1x; (void)p1y;
    (void)c0; (void)c1; (void)dither; (void)blend_mode;
    (void)mask_test; (void)set_mask;
}

void rhi_intf_load_image(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                         uint16_t *vram, bool mask_test, bool set_mask)
{
    (void)x;
    (void)y;
    (void)w;
    (void)h;
    (void)vram;
    (void)mask_test;
    (void)set_mask;
}

void rhi_intf_fill_rect(uint32_t color, uint16_t x, uint16_t y, uint16_t w, uint16_t h)
{
    (void)color;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
}

void rhi_intf_copy_rect(uint16_t src_x, uint16_t src_y, uint16_t dst_x, uint16_t dst_y,
                        uint16_t w, uint16_t h, bool mask_test, bool set_mask)
{
    (void)src_x;
    (void)src_y;
    (void)dst_x;
    (void)dst_y;
    (void)w;
    (void)h;
    (void)mask_test;
    (void)set_mask;
}

void rhi_intf_toggle_display(bool status)
{
    (void)status;
}

/* ---- PSX timers: no root counters on the Artist Board ------------------ */

void TIMER_SetVBlank(bool status)
{
    (void)status;
}

void TIMER_SetHRetrace(bool status)
{
    (void)status;
}

void TIMER_ClockHRetrace(void)
{
}

void TIMER_AddDotClocks(uint32_t count)
{
    (void)count;
}

int32_t TIMER_Update(const int32_t timestamp)
{
    (void)timestamp;
    return PSX_EVENT_MAXTS;
}

/* ---- FrontIO: no lightgun ports ---------------------------------------- */

struct FrontIO {
    int unused;
};

static struct FrontIO frontio_none;
struct FrontIO *PSX_FIO = &frontio_none;

void FrontIO_GPULineHook(struct FrontIO *fio,
                         const int32_t timestamp,
                         const int32_t line_timestamp,
                         bool vsync,
                         uint32_t *pixels,
                         const unsigned width,
                         const unsigned pix_clock_offset,
                         const unsigned pix_clock,
                         const unsigned pix_clock_divider,
                         const unsigned surf_pitchinpix,
                         const unsigned upscale_factor)
{
    (void)fio;
    (void)timestamp;
    (void)line_timestamp;
    (void)vsync;
    (void)pixels;
    (void)width;
    (void)pix_clock_offset;
    (void)pix_clock;
    (void)pix_clock_divider;
    (void)surf_pitchinpix;
    (void)upscale_factor;
}

/* ---- savestates: not a savestate host ----------------------------------- */

int MDFNSS_StateAction(void *st, int load, int data_only, SFORMAT *sf, const char *name)
{
    (void)st;
    (void)load;
    (void)data_only;
    (void)sf;
    (void)name;
    return 1;
}
