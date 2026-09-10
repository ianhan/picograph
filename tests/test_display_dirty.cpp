#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

// Inspect the real page/version state; only the USB/GC transport is stubbed.
#define private public
#include "modules/dlodirty.h"
#undef private
#include "framework/vram_dirty.h"

#define __time_critical_func(name) name
#define PG_PERF_ADD(...) ((void)0)

extern "C" long GCWidth(GC *) { return 640; }
extern "C" long GCHeight(GC *) { return 480; }
extern "C" unsigned long GCDeviceBase(GC *gc) { return gc->bitmap.deviceBase; }
extern "C" void GCSetDeviceBase(GC *gc, unsigned long base) { gc->bitmap.deviceBase = base; }
extern "C" GCBOOL GCPresentDeviceBase(GC *, unsigned long) { return GCTRUE; }

namespace picograph {

constexpr bool kEnableDirtyLineSkip = true;
static unsigned copies;

void DloDirtyDisplay::end_access(RenderContext *ctx) { ctx->access_open = false; }
bool DloDirtyDisplay::copy_from_base(RenderContext *, unsigned long, long, long,
                                     long, long, long, long, bool)
{
    ++copies;
    return true;
}

// These are extracted verbatim from dlodirty.cpp, not reimplementations of
// dirty accounting, page cloning, presentation, or frame-state decisions.
#include "display_dirty_under_test.h"

} // namespace picograph

using picograph::DloDirtyDisplay;
using picograph::PhysicalVramDirty;

DloDirtyDisplay fixture(unsigned pages, bool stale_draw_page = false)
{
    DloDirtyDisplay display;
    display.reset(640, 512, nullptr, "test");
    display.take_content_dirty();
    display.take_full_render_dirty();
    display.frame_valid = display.initialized = display.pages_ready = true;
    display.source_width = display.canvas_width = 640;
    display.source_height = display.canvas_height = 4;
    display.render_frame = display.render_full_frame = display.render_full_frame_from_start = false;
    display.page_count = pages;
    display.visible_page = 0;
    display.draw_page = pages > 1 ? 1 : 0;
    for (unsigned page = 0; page < 3; ++page) {
        display.page_content_valid[page] = true;
        display.page_generation[page] = stale_draw_page && page != 0 ? 0 : 1;
        display.page_clear_pending[page] = false;
        display.page_base[page] = page * 1000;
    }
    return display;
}

std::vector<unsigned> frame(DloDirtyDisplay &display, int write_at_line = -1, unsigned target_line = 0)
{
    GC gc{};
    gc.bitmap.handle = 1;
    DloDirtyDisplay::RenderContext ctx{&gc, false, false};
    std::vector<unsigned> drawn;
    for (unsigned line = 0; line < 4; ++line) {
        if (static_cast<int>(line) == write_at_line) {
            display.mark_line_range_dirty(target_line, target_line + 1);
        }
        // Same readiness/skip/version order as the scanline modules. Pixel
        // encoding is outside this test; acknowledge a successful line draw.
        if (display.render_frame) {
            display.ensure_draw_page_ready_for_partial(&ctx);
        }
        if (display.should_skip_line(line)) {
            continue;
        }
        if (display.render_frame) {
            display.ensure_draw_page_ready_for_partial(&ctx);
        }
        drawn.push_back(line);
        display.clear_line_dirty(display.draw_page, line, display.line_dirty_version(line));
        display.usb_pending = ctx.emitted = true;
    }
    display.queue_frame(&ctx);
    display.publish_frame(0, 640, 4, 1, 640, 4);
    return drawn;
}

