// Regression checks for the DTL-H201A port.
// Run with: python3 tests/run_psx_protocol_diagnostics.py
// Exit 1 means at least one required behavior failed (a defect reproduced).
// This suite is deliberately separate from the original passing `make test`.
//
// Reuse the original fixture's byte-port helpers, actual bridge, Beetle GPU,
// and VRAM tier. The original suite is compiled but is not run here.
#define main preserved_dtlh201a_flows_main
#include "dtlh201a_flows_test.cpp"
#undef main


#include <algorithm>
static uint32_t time_us_32() { return fake_now_us; }
static constexpr uint64_t kPsxClocksPer10kUs = 338688;
static uint32_t last_time_us;
static uint64_t ts_accum_us;
static bool time_started, frame_pending;
static uint32_t frame_boundaries, max_sysclocks_window, max_update_us_window;
static volatile bool in_bus_service_hook;
static bool scanout_active;
static bool scanout_atomic;
static bool scanout_invalidated;
static uint32_t scanout_service_us;
static auto &gpu_espec = espec;
static void drive_irq_line() {}
static void debug_publish() {} // publication is covered by the device harness

// Generated from dtlh201a_device.cpp by the runner, without changing the
// function body. Only its hardware-independent callback is compiled here;
// the USB transport is represented by explicitly scheduled callback calls.
#include "dtlh201a_idle_hook_under_test.h"

static void device_core0_step(unsigned us)
{
    fake_now_us += us;
    bus_service_hook();
}

static void reset_device_world()
{
    reset_world();
    time_started = false;
    ts_accum_us = 0;
    frame_boundaries = 0;
    frame_pending = false;
    core0_service = device_core0_step;
    bus_service_hook();
}

static unsigned diagnostic_failures;
static unsigned diagnostic_fixture_errors;

static uint32_t payload_word(unsigned index)
{
    return 0x12345678u ^ (index * 0x9e3779b9u);
}

static void report(const char *id, bool required_behavior_met,
                   const char *evidence)
{
    printf("DIAGNOSTIC_JSON {\"id\":\"%s\",\"required_behavior_met\":%s,"
           "\"defect_reproduced\":%s,\"evidence\":%s}\n",
           id, required_behavior_met ? "true" : "false",
           required_behavior_met ? "false" : "true", evidence);
    if (!required_behavior_met) {
        ++diagnostic_failures;
    }
}

