#include "framework/vram_dirty.h"

#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

using picograph::PhysicalVramDirty;
using Range = std::pair<uint32_t, uint32_t>;

static_assert(sizeof(PhysicalVramDirty<256 * 1024>) == 130, "Bounded VGA tracking storage");
static_assert(sizeof(PhysicalVramDirty<4 * 1024 * 1024>) == 2050, "Bounded CL tracking storage");

template <typename Tracker>
std::vector<Range> drain(Tracker &tracker)
{
    std::vector<Range> ranges;
    const bool any = tracker.consume([&](uint32_t first, uint32_t end) {
        ranges.emplace_back(first, end);
    });
    assert(any == !ranges.empty());
    return ranges;
}

void initialization_and_bounds()
{
    PhysicalVramDirty<8200> tracker;
    assert(drain(tracker).empty());
    tracker.mark(0);
    tracker.mark(4095, 0);
    tracker.mark(4096);
    tracker.mark(8199, 0);
    tracker.mark(8200);
    tracker.mark(UINT32_MAX);
    tracker.mark(0, 2);
    tracker.mark(0, UINT32_MAX);
    assert((drain(tracker) == std::vector<Range>{{0, 4096}, {4096, 8192}, {8192, 8200}}));
    assert(drain(tracker).empty());

    tracker.mark(0, 0);
    tracker.mark(8199, 1);
    tracker.reset();
    assert(drain(tracker).empty());
    for (unsigned i = 0; i < 1000; ++i) {
        assert(!tracker.consume([](uint32_t, uint32_t) { assert(false); }));
    }
}

void exhaustive_clipped_ranges()
{
    // Partial last block plus every offset/length near each block boundary.
    for (uint32_t offset = 0; offset < 42; ++offset) {
        for (uint32_t length = 0; length < 47; ++length) {
            for (unsigned producer = 0; producer < 3; ++producer) {
                PhysicalVramDirty<33, 3> tracker;
                tracker.mark_range(offset, length, producer);
                std::array<bool, 5> touched{};
                if (producer < 2) {
                    for (uint32_t byte = 0; byte < 33; ++byte) {
                        if (byte >= offset && byte-offset < length) {
                            touched[byte/8] = true;
                        }
                    }
                }
                std::vector<Range> expected;
                for (unsigned block = 0; block < touched.size(); ++block) {
                    if (touched[block]) {
                        expected.emplace_back(block*8, block == 4 ? 33 : block*8+8);
                    }
                }
                assert(drain(tracker) == expected);
                assert(drain(tracker).empty());
            }
        }
    }

    PhysicalVramDirty<8200> clipped;
    clipped.mark_range(8199, UINT32_MAX);
    clipped.mark_range(UINT32_MAX, UINT32_MAX);
    clipped.mark_range(0, 0);
    clipped.mark_range(0, UINT32_MAX, 2);
    assert((drain(clipped) == std::vector<Range>{{8192, 8200}}));
    clipped.mark_range(4090, UINT32_MAX, 0);
    assert((drain(clipped) == std::vector<Range>{{0, 4096}, {4096, 8192}, {8192, 8200}}));

    PhysicalVramDirty<4 * 1024 * 1024> largest;
    largest.mark_range(0, UINT32_MAX);
    const auto all = drain(largest);
    assert(all.size() == 1024);
    assert((all.front() == Range{0, 4096}));
    assert((all.back() == Range{4*1024*1024-4096, 4*1024*1024}));
}

void coalescing_and_publications_during_consume()
{
    PhysicalVramDirty<8192> tracker;
    for (unsigned i = 0; i < 100000; ++i) {
        tracker.mark(i & 4095, i & 1);
    }
    unsigned callbacks = 0;
    assert(tracker.consume([&](uint32_t first, uint32_t end) {
        assert(first == 0 && end == 4096);
        ++callbacks;
        // Both banks must have been drained before callback. These new marks
        // must survive even if both banks were also set before the callback.
        tracker.mark(0, 0);
        tracker.mark(0, 1);
    }));
    assert(callbacks == 1);
    assert((drain(tracker) == std::vector<Range>{{0, 4096}}));
    assert(drain(tracker).empty());

    // consume is an ordered per-block drain, not a globally atomic snapshot.
    tracker.mark(0);
    callbacks = 0;
    assert(tracker.consume([&](uint32_t first, uint32_t) {
        ++callbacks;
        tracker.mark(first == 0 ? 4096 : 0);
    }));
    assert(callbacks == 2); // Forward publication reached in this scan.
    assert((drain(tracker) == std::vector<Range>{{0, 4096}})); // Earlier block is pending.

    // Hints are taken before scanning. A bank with no initial hint stays
    // untouched even if it publishes a later block during this scan.
    tracker.mark(0, 1);
    callbacks = 0;
    assert(tracker.consume([&](uint32_t first, uint32_t) {
        assert(first == 0);
        ++callbacks;
        tracker.mark(4096, 0);
    }));
    assert(callbacks == 1);
    assert((drain(tracker) == std::vector<Range>{{4096, 8192}}));
    assert(drain(tracker).empty());
}

