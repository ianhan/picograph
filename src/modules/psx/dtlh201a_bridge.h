#ifndef PICOGRAPH_DTLH201A_BRIDGE_H
#define PICOGRAPH_DTLH201A_BRIDGE_H

// The DTL-H201A board logic, host-testable: everything between the ISA
// byte protocol and the vendored Beetle GPU — byte assembly, the command
// ring, GPUSTAT/GPUREAD shadows and composition, the feed policy, the
// drain, the GPUREAD prefetch, and the display-geometry decode. The
// target module (dtlh201a_device.cpp) wraps these in RAM-resident trap
// trampolines and adds pacing/scanout; tests/host/dtlh201a_flows_test.cpp
// drives the very same logic with LIBGPU-shaped call flows and poll
// budgets, so flow-control bugs fail on the host, not on the bench.
//
// Port hooks (define before including; defaults suit the host):
//   DTL_BRIDGE_RELAX()          spin-wait body (target: tight_loop_contents;
//                               host tests: step the simulated core 0 so
//                               bounded waits can make progress)
//   DTL_BRIDGE_TIME_US()        microsecond clock for the drain budget
//   DTL_BRIDGE_FENCE_RELEASE()  cross-core ring handoff fences
//   DTL_BRIDGE_FENCE_ACQUIRE()
//
// Everything is `static`: exactly one translation unit per binary includes
// this header.

#include <stdint.h>

#include "gpu.h"

#include "modules/psx/picograph_vram.h"
#include "modules/psx/debug.h"

#ifndef DTL_BRIDGE_RELAX
#define DTL_BRIDGE_RELAX() ((void)0)
#endif
#ifndef DTL_BRIDGE_TIME_US
#define DTL_BRIDGE_TIME_US() 0u
#endif
#ifndef DTL_BRIDGE_FENCE_RELEASE
#define DTL_BRIDGE_FENCE_RELEASE() __atomic_thread_fence(__ATOMIC_RELEASE)
#endif
#ifndef DTL_BRIDGE_FENCE_ACQUIRE
#define DTL_BRIDGE_FENCE_ACQUIRE() __atomic_thread_fence(__ATOMIC_ACQUIRE)
#endif

extern "C" PS_GPU GPU;

namespace dtl {

constexpr uint32_t kStatBit26 = 1u << 26;  // ready to receive command word
constexpr uint32_t kStatBit27 = 1u << 27;  // ready to send VRAM to host
constexpr uint32_t kStatBit28 = 1u << 28;  // ready to receive DMA block

constexpr uint32_t kCmdRingSize = 8192;
constexpr uint32_t kCmdRingMask = kCmdRingSize - 1u;
constexpr uint64_t kCmdGp1Flag = 1ull << 32;
// Set by core 0 on ring entries it already executed out of order (the GP1
// bypass below); the in-order drain skips them.
constexpr uint64_t kCmdConsumedFlag = 1ull << 33;
// Ring backlog at or below which GPUSTAT reads "ready" (bits 26/28). The
// board's equation is ReadyRecDMA = fifoIn_Empty with a 256-word fifoIn
// draining at real drawing speed, and the DLL's poll loops — not the
// per-word Retry — are what pace a conforming host to the GPU (the DLL
// gates every primitive burst and every LoadImage/StoreImage header on
// these bits, then bursts unpaced). Literal emptiness reads busy for a
// whole tick after any queueing and starved the DLL's flow control
// (hardware regression); the previous 64-slots-free threshold let the
// host queue seconds of GPU time ahead of every control word. A
// fifoIn-sized watermark keeps both properties.
constexpr uint32_t kCmdRingReadyWatermark = 256;
// GP0 admission stops this many slots early so control words — including
// the DLL's ResetGraph(1) recovery pair — always find room in a jammed
// pipe.
constexpr uint32_t kCmdRingGp1Reserve = 16;
// The wire protocol paces per word in hardware (the FPGA PCI-Retries each
// GP0/GP1 word, the ISA board stretched IOCHRDY), so the DLL does not poll
// GPUSTAT per word. When the ring is full, the committing I/O cycle
// stretches (IOCHRDY is asserted) for up to roughly this many spins waiting
// for core 0 to drain, before the word is dropped as a last resort.
constexpr unsigned kCommitStretchSpins = 2000;

constexpr uint32_t kPrefetchSize = 256;
constexpr uint32_t kPrefetchMask = kPrefetchSize - 1u;

// Rolling trace of the last words fed to the GPU (as queued: bit32 = GP1),
// dumped by the module's diag when the parser wedges mid-command — names
// the exact stream that caused it.
#if PICOGRAPH_PSX_DEBUG
constexpr uint32_t kTraceSize = 64;
#endif

constexpr uint8_t kInCmdFbWrite = 0x01;
constexpr uint8_t kInCmdFbRead = 0x02;

struct State {
    /* core 1 <-> core 0 command ring */
    uint64_t cmd_ring[kCmdRingSize];
    volatile uint32_t cmd_head;
    volatile uint32_t cmd_tail;
#if PICOGRAPH_PSX_DEBUG
    volatile uint32_t cmd_dropped;
#endif