static void diagnose_usb_service()
{
    reset_device_world();
    pump_ms(2);
    for (unsigned i = 0; i < 100; ++i) {
        gp0(0x020000FFu);
        gp0(0);
        gp0((240u << 16) | 320u);
    }
    bus_service_hook();
    uint32_t pending_before = dtl::state.cmd_head - dtl::state.cmd_tail;
    int32_t drawtime_before = GPU.DrawTimeAvail;
    for (unsigned i = 0; i < 100; ++i) {
        fake_now_us += 1000;
        bus_service_hook();
    }
    uint32_t pending_after = dtl::state.cmd_head - dtl::state.cmd_tail;
    int32_t drawtime_after = GPU.DrawTimeAvail;
    core0_step(1000);
    bus_service_hook();
    uint32_t pending_after_tick = dtl::state.cmd_head - dtl::state.cmd_tail;

    // A concrete consequence: three fills can enter while the core-1
    // status shadow still reports ready. A following LoadImage observes
    // its normal bit-26 gate, then sends its payload without per-word
    // polls, as LIBGPU does. The real idle hook runs after every word.
    // The 10-us interval below is a chosen schedule, not a measurement of
    // the host, ISA bus, GPU, or USB throughput on physical hardware.
    reset_device_world();
    pump_ms(2);
    for (unsigned i = 0; i < 3; ++i) {
        gp0(0x020000FFu);
        gp0(0);
        gp0((240u << 16) | 320u);
    }
    bool ready_at_transfer_start = (stat32() & dtl::kStatBit26) != 0;
    if (!ready_at_transfer_start) {
        fputs("USB diagnostic fixture: chosen schedule no longer presents "
              "a ready-gated LoadImage; refusing to transmit while busy.\n", stderr);
        ++diagnostic_fixture_errors;
        return;
    }
    gp0(0xA0000000u);
    gp0(0);
    gp0((32u << 16) | 1024u);

    // Do not let the original fixture's RELAX hook run a complete tick
    // during an I/O stretch: this schedule is inside an upload, where the
    // callback is the available service path.
    relax_steps_core0 = false;
    for (unsigned i = 0; i < 16384; ++i) {
        gp0(payload_word(i));
        fake_now_us += 10;
        bus_service_hook();
    }
    relax_steps_core0 = true;
#if PICOGRAPH_PSX_DEBUG
    uint32_t dropped = dtl::state.cmd_dropped;
    char dropped_json[16];
    snprintf(dropped_json, sizeof(dropped_json), "%u", dropped);
    bool no_drops = dropped == 0;
#else
    const char *dropped_json = "null";
    bool no_drops = true; // All payload words are independently verified below.
#endif
    uint32_t pending_during_upload = dtl::state.cmd_head - dtl::state.cmd_tail;
    pump_ms(20);
    uint32_t pending_after_upload = dtl::state.cmd_head - dtl::state.cmd_tail;
    uint32_t final_payload_word = pg_vram_read16((31u << 10) | 1022u) |
                                 ((uint32_t)pg_vram_read16((31u << 10) | 1023u) << 16);
    unsigned payload_mismatches = 0;
    for (unsigned i = 0; i < 16384; ++i) {
        uint32_t actual = pg_vram_read16(i * 2u) |
                          ((uint32_t)pg_vram_read16(i * 2u + 1u) << 16);
        payload_mismatches += actual != payload_word(i);
    }
    bool upload_complete = GPU.InCmd == INCMD_NONE && pending_after_upload == 0 &&
                           payload_mismatches == 0;

    char evidence[1024];
    snprintf(evidence, sizeof(evidence),
             "{\"callback_only_elapsed_us\":100000,\"pending_before\":%u,"
             "\"pending_after\":%u,\"drawtime_before\":%d,"
             "\"drawtime_after\":%d,\"pending_after_normal_tick\":%u,"
             "\"loadimage_ready_bit26\":%s,\"loadimage_payload_words\":16384,"
             "\"loadimage_dropped_words\":%s,\"pending_during_upload\":%u,"
             "\"pending_after_upload\":%u,\"loadimage_complete_after_ticks\":%s,"
             "\"gpu_incmd_after_upload\":%u,\"upload_cursor_x\":%u,"
             "\"upload_cursor_y\":%u,\"final_payload_word\":%u,\"payload_mismatches\":%u}",
             pending_before, pending_after, drawtime_before, drawtime_after,
             pending_after_tick, ready_at_transfer_start ? "true" : "false",
             dropped_json, pending_during_upload,
             pending_after_upload,
             upload_complete ? "true" : "false", (unsigned)GPU.InCmd,
             GPU.FBRW_CurX, GPU.FBRW_CurY, final_payload_word, payload_mismatches);
    report("usb_service_stops_gpu_time",
           pending_after < pending_before && no_drops && upload_complete,
           evidence);
}

static void diagnose_gpuinfo_wait()
{
    reset_device_world();
    gp0(0xE3000000u | (7u << 10) | 9u);
    pump_ms(2);

    // Model core 0 occupied by one non-preemptible operation for the
    // entire bounded I/O wait. No claim is made about that duration in us.
    relax_steps_core0 = false;
    gp1(0x10000003u);
    uint32_t returned = gpuread32();
    uint32_t executed_at_read = dtl::state.gp1_executed;
    uint32_t admitted_at_read = dtl::state.gp1_pushed;
#if PICOGRAPH_PSX_DEBUG
    char reported_timeouts[16];
    snprintf(reported_timeouts, sizeof(reported_timeouts), "%u", dtl::state.gpuread_timeouts);
#else
    const char *reported_timeouts = "null";
#endif
    relax_steps_core0 = true;
    core0_step(50);
    uint32_t returned_after_service = gpuread32();
    constexpr uint32_t expected = (7u << 10) | 9u;

    // GPUInfo latches at the control write, not at a later read. Its
    // register snapshot must also survive unrelated core-0 service.
    gp1(0x10000003u);
    gp0(0xE3000000u | 123u);
    pump_ms(2);
    bool latched_at_write = gpuread32() == expected;
    gp1(0x10000003u);
    bool updated_query = gpuread32() == 123u;
    // A pending soft reset is immediate from the GP1 query's perspective.
    relax_steps_core0 = false;
    gp1(0x40000000u); // mirrored GP1(00)
    gp1(0x50000003u); // mirrored GPUInfo(3)
    bool pending_reset_visible = gpuread32() == 0;
    relax_steps_core0 = true;
    pump_ms(2);
    gp1(0x10000003u);
    bool reset_still_visible = gpuread32() == 0;

    char evidence[512];
    snprintf(evidence, sizeof(evidence),
             "{\"expected\":%u,\"returned\":%u,\"admitted_at_read\":%u,"
             "\"executed_at_read\":%u,\"reported_read_timeouts\":%s,"
             "\"returned_after_service\":%u,\"latched_at_write\":%s,"
             "\"updated_query\":%s,\"pending_reset_visible\":%s}",
             expected, returned, admitted_at_read, executed_at_read,
             reported_timeouts, returned_after_service,
             latched_at_write ? "true" : "false", updated_query ? "true" : "false",
             pending_reset_visible && reset_still_visible ? "true" : "false");
    report("gpuinfo_returns_stale_shadow", returned == expected && latched_at_write &&
           updated_query && pending_reset_visible && reset_still_visible, evidence);
}

