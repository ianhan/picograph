#pragma once

#include <cstdint>

namespace picograph::perf {

enum Metric : unsigned {
#define PG_PERF_METRIC(name) name,
#include "perf_metrics.def"
#undef PG_PERF_METRIC
    metric_count
};

#if PICOGRAPH_PROFILE

// Each counter has one writer. Core 0 owns metrics/mode; core 1 owns isa.
// SWD reads aligned 32-bit words while running. Snapshots are not atomic;
// the collector records their duration and uses modulo deltas, never resets.
struct IsaStats {
    uint32_t calls, samples, cycles, max_cycles;
};
struct Block {
    uint32_t magic, version, clock_hz, count, flags;
    uint32_t width, height, bpp, gdc5, gdc6, seq1, crtc17;
    uint32_t metrics[metric_count];
    IsaStats isa[4]; // IO read, IO write, VRAM read, VRAM write (excludes ROM)
};
static_assert(sizeof(Block) == 4u * (12u + metric_count + 16u), "Update the SWD capture ABI with this layout");
extern "C" volatile Block picograph_perf;

inline __attribute__((always_inline)) uint32_t cycles()
{
    return *reinterpret_cast<volatile uint32_t *>(0xe0001004u);
}
inline __attribute__((always_inline)) void init_core()
{
    *reinterpret_cast<volatile uint32_t *>(0xe000edfcu) |= 1u << 24;
    *reinterpret_cast<volatile uint32_t *>(0xe0001000u) |= 1u;
}
inline __attribute__((always_inline)) void add(Metric metric, uint32_t value = 1)
{
    picograph_perf.metrics[metric] += value;
}

class Scope {
    Metric metric_;
    uint32_t start_;
public:
    inline __attribute__((always_inline)) explicit Scope(Metric metric)
        : metric_(metric), start_(cycles()) {}
    inline __attribute__((always_inline)) ~Scope() { add(metric_, cycles() - start_); }
};

// Sample 1/256 handler calls after the bus dispatcher has asserted IOCHRDY.
// This measures handler cost, NOT strobe-to-ready latency. No logging, locks,
// division or flash calls are added to the core 1 handler.
class IsaScope {
    volatile IsaStats &stats_;
    bool sampled_;
    uint32_t start_;
public:
    inline __attribute__((always_inline)) explicit IsaScope(unsigned kind)
        : stats_(picograph_perf.isa[kind]),
          sampled_((++stats_.calls & 255u) == 1u),
          start_(sampled_ ? cycles() : 0) {}
    inline __attribute__((always_inline)) ~IsaScope()
    {
        if (sampled_) {
            uint32_t elapsed = cycles() - start_;
            stats_.samples++;
            stats_.cycles += elapsed;
            if (elapsed > stats_.max_cycles) stats_.max_cycles = elapsed;
        }
    }
};

#define PG_PERF_SCOPE(metric) ::picograph::perf::Scope pg_perf_scope(::picograph::perf::metric)
#define PG_PERF_ADD(metric, ...) ::picograph::perf::add(::picograph::perf::metric, ##__VA_ARGS__)
#define PG_PERF_ISA(kind) ::picograph::perf::IsaScope pg_perf_isa(kind)

#else
inline void init_core() {}
#define PG_PERF_SCOPE(metric) ((void)0)
#define PG_PERF_ADD(metric, ...) ((void)0)
#define PG_PERF_ISA(kind) ((void)0)
#endif

} // namespace picograph::perf