    /* GPUREAD prefetch ring (core 0 fills, core 1 serves) */
    uint32_t prefetch_ring[kPrefetchSize];
    volatile uint32_t prefetch_head;
    volatile uint32_t prefetch_tail;

    /* Readback discard (the RTL asserts the vram2cpu Fifo_Reset at soft
     * reset and at the start of every new C0 command; GP1(01)'s
     * drawer_reset cancels the transfer but keeps the fifo). Core 0
     * publishes a cut point; core 1 owns the consumer index and applies it
     * before its next read. */
    volatile uint32_t prefetch_flush;
    volatile uint32_t prefetch_flush_head;
    uint32_t prefetch_flush_ack;

    /* Sequencing for GP1 controls that need core 0. GPUInfo is answered
     * immediately on core 1 from the executed drawing-register shadows. */
    volatile uint32_t gp1_pushed;
    volatile uint32_t gp1_executed;
    uint32_t gpuinfo_reset_seq;
    volatile uint32_t gpuinfo[4]; // indices 2..5; core 0 publishes

    /* shadows core 1 answers from */
    volatile uint32_t gpustat_shadow;
    uint32_t gpuread_static; // core 1 owns the GPUREAD latch
    volatile uint8_t incmd_flags;
    volatile uint8_t vbl_latch;
    volatile uint8_t legacy_armed;
    volatile uint8_t legacy_pending;

    /* core 1 byte-assembly state: one shared high-half latch for GP0 and
     * GP1, exactly like the FPGA's io_hi register (B+2 and B+6 both write
     * it). */
    uint16_t io_hi;
    uint8_t gp0_lo;
    uint8_t gp1_lo;
    uint16_t rd_hi;
    uint32_t gpuread_cur;
    bool gpuread_cur_valid;
    uint32_t stat_latch;

#if PICOGRAPH_PSX_DEBUG
    volatile uint32_t gpuread_timeouts;
#endif
    // I/O cycles at 16-bit aliases of the window that are not the board's
    // (0x1340) — stray traffic from other hardware that a 10-bit
    // decode would have swallowed into the byte-pair protocol.
#if PICOGRAPH_PSX_DEBUG
    volatile uint32_t stray_io;
#endif

    /* GPU timestamp the drain stamps writes with (core 0 owns it). */
    int32_t ts;

#if PICOGRAPH_PSX_DEBUG
    /* Wedge-diagnosis trace (core 0 only). */
    uint64_t trace[kTraceSize];
    uint32_t trace_idx;
#endif

    /* GPUSTAT bit-31 extrapolation (240p line parity from the wall clock;
     * the shadow only refreshes at tick cadence). Disabled when
     * line_period_ns is 0 (host tests). */
    volatile uint32_t parity_anchor_us;
    uint32_t line_period_ns;

