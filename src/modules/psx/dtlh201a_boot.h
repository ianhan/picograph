#ifndef PICOGRAPH_DTLH201A_BOOT_H
#define PICOGRAPH_DTLH201A_BOOT_H

/* Boot stimulus, word-for-word from StratixPSX pattern_painter.sv: set up a
 * 320x240 NTSC display, fill it black, and draw one Gouraud-shaded triangle
 * (red apex, green/blue base). The module queues these through the same
 * command ring host words travel, and like the FPGA's P_HOLD state the
 * triangle stays up until the host starts talking. Shared with the host
 * smoke test, which verifies the rasterized result.
 */

#include <stdint.h>

static const uint32_t kDtlh201aBootGp1[] = {
    0x00000000u,                       /* reset */
    0x04000000u,                       /* DMA direction off */
    0x05000000u,                       /* display VRAM address 0 */
    0x06C60260u,                       /* H display range */
    0x0703FC10u,                       /* V display range */
    0x08000001u,                       /* 320 wide, 240p NTSC */
    0x03000000u,                       /* display on */
};

static const uint32_t kDtlh201aBootGp0[] = {
    0xE1000400u,                       /* draw-to-display-area allowed */
    0xE2000000u,
    0xE3000000u,
    0xE4000000u | (239u << 10) | 319u, /* drawing area 0,0 .. 319,239 */
    0xE5000000u,
    0xE6000000u,
    0x02000000u,                       /* fill black ... */
    0x00000000u,                       /* ... at 0,0 ... */
    (240u << 16) | 320u,               /* ... 320x240 */
    0x300000FFu,                       /* Gouraud tri, v1 red */
    (30u << 16) | 160u,                /* v1 (160,30) */
    0x0000FF00u,                       /* v2 green */
    (200u << 16) | 60u,                /* v2 (60,200) */
    0x00FF0000u,                       /* v3 blue */
    (200u << 16) | 260u,               /* v3 (260,200) */
};

#endif