void two_producers_publish_during_callback()
{
    PhysicalVramDirty<4096> tracker;
    std::atomic<bool> in_callback{false};
    std::array<std::atomic<bool>, 2> done{};
    std::array<std::thread, 2> writers;
    tracker.mark(0, 0);
    tracker.mark(0, 1);
    for (unsigned producer = 0; producer < 2; ++producer) {
        done[producer].store(false);
        writers[producer] = std::thread([&, producer] {
            while (!in_callback.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            tracker.mark(0, producer);
            done[producer].store(true, std::memory_order_release);
        });
    }
    unsigned callbacks = 0;
    assert(tracker.consume([&](uint32_t, uint32_t) {
        ++callbacks;
        in_callback.store(true, std::memory_order_release);
        while (!done[0].load(std::memory_order_acquire) || !done[1].load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    }));
    for (auto &writer : writers) {
        writer.join();
    }
    assert(callbacks == 1);
    assert((drain(tracker) == std::vector<Range>{{0, 4096}}));
    assert(drain(tracker).empty());
}

void concurrent_publication_rounds()
{
    PhysicalVramDirty<4096> tracker;
    std::array<std::atomic<uint32_t>, 2> payload{};
    std::atomic<unsigned> acknowledged{0};
    constexpr unsigned rounds = 5000;
    std::array<std::thread, 2> writers;
    for (unsigned producer = 0; producer < 2; ++producer) {
        payload[producer].store(0);
        writers[producer] = std::thread([&, producer] {
            for (unsigned round = 1; round <= rounds; ++round) {
                while (acknowledged.load(std::memory_order_acquire) != round-1) {
                    std::this_thread::yield();
                }
                payload[producer].store(round, std::memory_order_relaxed);
                tracker.mark(0, producer);
            }
        });
    }
    for (unsigned round = 1; round <= rounds; ++round) {
        bool observed = false;
        while (!observed) {
            tracker.consume([&](uint32_t, uint32_t) {
                // No producer completion flag is acquired before these reads:
                // publication comes through the production dirty tracker.
                observed = payload[0].load(std::memory_order_relaxed) == round &&
                           payload[1].load(std::memory_order_relaxed) == round;
            });
            if (!observed) {
                std::this_thread::yield();
            }
        }
        acknowledged.store(round, std::memory_order_release);
    }
    for (auto &writer : writers) {
        writer.join();
    }
}

void failed_draw_and_page_state_contract()
{
    PhysicalVramDirty<4096> tracker;
    std::array<bool, 3> page_dirty{};
    auto transfer = [&](uint32_t first, uint32_t end) {
        assert(first == 0 && end == 4096);
        page_dirty.fill(true);
    };
    tracker.mark(0);
    assert(tracker.consume(transfer));
    assert(drain(tracker).empty()); // Responsibility moved into page state.

    try {
        // Rendering is fallible, but occurs AFTER callback transferred damage.
        throw std::runtime_error("Simulated display transfer failure");
    } catch (const std::runtime_error &) {
        assert(page_dirty[0] && page_dirty[1] && page_dirty[2]);
    }
    page_dirty[0] = false; // A later successful draw only makes this page current.
    assert(!page_dirty[0] && page_dirty[1] && page_dirty[2]);

    tracker.mark(1, 0); // A blit while another page draws must survive the old batch.
    assert(tracker.consume(transfer));
    assert(page_dirty[0] && page_dirty[1] && page_dirty[2]);
    // A mapping/page change requires invalidation even without new VRAM writes.
    page_dirty.fill(false);
    assert(!tracker.consume(transfer));
    page_dirty.fill(true);
    assert(page_dirty[0] && page_dirty[1] && page_dirty[2]);
}

int main()
{
    initialization_and_bounds();
    exhaustive_clipped_ranges();
    coalescing_and_publications_during_consume();
    two_producers_publish_during_callback();
    concurrent_publication_rounds();
    failed_draw_and_page_state_contract();
    std::puts("Physical VRAM dirty tracker: bounds, coalescing, concurrency, and page ownership passed");
}