    // External presentation boundary. GP1 still executes immediately;
    // capture waits for GP0 entries preceding enable/page/mode changes,
    // even when the busy-GPU bypass executes that GP1 out of order.
    uint32_t display_epoch;
    uint32_t display_fence;
    bool display_redraw_pending;
};

static State state;

#if PICOGRAPH_PSX_DEBUG
template<unsigned N>
static inline void debug_trace(volatile uint32_t (&head)[1],
                               volatile uint32_t (&ring)[N], uint32_t value, uint32_t meta)
{
    uint32_t seq = head[0];
    uint32_t off = (seq & (N / 4u - 1u)) * 4u;
    ring[off] = 0;
    DTL_BRIDGE_FENCE_RELEASE();
    ring[off + 1u] = DTL_BRIDGE_TIME_US();
    ring[off + 2u] = value;
    ring[off + 3u] = meta;
    DTL_BRIDGE_FENCE_RELEASE();
    ring[off] = seq + 1u;
    head[0] = seq + 1u;
}
#define PSX_DBG_TRACE(name, value, meta) debug_trace(picograph_psx_debug.name##_head, picograph_psx_debug.name, value, meta)
#else
#define PSX_DBG_TRACE(name, value, meta) ((void)0)
#endif

/* ---- ring helpers -------------------------------------------------------- */

static inline void cmd_push(uint32_t word, bool gp1)
{
    if (gp1) {
        PSX_DBG_INC(gp1_received);
        PSX_DBG_TRACE(control, word, state.cmd_head);
    } else {
        PSX_DBG_INC(gp0_received);
    }
    uint32_t gp1_cmd = (word >> 24) & 0x3fu;
    if (gp1 && gp1_cmd >= 0x10u && gp1_cmd <= 0x1fu) {
        PSX_DBG_INC(gpuinfo_queries);
        // GPUInfo bypasses fifoIn on the FPGA. No cross-core round trip
        // is needed: core 0 publishes each executed drawing register as
        // one aligned word. This must also work while it is rasterizing
        // or waiting on USB. Unimplemented indices preserve the latch.
        uint32_t idx = word & 7u;
        if (idx >= 2u && idx <= 5u) {
            uint32_t executed = state.gp1_executed;
            DTL_BRIDGE_FENCE_ACQUIRE();
            state.gpuread_static = (int32_t)(executed - state.gpuinfo_reset_seq) < 0
                                      ? 0u : state.gpuinfo[idx - 2u];
        }
        return;
    }
    // GP0 admission stops kCmdRingGp1Reserve slots early so control words
    // (the ResetGraph(1) recovery pair above all) always find room even
    // against a jammed pipe.
    uint32_t limit = gp1 ? kCmdRingSize : kCmdRingSize - kCmdRingGp1Reserve;
    uint32_t head = state.cmd_head;
    if (head - state.cmd_tail >= limit) {
        PSX_DBG_INC(commit_stretches);
        // Per-word hardware pacing: hold the ISA cycle briefly for core 0
        // to make room, exactly as the real board held IOCHRDY.
        unsigned spin = kCommitStretchSpins;
        while (head - state.cmd_tail >= limit && spin--) {
            DTL_BRIDGE_RELAX();
        }
        if (head - state.cmd_tail >= limit) {
#if PICOGRAPH_PSX_DEBUG
            state.cmd_dropped = state.cmd_dropped + 1u;
#endif
            return;
        }
    }
    state.cmd_ring[head & kCmdRingMask] = (uint64_t)word | (gp1 ? kCmdGp1Flag : 0ull);
    PSX_DBG_TRACE(ingress, word, (gp1 ? 0x80000000u : 0u) | (head & 0x7fffffffu));
#if PICOGRAPH_PSX_DEBUG
    uint32_t occupancy = head + 1u - state.cmd_tail;
    if (occupancy > picograph_psx_debug.queue_high_water[0]) {
        PSX_DBG_SET(queue_high_water, occupancy);
    }
#endif
    if (gp1) {
        state.gp1_pushed = state.gp1_pushed + 1u;
        if (gp1_cmd == 0) {
            state.gpuinfo_reset_seq = state.gp1_pushed;
        }
    }
    DTL_BRIDGE_FENCE_RELEASE();
    state.cmd_head = head + 1u;
}

static inline bool prefetch_empty()
{
    return state.prefetch_tail == state.prefetch_head;
}

static inline bool prefetch_pop(uint32_t *word)
{
    uint32_t tail = state.prefetch_tail;
    if (tail == state.prefetch_head) {
        return false;
    }
    DTL_BRIDGE_FENCE_ACQUIRE();
    *word = state.prefetch_ring[tail & kPrefetchMask];
    state.prefetch_tail = tail + 1u;
    return true;
}

// Core 0: discard the readback prefetch (the RTL's vram2cpu Fifo_Reset).
// The consumer index belongs to core 1, so publish the cut point and let
// the ISA side apply it before its next read; words core 0 produces after
// this point survive.
static inline void prefetch_flush_now()
{
    state.prefetch_flush_head = state.prefetch_head;
    DTL_BRIDGE_FENCE_RELEASE();
    state.prefetch_flush = state.prefetch_flush + 1u;
}

// Core 1: apply a pending readback discard. Must run before any prefetch
// pop or occupancy check.
static inline void prefetch_sync()
{
    uint32_t f = state.prefetch_flush;
    if (f != state.prefetch_flush_ack) {
        DTL_BRIDGE_FENCE_ACQUIRE();
        state.prefetch_tail = state.prefetch_flush_head;
        state.gpuread_cur_valid = false;
        state.prefetch_flush_ack = f;
    }
}

/* ---- core 1: GPUSTAT / GPUREAD composition ------------------------------ */

static inline uint32_t compose_gpustat()
{
    uint32_t stat = state.gpustat_shadow;

    prefetch_sync();

    // Bit 27: StoreImage words actually available to read right now — the
    // prefetch ring's live occupancy, never a stale shadow. Stays set
    // after FBREAD completes while unread words remain, exactly when the
    // host may still consume them. Once FBREAD has completed/cancelled,
    // let pending commands run before advertising leftovers: a new C0
    // must discard them first. During FBREAD, however, queued GP0 cannot
    // execute until the host reads; masking ready there deadlocks both
    // sides with a full prefetch ring.
    if (prefetch_empty() ||
        (!(state.incmd_flags & kInCmdFbRead) && state.cmd_head != state.cmd_tail)) {
        stat &= ~kStatBit27;
    } else {
        stat |= kStatBit27;
    }

    // Bits 26/28: the ring is the board's input FIFO (fifoIn), and the
    // DLL's poll loops on these bits are its real pacing mechanism — it
    // gates each primitive burst and each transfer header here, then
    // bursts unpaced. Report ready while the backlog is fifoIn-sized;
    // beyond that the host waits exactly as it would for the board's
    // 256-word fifo to drain at drawing speed. (Literal emptiness read
    // busy for a whole tick after any queueing and starved the DLL —
    // hardware regression; near-full let it queue seconds of GPU time
    // ahead of every control word.) Mid-LoadImage streaming still flows:
    // the DLL never polls inside a data burst, and FBWRITE data words
    // drain unconditionally.
    if (state.cmd_head - state.cmd_tail <= kCmdRingReadyWatermark) {
        stat |= kStatBit28;
    } else {
        stat &= ~(kStatBit26 | kStatBit28);
    }

    // Bit 25 (DMA data request): the RTL muxes readiness per GP1(04)
    // direction — 0: zero, 1/2: ReadyRecDMA, 3: ReadySendVRAM — where the
    // GPU model just reports "direction bit 1 set". Recompute from the
    // overlaid bits so the whole status word matches the board.
    uint32_t dir = (stat >> 29) & 3u;
    uint32_t bit25;
    if (dir == 0) {
        bit25 = 0;
    } else if (dir == 3) {
        bit25 = (stat >> 27) & 1u;
    } else {
        bit25 = (stat >> 28) & 1u;
    }
    stat = (stat & ~(1u << 25)) | (bit25 << 25);

    // Bit 31 (odd/even displayed line): the shadow refreshes at tick
    // cadence — many scanlines. In progressive modes, extrapolate the
    // parity from the wall clock and the vblank anchor; interlaced modes
    // keep the shadow's per-field value (correct at tick cadence).
    if (state.line_period_ns != 0 &&
        (stat & ((1u << 22) | (1u << 19))) != ((1u << 22) | (1u << 19))) {
        uint32_t elapsed_us = DTL_BRIDGE_TIME_US() - state.parity_anchor_us;
        if (elapsed_us < 40000u) {
            uint32_t line = (uint32_t)(((uint64_t)elapsed_us * 1000u) / state.line_period_ns);
            stat = (stat & ~(1u << 31)) | ((line & 1u) << 31);
        }
    }
    return stat;
}

static inline void gpuread_fetch()
{
    uint32_t word;
    prefetch_sync();
    if (prefetch_pop(&word)) {
        state.gpuread_static = word;
        state.gpuread_cur = word;
        state.gpuread_cur_valid = true;
        return;
    }
    if (state.incmd_flags & kInCmdFbRead) {
        // Core 0 is still producing StoreImage words; stretch the ISA
        // cycle briefly (IOCHRDY is asserted) rather than tear the stream.
        for (unsigned spin = 0; spin < 2000; ++spin) {
            if (prefetch_pop(&word)) {
                state.gpuread_static = word;
                state.gpuread_cur = word;
                state.gpuread_cur_valid = true;
                return;
            }
            DTL_BRIDGE_RELAX();
        }
        // Underrun past the ISA stretch bound (the FPGA would Retry
        // forever; IOCHRDY cannot). Serve the register shadow — without
        // consuming a stream word, so the GPU-side sequence stays intact —
        // and count it: rdto must read zero in healthy operation.
#if PICOGRAPH_PSX_DEBUG
        state.gpuread_timeouts = state.gpuread_timeouts + 1u;
#endif
        state.gpuread_cur = state.gpuread_static;
        state.gpuread_cur_valid = true;
        return;
    }
    // GPUInfo writes and FIFO reads update this core-1-owned latch.
    // Core 0 must never overwrite it with the GPU's register-only buffer.
    state.gpuread_cur = state.gpuread_static;
    state.gpuread_cur_valid = true;
}

/* ---- core 1: the 16-byte I/O window -------------------------------------- */

// The DTL-H200 decodes exactly 0x1340..0x134f. The bus retains all
// 16 I/O address bits; its small dispatch table only selects a candidate.
// Reject aliases before they can alter the stateful byte-pair assembly.
static inline bool io_port_accepted(uint16_t port)
{
    uint16_t base = port & 0xfff0u;
    return base == 0x1340u;
}

static inline bool io_read(uint16_t port, uint8_t *data)
{
#if PICOGRAPH_PSX_DEBUG
    ++picograph_psx_debug.io_reads[port & 15u];
#endif
    if (!io_port_accepted(port)) {
        PSX_DBG_INC(io_rejected);
#if PICOGRAPH_PSX_DEBUG
        state.stray_io = state.stray_io + 1u;
#endif
        return false;
    }
    switch (port & 0xfu) {
    case 0x0: // GPUREAD byte 0
        if (!state.gpuread_cur_valid) {
            gpuread_fetch();
        }
        *data = (uint8_t)state.gpuread_cur;
        return true;
    case 0x1: // GPUREAD byte 1
        if (!state.gpuread_cur_valid) {
            gpuread_fetch();
        }
        *data = (uint8_t)(state.gpuread_cur >> 8);
        // The 16-bit read of B+0 completes here: consume the word and
        // latch its high half for B+2, as on the FPGA target.
        state.rd_hi = (uint16_t)(state.gpuread_cur >> 16);
        state.gpuread_cur_valid = false;
        return true;
    case 0x2: // GPUREAD byte 2
        *data = (uint8_t)state.rd_hi;
        return true;
    case 0x3: // GPUREAD byte 3
        *data = (uint8_t)(state.rd_hi >> 8);
        return true;
    case 0x4: // GPUSTAT byte 0
        state.stat_latch = compose_gpustat();
        *data = (uint8_t)state.stat_latch;
        return true;
    case 0x5: // GPUSTAT byte 1
        *data = (uint8_t)(state.stat_latch >> 8);
        return true;
    case 0x6: // GPUSTAT byte 2
        state.stat_latch = compose_gpustat();
        *data = (uint8_t)(state.stat_latch >> 16);
        return true;
    case 0x7: // GPUSTAT byte 3
        *data = (uint8_t)(state.stat_latch >> 24);
        return true;
    case 0x8: // Signature 0
        *data = 0x2a;
        return true;
    case 0x9: // Vblank status
        *data = state.vbl_latch ? 0x01 : 0x00;
        return true;
    case 0xa: // Signature 1
        *data = 0x15;
        return true;
    case 0xc: // Signature 2
        *data = 0x1a;
        return true;
    default:  // Unused ports
        *data = 0x00;
        return true;
    }
}

static inline void io_write(uint16_t port, uint8_t data)
{
#if PICOGRAPH_PSX_DEBUG
    ++picograph_psx_debug.io_writes[port & 15u];
    PSX_DBG_TRACE(io_trace, data, port);
#endif
    if (!io_port_accepted(port)) {
        PSX_DBG_INC(io_rejected);
#if PICOGRAPH_PSX_DEBUG
        state.stray_io = state.stray_io + 1u;
#endif
        return;
    }
    switch (port & 0xfu) {
    case 0x0: // GP0 byte 0
        state.gp0_lo = data;
        break;
    case 0x1: // GP0 commit
        cmd_push(((uint32_t)state.io_hi << 16) | ((uint32_t)data << 8) | state.gp0_lo, false);
        break;
    case 0x2: // GP0 byte 2
    case 0x6: // GP1 byte 2
        state.io_hi = (uint16_t)((state.io_hi & 0xff00u) | data);
        break;
    case 0x3: // GP0 byte 3
    case 0x7: // GP1 byte 3
        state.io_hi = (uint16_t)((state.io_hi & 0x00ffu) | ((uint16_t)data << 8));
        break;
    case 0x4: // GP1 byte 0
        state.gp1_lo = data;
        break;
    case 0x5: // GP1 commit
        cmd_push(((uint32_t)state.io_hi << 16) | ((uint32_t)data << 8) | state.gp1_lo, true);
        break;
    case 0x9: // Vblank arm/ack
        // vblank arm/ack: clears the latch, arms the legacy vsync IRQ and
        // acknowledges a pending one.
        state.vbl_latch = 0;
        state.legacy_pending = 0;
        state.legacy_armed = 1;
        break;
    default:  // Ignored writes
        // B+E detection key and the rest of the bank accept writes.
        break;
    }
}

/* ---- core 0: feeding the GPU --------------------------------------------- */

// A GP0 word may be fed without risking the GPU model's authentic
// write-to-full-FIFO drop when:
//  - an FBWRITE is in progress (data words are consumed unconditionally),
//  - otherwise, whenever draw time is available: GPU_WriteCB runs
//    ProcessFIFO after every write, so with DrawTimeAvail >= 0 a completed
//    command executes immediately and the FIFO never accumulates toward
//    the drop threshold (max command length is far below 0x10). Parameter
//    words of an in-flight command MUST flow on this condition — GPUSTAT
//    bit 28 goes low the moment a multi-word command's header enters the
//    FIFO, and gating on it deadlocks the stream (found on hardware).
//  - never during FBREAD: ProcessFIFO doesn't run then, so words would
//    pile up and drop. The host is reading GPUREAD, not writing.
static inline bool gp0_can_feed()
{
    uint8_t incmd = GPU.InCmd;
    if (incmd == INCMD_FBWRITE) {
        return true;
    }
    if (incmd == INCMD_FBREAD) {
        return false;
    }
    return GPU.DrawTimeAvail >= 0;
}

static inline void refresh_gpuinfo()
{
    state.gpuinfo[0] = GPU.tww | (GPU.twh << 5) | (GPU.twx << 10) | (GPU.twy << 15);
    state.gpuinfo[1] = GPU.ClipX0 | (GPU.ClipY0 << 10);
    state.gpuinfo[2] = GPU.ClipX1 | (GPU.ClipY1 << 10);
    state.gpuinfo[3] = (GPU.OffsX & 2047u) | ((GPU.OffsY & 2047u) << 11);
}

static inline void refresh_shadows()
{
    refresh_gpuinfo();
    uint8_t flags = 0;
    if (GPU.InCmd == INCMD_FBWRITE) {
        flags |= kInCmdFbWrite;
    }
    if (GPU.InCmd == INCMD_FBREAD) {
        flags |= kInCmdFbRead;
    }
    state.incmd_flags = flags;
    state.gpustat_shadow = GPU_Read(state.ts, 4);
}

// Execute one GP1 ring entry with the board's 6-bit decode. Returns true
// for GP1(00)/GP1(01): the RTL clears fifoIn on both, so the caller must
// discard the GP0 words admitted before this one.
static inline bool exec_gp1(uint64_t entry, uint32_t position)
{
    uint32_t word = (uint32_t)entry;
    bool was_off = GPU.DisplayOff;
    uint32_t old_x = GPU.DisplayFB_XStart, old_y = GPU.DisplayFB_YStart;
    uint32_t old_mode = GPU.DisplayMode;
    uint32_t old_hstart = GPU.HorizStart, old_hend = GPU.HorizEnd;
    uint32_t old_vstart = GPU.VertStart, old_vend = GPU.VertEnd;
#if PICOGRAPH_PSX_DEBUG
    uint32_t before = GPU.InCmd | (GPU_DebugFifoCount() << 16);
    PSX_DBG_INC(gp1_executed);
    if (((word >> 24) & 0x3fu) == 0) PSX_DBG_INC(soft_resets);
    if (((word >> 24) & 0x3fu) == 1) PSX_DBG_INC(fifo_resets);
#endif
    // The board decodes GP1 on bits 29:24 (6 bits): command bytes
    // 0x40-0xFF are mirrors of 0x00-0x3F — GP1(0x40) is a soft reset
    // there. The GPU model ignores 0x40+ outright, so canonicalize at the
    // bridge for board-exact control writes.
    uint32_t cmd = (word >> 24) & 0x3fu;
    // GPUInfo never enters the ring; cmd_push handles it on core 1.
    word = (cmd << 24) | (word & 0x00ffffffu);
#if PICOGRAPH_PSX_DEBUG
    state.trace[state.trace_idx & (kTraceSize - 1u)] = entry;
    state.trace_idx = state.trace_idx + 1u;
#endif
    GPU_Write(state.ts, 4, word);
    if (cmd == 0x00u || was_off != (bool)GPU.DisplayOff ||
        old_x != GPU.DisplayFB_XStart || old_y != GPU.DisplayFB_YStart ||
        old_mode != GPU.DisplayMode ||
        old_hstart != GPU.HorizStart || old_hend != GPU.HorizEnd ||
        old_vstart != GPU.VertStart || old_vend != GPU.VertEnd) {
        ++state.display_epoch;
        state.display_redraw_pending = true;
        state.display_fence = position;
    }
    PSX_DBG_TRACE(execution, (uint32_t)entry, 0x80000000u | before |
                  (GPU.InCmd << 8) | (GPU_DebugFifoCount() << 24));
    if (cmd == 0x00u) {
        // Soft reset also resets the readback fifo (RTL: softReset drives
        // the vram2cpu Fifo_Reset). GP1(01) does not — its drawer_reset
        // cancels the transfer but keeps the fifo contents.
        prefetch_flush_now();
    }
    // Publish reset register values before acknowledging the control.
    refresh_gpuinfo();
    DTL_BRIDGE_FENCE_RELEASE();
    state.gp1_executed = state.gp1_executed + 1u;
    return cmd == 0x00u || cmd == 0x01u;
}

// The board executes GP1 immediately even while fifoIn backs up behind a
// busy GPU. When the GP0 head can't feed, run the queued control words
// now, in order, marking them consumed for the in-order drain. Returns
// true when a GP1(00)/(01) flushed the pipe: the blocked GP0 backlog
// admitted before it is discarded — exactly the RTL's fifoIn_reset — and
// the caller should re-enter the drain at the new tail.
static inline bool scan_pending_gp1(uint32_t tail)
{
    if (state.gp1_executed == state.gp1_pushed) {
        return false;
    }
    uint32_t head = state.cmd_head;
    DTL_BRIDGE_FENCE_ACQUIRE();
    for (uint32_t i = tail; i != head; ++i) {
        uint64_t entry = state.cmd_ring[i & kCmdRingMask];
        if ((entry & (kCmdGp1Flag | kCmdConsumedFlag)) != kCmdGp1Flag) {
            continue;
        }
        if (exec_gp1(entry, i + 1u)) {
            state.cmd_tail = i + 1u;
            return true;
        }
        state.cmd_ring[i & kCmdRingMask] = entry | kCmdConsumedFlag;
    }
    return false;
}

static inline void drain_cmd_ring(uint32_t budget_us = 1000u)
{
    // Time-budgeted, not word-budgeted: the drain must keep up with the
    // host regardless of how often the tick gets to run.
    uint32_t start = DTL_BRIDGE_TIME_US();
    unsigned check = 0;
    while (state.cmd_tail != state.cmd_head) {
        uint32_t tail = state.cmd_tail;
        DTL_BRIDGE_FENCE_ACQUIRE();
        uint64_t entry = state.cmd_ring[tail & kCmdRingMask];
        if (entry & kCmdConsumedFlag) {
            state.cmd_tail = tail + 1u;
            continue;
        }
        bool gp1 = (entry & kCmdGp1Flag) != 0;
        if (!gp1 && !gp0_can_feed()) {
            if (GPU.InCmd == INCMD_FBREAD) PSX_DBG_INC(readback_waits);
            else PSX_DBG_INC(draw_budget_waits);
            // GPU busy (draw-time backlog or FBREAD): the board's fifoIn
            // backs up but GP1 still executes immediately. A GP1(00)/(01)
            // in the backlog flushes it and re-arms the drain.
            if (scan_pending_gp1(tail)) {
                continue;
            }
            break;
        }
        if (gp1) {
            // At the head there is nothing before it to discard; the
            // flush semantics are the plain tail advance.
            exec_gp1(entry, tail + 1u);
        } else {
#if PICOGRAPH_PSX_DEBUG
            state.trace[state.trace_idx & (kTraceSize - 1u)] = entry;
            state.trace_idx = state.trace_idx + 1u;
#endif
            uint8_t prev_incmd = GPU.InCmd;
#if PICOGRAPH_PSX_DEBUG
            uint32_t before = prev_incmd | (GPU_DebugFifoCount() << 16);
            bool packet_start = before == 0;
            uint32_t write_start = DTL_BRIDGE_TIME_US();
            PSX_DBG_INC(gp0_executed);
            if (packet_start) PSX_DBG_TRACE(packet, (uint32_t)entry, tail);
#endif
            GPU_Write(state.ts, 0, (uint32_t)entry);
#if PICOGRAPH_PSX_DEBUG
            uint32_t write_us = DTL_BRIDGE_TIME_US() - write_start;
            picograph_psx_debug.gpu_write_us[0] += write_us;
            if (write_us > picograph_psx_debug.gpu_write_max_us[0])
                PSX_DBG_SET(gpu_write_max_us, write_us);
#endif
            PSX_DBG_TRACE(execution, (uint32_t)entry, before | (GPU.InCmd << 8) |
                          (GPU_DebugFifoCount() << 24) | (packet_start ? 0x40000000u : 0u));
            if (((uint32_t)entry >> 24) >= 0xe2u && ((uint32_t)entry >> 24) <= 0xe5u) {
                refresh_gpuinfo();
            }
            if (GPU.InCmd == INCMD_FBREAD && prev_incmd != INCMD_FBREAD) {
                // New C0: the RTL resets the vram2cpu fifo as the command
                // starts, discarding leftovers of an abandoned StoreImage
                // before fresh words are produced.
                prefetch_flush_now();
            }
        }
        state.cmd_tail = tail + 1u;
        ++check;
        if ((check & 255u) == 0) {
            // Long bursts must not leave the host polling stale ready
            // bits or a stale GPUREAD.
            refresh_shadows();
        }
        // One word can synchronously rasterize an entire primitive. Check
        // after every word, so another 63 words cannot hide many full draws.
        if ((DTL_BRIDGE_TIME_US() - start) >= budget_us) {
            break;
        }
    }
}

static inline void fill_prefetch()
{
    while (GPU.InCmd == INCMD_FBREAD) {
        uint32_t head = state.prefetch_head;
        if (head - state.prefetch_tail >= kPrefetchSize) {
            break;
        }
        state.prefetch_ring[head & kPrefetchMask] = GPU_ReadDMA();
        DTL_BRIDGE_FENCE_RELEASE();
        state.prefetch_head = head + 1u;
    }
}

// One core-0 service quantum: drain, keep the readback flowing, republish.
static inline void service(uint32_t budget_us = 1000u)
{
    drain_cmd_ring(budget_us);
    fill_prefetch();
    refresh_shadows();
}

/* ---- display geometry (GP1 05/06/07/08) ----------------------------------- */

// Decoded the way the board presents it: the mode selects the dot clock,
// the GP1(06)/GP1(07) display ranges select how much of VRAM is visible.
// The FPGA's scaler does the same before stretching to its fixed raster.
struct DisplayGeometry {
    unsigned fbx;
    unsigned fby;
    unsigned width;   // visible pixels per line (0 = blank range)
    unsigned height;  // visible display lines (240p: per frame; 480i: both fields)
    unsigned scale;   // vertical doubling for the output pipeline
    bool interlaced;
    bool rgb24;
    bool off;
    unsigned mode;
    unsigned hstart, hend, vstart, vend;