static void diagnose_readback_with_queued_gp0()
{
    reset_device_world();
    pump_ms(2);
    for (unsigned i = 0; i < 512; ++i) {
        unsigned addr = ((i / 32u) << 10) | ((i % 32u) * 2u);
        pg_vram_write16(addr, (uint16_t)payload_word(i));
        pg_vram_write16(addr + 1u, (uint16_t)(payload_word(i) >> 16));
    }
    gp0(0xC0000000u);
    gp0(0);
    gp0((16u << 16) | 64u);  // 512 words, larger than the prefetch ring
    gp0(0);                 // legal queued GP0 NOP behind the readback
    int polls = poll_hi(0x0800, 1000);
    uint32_t stat = stat32();

    char evidence[384];
    snprintf(evidence, sizeof(evidence),
             "{\"poll_budget\":1000,\"poll_result\":%d,\"ready_bit27\":%u,"
             "\"buffered_readback_words\":%u,\"queued_gp0_words\":%u,"
             "\"gpu_incmd\":%u}",
             polls, (stat >> 27) & 1u,
             dtl::state.prefetch_head - dtl::state.prefetch_tail,
             dtl::state.cmd_head - dtl::state.cmd_tail, (unsigned)GPU.InCmd);
    bool complete = polls >= 0;
    for (unsigned i = 0; i < 512 && complete; ++i) {
        complete = poll_hi(0x0800, 1000) >= 0 && gpuread32() == payload_word(i);
    }
    pump_ms(2);
    complete = complete && GPU.InCmd == INCMD_NONE &&
               dtl::state.cmd_head == dtl::state.cmd_tail &&
               !(stat32() & dtl::kStatBit27);
#if PICOGRAPH_PSX_DEBUG
    complete = complete && dtl::state.gpuread_timeouts == 0;
#endif
    report("queued_gp0_masks_readback_ready", complete, evidence);
}

static void diagnose_readback_latch()
{
    reset_device_world();
    pump_ms(2);
    constexpr uint32_t expected = 0xABCD1234u;
    gp0(0xA0000000u);
    gp0(0);
    gp0((1u << 16) | 2u);
    gp0(expected);
    pump_ms(2);
    gp0(0xC0000000u);
    gp0(0);
    gp0((1u << 16) | 2u);
    int polls = poll_hi(0x0800, 1000);
    uint32_t pixel = gpuread32();
    pump_ms(2); // producer shadow refresh must not overwrite the consumed latch
    uint32_t repeated = gpuread32();
    gp1(0x10000007u); // unimplemented queries preserve the full pixel word
    pump_ms(2);
    bool unknown_preserved = gpuread32() == expected;
    gp1(0x10000003u); // implemented query replaces all bits, including the upper ones
    bool replaced = gpuread32() == 0;

    char evidence[384];
    snprintf(evidence, sizeof(evidence),
             "{\"poll_result\":%d,\"expected\":%u,\"pixel_word\":%u,"
             "\"read_after_fifo_empty\":%u,\"static_shadow\":%u}",
             polls, expected, pixel, repeated, dtl::state.gpuread_static);
    report("gpuread_forgets_consumed_pixel",
           polls >= 0 && pixel == expected && repeated == expected &&
           unknown_preserved && replaced, evidence);
}

int main()
{
    pg_vram_tier_init();
    surface.pixels = surface_pixels;
    surface.w = 1024;
    surface.h = 4;
    surface.pitchinpix = 1024;
    memset(&espec, 0, sizeof(espec));
    espec.surface = &surface;
    espec.LineWidths = line_widths;
    if (!GPU_Init(false, 0, 0, 0)) {
        fputs("Diagnostic fixture GPU_Init failed\n", stderr);
        return 2;
    }

    diagnose_usb_service();
    diagnose_gpuinfo_wait();
    diagnose_readback_with_queued_gp0();
    diagnose_readback_latch();
    if (diagnostic_fixture_errors) {
        fprintf(stderr, "Protocol diagnostics: %u fixture errors.\n", diagnostic_fixture_errors);
        return 2;
    }
    printf("Protocol diagnostics: %u required behaviors failed. "
           "This is not the original compatibility suite.\n", diagnostic_failures);
    return diagnostic_failures ? 1 : 0;
}
