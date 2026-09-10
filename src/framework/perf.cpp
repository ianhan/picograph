#include "framework/perf.h"

#include "pico/time.h"
extern "C" {
#include "tusb.h"
#include "host/usbh_pvt.h"
#include "dlo_structs.h"
}

#if !PICO_RP2350 || !PICOGRAPH_PROFILE || defined(__riscv)
#error "The diagnostic profiler requires an RP2350 Arm build"
#endif

namespace picograph::perf {
extern "C" {
volatile Block picograph_perf = {
    0x50475046u, 1, PICOGRAPH_SYS_CLK_KHZ * 1000u, metric_count,
    (PICOGRAPH_PROFILE_DROP_USB ? 1u : 0u) | (PICOGRAPH_PROFILE_SKIP_PIXELS ? 2u : 0u)
};
}
}

using namespace picograph::perf;

namespace {
uint8_t display_addr, display_ep;
uint32_t submitted_us, wait_start;
bool waiting;
}

extern "C" {
bool __real_usbh_edpt_busy(uint8_t dev, uint8_t ep);
bool __real_tuh_edpt_xfer(tuh_xfer_t *xfer);
void dlo_xfer_cb(tuh_xfer_t *xfer);
dlo_retcode_t __real_dlo_grfx_copy_rgbx8888_line(dlo_device_t *dev,
    const uint32_t *src, dlo_ptr_t base16, dlo_ptr_t base8, uint32_t width);

// These external call sites are wrapped at link time. The library sources and
// its buffer/encoding/command order stay unchanged in the normal profile build.
bool __wrap_usbh_edpt_busy(uint8_t dev, uint8_t ep)
{
    bool busy = __real_usbh_edpt_busy(dev, ep);
    if (dev == display_addr && ep == display_ep && display_addr != 0) {
        if (busy && !waiting) {
            waiting = true;
            wait_start = cycles();
            add(usb_waits);
        } else if (!busy && waiting) {
            add(usb_wait_cycles, cycles() - wait_start);
            waiting = false;
        }
    }
    return busy;
}

static void profile_xfer_done(tuh_xfer_t *xfer)
{
    uint32_t elapsed = time_us_32() - submitted_us;
    add(usb_done_count);
    add(usb_done_bytes, xfer->actual_len);
    add(usb_lifetime_us, elapsed);
    if (elapsed > picograph_perf.metrics[usb_lifetime_max_us])
        picograph_perf.metrics[usb_lifetime_max_us] = elapsed;
    picograph_perf.metrics[usb_inflight] = 0;
    if (xfer->result != XFER_RESULT_SUCCESS) add(usb_failures);
    xfer->complete_cb = dlo_xfer_cb;
    dlo_xfer_cb(xfer);
}

bool __wrap_tuh_edpt_xfer(tuh_xfer_t *xfer)
{
    // Ignore HID/control/other host clients. libdlo has one bulk endpoint.
    if (xfer->complete_cb != dlo_xfer_cb) return __real_tuh_edpt_xfer(xfer);
    display_addr = xfer->daddr;
    display_ep = xfer->ep_addr;
#if PICOGRAPH_PROFILE_DROP_USB
    // Deliberate diagnostic sink: retain pixel generation, command encoding,
    // buffer rotation and logical page state, but send no DisplayLink bulk data.
    // The display will not update. Never count discarded bytes as USB traffic.
    add(usb_discarded_bytes, xfer->buflen);
    tuh_xfer_t done = *xfer;
    done.actual_len = done.buflen;
    done.result = XFER_RESULT_SUCCESS;
    dlo_xfer_cb(&done);
    return true;
#else
    submitted_us = time_us_32();
    xfer->complete_cb = profile_xfer_done;
    bool accepted = __real_tuh_edpt_xfer(xfer);
    xfer->complete_cb = dlo_xfer_cb;
    if (accepted) {
        add(usb_submit_count);
        add(usb_submit_bytes, xfer->buflen);
        add(xfer->buflen < 512 ? usb_size_lt512 :
            xfer->buflen < 4096 ? usb_size_lt4096 : usb_size_ge4096);
        picograph_perf.metrics[usb_inflight] = 1;
    } else {
        add(usb_failures);
    }
    return accepted;
#endif
}

dlo_retcode_t __wrap_dlo_grfx_copy_rgbx8888_line(dlo_device_t *dev,
    const uint32_t *src, dlo_ptr_t base16, dlo_ptr_t base8, uint32_t width)
{
    uint32_t wait_before = picograph_perf.metrics[usb_wait_cycles];
    uint32_t start = cycles();
    auto result = __real_dlo_grfx_copy_rgbx8888_line(dev, src, base16, base8, width);
    // Encoding may flush a full command buffer. Subtract nested USB waits so
    // the encoding metric does not mislabel transfer backpressure as CPU work.
    add(encode_cycles, (cycles() - start) -
        (picograph_perf.metrics[usb_wait_cycles] - wait_before));
    add(encode_lines);
    return result;
}
}