    bool operator==(const DisplayGeometry &o) const
    {
        return fbx == o.fbx && fby == o.fby && width == o.width &&
               height == o.height && scale == o.scale &&
               interlaced == o.interlaced && rgb24 == o.rgb24 &&
               off == o.off && mode == o.mode;
    }
    bool operator!=(const DisplayGeometry &o) const { return !(*this == o); }
};

static inline DisplayGeometry display_geometry()
{
    static const uint8_t kDotClockRatios[5] = {10, 8, 5, 4, 7};

    DisplayGeometry g;
    g.mode = GPU.DisplayMode;
    g.off = GPU.DisplayOff;
    g.fbx = GPU.DisplayFB_XStart & 1023u;
    g.fby = GPU.DisplayFB_YStart & 511u;
    g.rgb24 = (g.mode & DISP_RGB24) != 0;
    g.interlaced = (g.mode & DISP_VERT480) && (g.mode & DISP_INTERLACED);
    g.hstart = GPU.HorizStart & 0xfffu;
    g.hend = GPU.HorizEnd & 0xfffu;
    g.vstart = GPU.VertStart & 0x3ffu;
    g.vend = GPU.VertEnd & 0x3ffu;

    unsigned dmc = (g.mode & 0x40u) ? 4u : (g.mode & 3u);
    unsigned ratio = kDotClockRatios[dmc];
    unsigned dmw = 2800u / ratio;

    // Visible width in pixels from the horizontal display range, clamped
    // to the mode's maximum; degenerate ranges show nothing (black).
    unsigned width = (g.hend > g.hstart) ? (g.hend - g.hstart) / ratio : 0u;
    if (width > dmw) {
        width = dmw;
    }
    g.width = width;

    // Visible lines from the vertical display range (this is how PAL's
    // 256-line setup and letterboxed modes present); interlace shows both
    // fields' lines.
    unsigned lines = (g.vend > g.vstart) ? (g.vend - g.vstart) : 0u;
    if (lines > 256u) {
        lines = 256u;
    }
    if (g.interlaced) {
        g.height = lines * 2u;
        g.scale = 1u;
    } else {
        g.height = lines;
        g.scale = 2u;
    }
    if (g.height > 512u) {
        g.height = 512u;
    }
    return g;
}

// Decode one display line from VRAM into packed pixels via the caller's
// packer (r,g,b) -> pixel. Handles 15bpp and 24bpp display modes.
template <typename PackFn>
static inline void decode_display_line(const DisplayGeometry &g,
                                       unsigned line,
                                       uint32_t *out,
                                       PackFn pack)
{
    if (g.off || g.width == 0) {
        for (unsigned x = 0; x < (g.width ? g.width : 1u); ++x) {
            out[x] = pack(0, 0, 0);
        }
        return;
    }

    unsigned row = (g.fby + line) & 511u;
    if (g.rgb24) {
        uint32_t byte_base = ((uint32_t)row << 11) + ((g.fbx & 1023u) << 1);
        for (unsigned x = 0; x < g.width; ++x) {
            uint32_t p = byte_base + x * 3u;
            uint8_t r = pg_vram_read8(((uint32_t)row << 11) + (p & 2047u));
            uint8_t gg = pg_vram_read8(((uint32_t)row << 11) + ((p + 1u) & 2047u));
            uint8_t b = pg_vram_read8(((uint32_t)row << 11) + ((p + 2u) & 2047u));
            out[x] = pack(r, gg, b);
        }
    } else {
        uint32_t row_base = (uint32_t)row << 10;
        for (unsigned x = 0; x < g.width; ++x) {
            uint16_t p = pg_vram_read16(row_base | ((g.fbx + x) & 1023u));
            uint8_t r = (uint8_t)((p & 31u) << 3);
            uint8_t gg = (uint8_t)(((p >> 5) & 31u) << 3);
            uint8_t b = (uint8_t)(((p >> 10) & 31u) << 3);
            out[x] = pack((uint8_t)(r | (r >> 5)),
                          (uint8_t)(gg | (gg >> 5)),
                          (uint8_t)(b | (b >> 5)));
        }
    }
}

}  // namespace dtl

#endif
