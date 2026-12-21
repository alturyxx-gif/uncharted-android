// SPDX-License-Identifier: GPL-2.0-or-later
// g2-arm64: the stream dedupe's table (BB_STREAM_DEDUPE, vk_rasterizer.cpp CollectRingBindings),
// stage A only. A stream-path buffer whose bytes match a copy made in the constant ring's current
// epoch binds that copy instead of copying again.
//
// Compare (BB_STREAM_DEDUPE_COMPARE=1, an experiment): every slot keeps the bytes of its copy in CPU memory of its own (the ring
// itself is write-combined, too slow to read). A lookup checks the slot's address, size and epoch
// first and compares the guest bytes with the slot's bytes only when those match: no hash, and a
// copy made under another address or in an older epoch costs nothing to rule out. A copy goes
// guest -> slot -> ring, so the ring holds exactly the bytes the slot is compared against even if
// the guest writes them meanwhile. A valid entry (position >= EpochStart) points at ring bytes the
// ring keeps (ConstantRing::Kept never lets an allocation overwrite the current epoch), and the
// slot's bytes change only with the entry. The slots' bytes stay in place frame after frame, so
// the copies of a buffer the game rewrites land on cached lines. A slot holds the power of two
// (256 B at least) its copy fits in; past `budget` bytes in all a slot that would grow keeps no
// copy (no dedupe for it until a smaller copy fits).
//
// The PC microbenchmark (tests/bench_stream_dedupe.cpp, 2026-12-21) found Compare 2-4x cheaper
// for a hit whose bytes are in L1, but 15-30% dearer over frames shaped like the games' (sources
// and kept bytes past L1: twice the bytes read, and every miss writes the slot's copy as well).
// Unmeasured on ARM64; for an A/B on the phone.
//
// Hash (default): XXH3 of every source compared with the slot's hash, then the slot's address,
// size and epoch.

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <memory>

#include <xxhash.h>

#include "common/types.h"

namespace Vulkan {

class StreamDedupe {
public:
    enum class Mode { Compare, Hash };

    struct Entry {
        VAddr address;
        u64 hash;     ///< Hash mode only
        u64 position; ///< ring position of the copy
        u64 offset;   ///< ring offset of the copy
        u64 size;
    };
    static constexpr u32 SlotBits = 13;
    static constexpr u32 Slots = 1u << SlotBits;

    struct Lookup {
        Entry* entry;
        u64 hash;      ///< Hash mode: the source's hash, stored by Store
        u64 examined;  ///< bytes of the source read by the check (hashed or compared)
        bool reuse;    ///< entry->offset holds the same bytes, in the current epoch
    };

    /// `budget`: the most bytes the slots keep in all (Compare mode).
    void Init(Mode mode_, u64 budget_) {
        mode = mode_;
        budget = budget_;
    }

    [[nodiscard]] Mode GetMode() const noexcept {
        return mode;
    }

    u32 SlotIndex(VAddr address, u64 size) const {
        const u64 key = (address ^ (size << 40)) * 0x9E3779B97F4A7C15ull;
        return u32(key >> (64 - SlotBits));
    }
    Entry& Slot(VAddr address, u64 size) {
        return table[SlotIndex(address, size)];
    }

    /// `source`: the guest bytes at `address` (host mapped); `epoch_start`: the ring's
    /// EpochStart.
    Lookup Find(VAddr address, const u8* source, u64 size, u64 epoch_start) {
        Entry& entry = Slot(address, size);
        const bool same = entry.address == address && entry.size == size &&
                          entry.position >= epoch_start;
        if (mode == Mode::Hash) {
            const u64 hash = XXH3_64bits(source, size);
            return {&entry, hash, size, same && entry.hash == hash};
        }
        if (!same) {
            return {&entry, 0, 0, false};
        }
        const u8* kept_bytes = kept[&entry - table.data()].data.get();
        return {&entry, 0, size, std::memcmp(source, kept_bytes, size) == 0};
    }

    /// After a miss: copies `size` bytes of `source` into the ring at `ring` (its offset
    /// `offset`, allocated at `position`) and points the lookup's entry at the copy.
    void Store(const Lookup& lookup, VAddr address, const u8* source, u64 size, u8* ring,
               u64 position, u64 offset) {
        Entry& entry = *lookup.entry;
        if (mode == Mode::Hash) {
            std::memcpy(ring, source, size);
            entry = {address, lookup.hash, position, offset, size};
            return;
        }
        Kept& slot = kept[&entry - table.data()];
        const u64 capacity = std::max<u64>(256, std::bit_ceil(size));
        if (slot.capacity != capacity) {
            if (used - slot.capacity + capacity > budget) {
                std::memcpy(ring, source, size);
                entry = {}; // matches no lookup (addresses are nonzero)
                ++over_budget;
                return;
            }
            used = used - slot.capacity + capacity;
            slot.data.reset(new u8[capacity]);
            slot.capacity = capacity;
        }
        std::memcpy(slot.data.get(), source, size);
        std::memcpy(ring, slot.data.get(), size);
        entry = {address, 0, position, offset, size};
    }

    /// The bytes an entry's copy holds (Compare mode; tests and diagnosis).
    [[nodiscard]] const u8* KeptBytes(const Entry& entry) const noexcept {
        return kept[&entry - table.data()].data.get();
    }
    /// Bytes the slots hold, and the copies refused for the budget (Compare mode).
    [[nodiscard]] u64 KeptTotal() const noexcept {
        return used;
    }
    [[nodiscard]] u64 OverBudget() const noexcept {
        return over_budget;
    }

    bool epochs = false; ///< the ring keeps epochs

private:
    struct Kept {
        std::unique_ptr<u8[]> data;
        u64 capacity = 0;
    };
    std::array<Entry, Slots> table{};
    std::array<Kept, Slots> kept{};
    u64 budget = 0, used = 0, over_budget = 0;
    Mode mode = Mode::Hash;
};

} // namespace Vulkan
