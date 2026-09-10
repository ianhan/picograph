#pragma once

#include <cstddef>
#include <cstdint>

namespace picograph {

// Physical VRAM damage, independent of the guest's current display mapping.
// Each producer owns one bank (0: render/blit core, 1: ISA core). Publishing
// after the VRAM stores with release ordering lets an acquire drain observe
// that producer's data. Separate banks preserve this ordering when both cores
// write one block; a shared flag with plain stores would coalesce publication
// from different producers. Each bank also has a pending hint so an idle tick
// reads only two bytes instead of scanning VRAM flags. A single-byte mark uses
// two release stores; only the consumer performs atomic read/modify/write.
template <std::size_t VramBytes, unsigned BlockShift = 12>
class PhysicalVramDirty {
    static_assert(VramBytes > 0 && VramBytes <= UINT32_MAX,
                  "VRAM must fit nonempty 32-bit physical offset ranges");
    static_assert(BlockShift < 32, "Block size must fit a 32-bit offset");
    static constexpr uint32_t kBlockBytes = uint32_t{1} << BlockShift;
    static constexpr std::size_t kBlockCount = (VramBytes - 1) / kBlockBytes + 1;

public:
    PhysicalVramDirty() = default;
    PhysicalVramDirty(const PhysicalVramDirty &) = delete;
    PhysicalVramDirty &operator=(const PhysicalVramDirty &) = delete;

    // Initialization only: no producer or consumer may be active during reset.
    void reset()
    {
        for (unsigned producer = 0; producer < 2; ++producer) {
            for (std::size_t block = 0; block < kBlockCount; ++block) {
                flags_[producer][block] = 0;
            }
            pending_[producer] = 0;
        }
    }

    // Call after the actual VRAM store. The caller normalizes banked/wrapped
    // addresses; out-of-range offsets or producer IDs are ignored, not wrapped.
    // Force inlining keeps publication inside RAM-resident ISA callers.
    [[gnu::always_inline]] void mark(uint32_t offset, unsigned producer = 1)
    {
        if (offset < VramBytes && producer < 2) {
            __atomic_store_n(&flags_[producer][offset >> BlockShift], uint8_t{1}, __ATOMIC_RELEASE);
            __atomic_store_n(&pending_[producer], uint8_t{1}, __ATOMIC_RELEASE);
        }
    }

    // Publish a half-open byte range, clipped to VRAM without addition overflow.
    // A guest write wrapping around VRAM must publish its two physical ranges.
    [[gnu::always_inline]] void mark_range(uint32_t offset, uint32_t length, unsigned producer = 1)
    {
        if (offset >= VramBytes || length == 0 || producer >= 2) {
            return;
        }
        const uint32_t available = static_cast<uint32_t>(VramBytes - offset);
        const uint32_t covered = length < available ? length : available;
        const std::size_t last = (offset + covered - 1) >> BlockShift;
        for (std::size_t block = offset >> BlockShift; block <= last; ++block) {
            __atomic_store_n(&flags_[producer][block], uint8_t{1}, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&pending_[producer], uint8_t{1}, __ATOMIC_RELEASE);
    }

    // One consumer takes both pending hints BEFORE scanning block flags, then
    // drains the selected banks in physical order. Both selected bank flags
    // are cleared BEFORE callback(first, end), whose arguments are physical
    // byte offsets. A concurrent publication is either acquired here or stays
    // pending for a later consume; this is not one atomic snapshot of VRAM.
    //
    // Callback must return normally. Before attempting drawing or other
    // fallible work, the caller must transfer the consumed ranges (or the
    // returned "any" for a full redraw) into persistent dirty/page state.
    // A failed draw must leave that state dirty. A callback that throws or
    // fails loses its consumed flags; they are not automatically restored.
    template <typename Callback>
    bool consume(Callback &&callback)
    {
        bool selected[2] = {};
        for (unsigned producer = 0; producer < 2; ++producer) {
            auto *pending = &pending_[producer];
            selected[producer] = __atomic_load_n(pending, __ATOMIC_RELAXED) != 0 &&
                                 __atomic_exchange_n(pending, uint8_t{0}, __ATOMIC_ACQUIRE) != 0;
        }
        if (!selected[0] && !selected[1]) {
            return false;
        }
        bool any = false;
        for (std::size_t block = 0; block < kBlockCount; ++block) {
            bool dirty = false;
            for (unsigned producer = 0; producer < 2; ++producer) {
                if (!selected[producer]) {
                    continue;
                }
                auto *flag = &flags_[producer][block];
                // Avoid exclusive accesses to clean blocks. A publish after
                // this zero check stays set for the next scan.
                if (__atomic_load_n(flag, __ATOMIC_RELAXED) != 0 &&
                    __atomic_exchange_n(flag, uint8_t{0}, __ATOMIC_ACQUIRE) != 0) {
                    dirty = true;
                }
            }
            if (!dirty) {
                continue;
            }
            any = true;
            const uint32_t first = static_cast<uint32_t>(block * kBlockBytes);
            const uint32_t available = static_cast<uint32_t>(VramBytes - first);
            const uint32_t span = available < kBlockBytes ? available : kBlockBytes;
            callback(first, first + span);
        }
        return any;
    }

private:
    uint8_t flags_[2][kBlockCount] = {};
    uint8_t pending_[2] = {};
};

} // namespace picograph