void repeated_blocks_remain_selective()
{
    for (const auto &limits : {std::pair<unsigned, unsigned>{512, 26}, {1024, 8}}) {
        auto display = fixture(3);
        display.max_lines_ = limits.first;
        PhysicalVramDirty<4096> physical;
        uint32_t previous_version = 0;
        for (unsigned repeat = 0; repeat < 5000; ++repeat) {
            physical.mark(0);
            assert(physical.consume([&](uint32_t first, uint32_t end) {
                assert(first == 0 && end == 4096);
                display.mark_line_range_dirty(0, limits.second);
            }));
            const uint32_t version = display.line_dirty_version(0);
            assert(version != previous_version);
            assert(display.content_dirty_pending());
            assert(!display.full_render_dirty_pending());
            assert(display.is_line_dirty(display.draw_page, 0));
            assert(!display.is_line_dirty(display.draw_page, limits.second));
            previous_version = version;
            // Repeatedly redrawing that line must not prevent a later write
            // to the same block from advancing its dirty version again.
            display.clear_line_dirty(display.draw_page, 0, version);
        }
    }
}

void isolated_writes_survive_frame_boundaries_and_cloning()
{
    for (unsigned pages : {1u, 3u}) {
        for (bool stale : {false, true}) {
            if (pages == 1 && stale) {
                continue;
            }
            auto future = fixture(pages, stale);
            picograph::copies = 0;
            assert((frame(future, 1, 3) == std::vector<unsigned>{3}));
            assert(frame(future).empty());
            assert(frame(future).empty());
            assert(!future.render_frame && !future.render_full_frame);
            if (pages == 3) {
                assert(picograph::copies != 0);
            }

            auto past = fixture(pages, stale);
            assert(frame(past, 2, 0).empty());
            assert((frame(past) == std::vector<unsigned>{0}));
            assert(frame(past).empty());
            assert(!past.render_frame && !past.render_full_frame);
        }
    }
}

void newer_version_survives_old_draw_and_clone()
{
    auto display = fixture(3);
    display.mark_line_range_dirty(1, 2);
    const uint32_t rendered_version = display.line_dirty_version(1);
    display.mark_line_range_dirty(1, 2); // New publication after the draw's snapshot.
    display.clear_line_dirty(1, 1, rendered_version);
    assert(display.is_line_dirty(1, 1));

    GC gc{};
    gc.bitmap.handle = 1;
    DloDirtyDisplay::RenderContext ctx{&gc, false, false};
    assert(display.clone_page(&ctx, 1, 2));
    assert(display.line_page_version_[2][1] == rendered_version);
    assert(display.is_line_dirty(2, 1));

    display.clear_line_dirty(1, 1, display.line_dirty_version(1));
    assert(!display.is_line_dirty(1, 1));
    assert(display.is_line_dirty(2, 1)); // Acknowledgement is per display page.
}

void legitimate_full_invalidation_is_preserved()
{
    auto requested = fixture(3);
    requested.request_dirty();
    assert(frame(requested).empty()); // Start the full render at the next frame.
    assert(requested.render_full_frame && requested.render_full_frame_from_start);
    assert((frame(requested) == std::vector<unsigned>{0, 1, 2, 3}));
    assert(frame(requested).empty());

    auto geometry = fixture(3);
    geometry.publish_frame(0, 800, 4, 1, 800, 4);
    assert(geometry.render_full_frame);

    auto no_clone = fixture(3);
    for (auto &valid : no_clone.page_content_valid) {
        valid = false;
    }
    no_clone.mark_line_range_dirty(1, 2);
    no_clone.publish_frame(0, 640, 4, 1, 640, 4);
    assert(no_clone.render_full_frame);
}

void range_clipping_is_unchanged()
{
    auto display = fixture(1);
    display.mark_line_range_dirty(10, 10);
    display.mark_line_range_dirty(512, UINT32_MAX);
    assert(!display.content_dirty_pending());
    display.mark_line_range_dirty(511, UINT32_MAX);
    assert(display.is_line_dirty(0, 511));
    assert(!display.is_line_dirty(0, 510));
    assert(!display.full_render_dirty_pending());
}

int main()
{
    repeated_blocks_remain_selective();
    isolated_writes_survive_frame_boundaries_and_cloning();
    newer_version_survives_old_draw_and_clone();
    legitimate_full_invalidation_is_preserved();
    range_clipping_is_unchanged();
    std::puts("Display dirty lifecycle: repeated blocks, versions, frame boundaries, and page clones passed");
}
