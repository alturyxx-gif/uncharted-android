// SPDX-License-Identifier: GPL-2.0-or-later
// The stream dedupe (vk_stream_dedupe.h) against a model of the constant ring: every binding it
// hands out must hold the guest bytes of that moment and lie in the ring's current epoch, in both
// modes. Synthetic data only.
//
//   c++ -std=c++20 -O2 -UNDEBUG -Wall -Wextra -Werror -I gpu/shadps4
//       tests/test_stream_dedupe.cpp -o /tmp/stream-dedupe-test -lxxhash
//   /tmp/stream-dedupe-test

#include <cassert>
#include <cstdio>
#include <deque>
#include <optional>
#include <random>
#include <vector>

#include "video_core/renderer_vulkan/vk_stream_dedupe.h"

using Vulkan::StreamDedupe;

namespace {

// ConstantRing's allocation, epochs and retirement (vk_constant_ring.h) without the Vulkan
// buffer: a GPU that finishes packets when the test says so. Each ring byte remembers the
// position that last wrote it, so a binding into overwritten bytes is caught even when the
// bytes happen to be equal.
struct ModelRing {
    explicit ModelRing(u64 capacity_, u64 epoch_bytes_)
        : capacity{capacity_}, epoch_bytes{epoch_bytes_}, data(capacity_), writer(capacity_) {}

    std::optional<u64> Allocate(u64 size, u64 alignment) {
        u64 at = (position + alignment - 1) & ~(alignment - 1);
        if (at % capacity + size > capacity) {
            at += capacity - at % capacity;
        }
        if (at + size > capacity && at + size - capacity > Kept()) {
            return std::nullopt;
        }
        position = at + size;
        last_at = at;
        for (u64 i = 0; i < size; ++i) {
            writer[(at + i) % capacity] = at;
        }
        return at % capacity;
    }
    void EnableEpochs() {
        epochs = true;
        epoch_start = position;
    }
    void NextEpochIfFull() {
        if (epochs && position - epoch_start >= epoch_bytes) {
            live_epochs.push_back({epoch_start, position});
            epoch_start = position;
        }
    }
    /// The GPU completed every packet whose allocations end at or before `end`.
    void Retire(u64 end) {
        retired = std::max(retired, end);
    }
    u64 Kept() {
        while (!live_epochs.empty() && live_epochs.front().second <= retired) {
            live_epochs.pop_front();
        }
        u64 kept = std::min(retired, epoch_start);
        if (!live_epochs.empty()) {
            kept = std::min(kept, live_epochs.front().first);
        }
        return kept;
    }

    u64 capacity, epoch_bytes;
    std::vector<u8> data;
    std::vector<u64> writer;
    u64 position = 0, retired = 0, last_at = 0, epoch_start = 0;
    bool epochs = false;
    std::deque<std::pair<u64, u64>> live_epochs;
};

struct Binding {
    u64 offset;
    bool reused;
};

struct Harness {
    Harness(StreamDedupe::Mode mode, u64 capacity = 1u << 20, u64 epoch = 256u << 10,
            u64 budget = 32u << 20)
        : ring{capacity, epoch}, guest(64u << 10) {
        dedupe = std::make_unique<StreamDedupe>();
        dedupe->Init(mode, budget);
        ring.EnableEpochs();
        std::mt19937_64 rng{1};
        for (auto& b : guest) {
            b = u8(rng());
        }
    }

    /// CollectRingBindings' copy of one stream buffer; checks what it binds.
    std::optional<Binding> Copy(u64 guest_offset, u64 size) {
        const u8* source = guest.data() + guest_offset;
        const VAddr address = 0x10000000 + guest_offset;
        const auto lookup = dedupe->Find(address, source, size, ring.epoch_start);
        Binding binding{};
        if (lookup.reuse) {
            binding = {lookup.entry->offset, true};
            ++reuses;
        } else {
            const auto offset = ring.Allocate(size, 256);
            if (!offset) {
                return std::nullopt;
            }
            dedupe->Store(lookup, address, source, size, ring.data.data() + *offset,
                          ring.last_at, *offset);
            binding = {*offset, false};
            ++copies;
        }
        // The bound bytes are the guest's now, still held by the allocation that wrote them,
        // and that allocation belongs to the current epoch (the ring keeps it until the GPU
        // finishes every packet of the epoch, this one included).
        assert(std::memcmp(ring.data.data() + binding.offset, source, size) == 0);
        const u64 at = ring.writer[binding.offset];
        assert(at >= ring.epoch_start);
        for (u64 i = 0; i < size; ++i) {
            assert(ring.writer[binding.offset + i] == at);
        }
        if (dedupe->GetMode() == StreamDedupe::Mode::Compare && lookup.entry->address) {
            // The slot's bytes are those of the copy it points at (an entry refused for the
            // budget points nowhere).
            assert(lookup.entry->address == address && lookup.entry->offset == binding.offset);
            assert(std::memcmp(dedupe->KeptBytes(*lookup.entry), source, size) == 0);
        }
        return binding;
    }

    void EndPacket() {
        ring.NextEpochIfFull();
    }

    ModelRing ring;
    std::vector<u8> guest;
    std::unique_ptr<StreamDedupe> dedupe;
    u64 reuses = 0, copies = 0;
};

void Directed(StreamDedupe::Mode mode) {
    // Unchanged bytes are bound again; a change at the first, a middle or the last byte is not.
    for (u64 size : {1ull, 3ull, 16ull, 17ull, 240ull, 241ull, 255ull, 1024ull, 4097ull, 16384ull}) {
        for (u64 misalign : {0ull, 1ull, 3ull, 7ull}) {
            Harness h{mode};
            const u64 at = 4096 + misalign;
            const auto first = h.Copy(at, size);
            assert(first && !first->reused);
            const auto again = h.Copy(at, size);
            assert(again && again->reused && again->offset == first->offset);
            for (u64 byte : {u64{0}, size / 2, size - 1}) {
                h.guest[at + byte] ^= 0x5a;
                const auto changed = h.Copy(at, size);
                assert(changed && !changed->reused && changed->offset != first->offset);
                const auto same = h.Copy(at, size);
                assert(same && same->reused && same->offset == changed->offset);
                h.guest[at + byte] ^= 0x5a; // back to the first bytes: the slot holds the
                const auto back = h.Copy(at, size); // changed copy now, so a new copy
                assert(back && !back->reused);
            }
        }
    }
    {
        // Another size at the same address, and the same bytes at another address: copies.
        Harness h{mode};
        std::memcpy(h.guest.data() + 8192, h.guest.data() + 4096, 512);
        assert(!h.Copy(4096, 512)->reused);
        assert(!h.Copy(4096, 256)->reused);
        assert(!h.Copy(8192, 512)->reused);
        assert(h.Copy(8192, 512)->reused);
        assert(h.Copy(4096, 256)->reused);
    }
    {
        // A new epoch: the earlier epoch's copies are not bound again.
        Harness h{mode, 1u << 20, 4096};
        assert(!h.Copy(0, 2048)->reused);
        assert(h.Copy(0, 2048)->reused);
        assert(!h.Copy(8192, 4096)->reused);
        h.EndPacket(); // >= 4096 bytes allocated: next epoch
        assert(!h.Copy(0, 2048)->reused);
        assert(h.Copy(0, 2048)->reused);
    }
    if (mode == StreamDedupe::Mode::Compare) {
        // Past the budget a slot keeps no copy: copied every time, still correct.
        Harness h{mode, 1u << 20, 256u << 10, 1024};
        assert(!h.Copy(0, 512)->reused);
        assert(h.Copy(0, 512)->reused);
        assert(!h.Copy(4096, 768)->reused); // 512 + 768 > 1024
        assert(!h.Copy(4096, 768)->reused);
        assert(h.dedupe->OverBudget() == 2 && h.dedupe->KeptTotal() == 512);
        assert(h.Copy(0, 512)->reused);
        assert(!h.Copy(0, 200)->reused); // another slot, 256 more: 768 in all
        assert(h.Copy(0, 200)->reused);
        assert(h.dedupe->KeptTotal() == 768);
        assert(!h.Copy(4096, 300)->reused); // 512 more: over
        assert(h.dedupe->OverBudget() == 3);
    }
    {
        // Two addresses in one slot take turns: always copies, never a wrong binding.
        Harness h{mode};
        StreamDedupe& d = *h.dedupe;
        u64 other = 0;
        for (u64 o = 256; o < h.guest.size() - 64; o += 16) {
            if (&d.Slot(0x10000000 + o, 64) == &d.Slot(0x10000000, 64)) {
                other = o;
                break;
            }
        }
        assert(other != 0);
        for (int i = 0; i < 4; ++i) {
            assert(!h.Copy(0, 64)->reused);
            assert(!h.Copy(other, 64)->reused);
        }
    }
}

// Random draws over a small guest arena: guest writes between draws, sizes of the dedupe's size
// classes, a ring small enough to wrap many times, the GPU retiring packets a few behind.
void Random(StreamDedupe::Mode mode, u64 seed) {
    Harness h{mode, 1u << 20, 256u << 10};
    std::mt19937_64 rng{seed};
    std::deque<u64> in_flight;
    const u64 sizes[] = {4, 64, 192, 256, 512, 1024, 2048, 4096, 8192, 16384};
    for (int draw = 0; draw < 100000; ++draw) {
        // One draw of rng() per statement: the order is the same on every compiler.
        if (rng() % 16 == 0) {
            const u64 at = rng() % h.guest.size();
            h.guest[at] = u8(rng()); // the game writes a byte
        }
        if (rng() % 64 == 0) {
            const u64 at = rng() % (h.guest.size() - 1024);
            const int value = int(rng() & 1);
            const u64 length = rng() % 1024;
            std::memset(h.guest.data() + at, value, length); // runs of equal bytes
        }
        // Mostly one size per address, as a game's constant buffers; now and then another.
        u64 at = (rng() % 12) * 4096;
        if (rng() % 4 == 0) {
            at += 1 + rng() % 3;
        }
        u64 size = sizes[(at / 4096 + at % 4096) % std::size(sizes)];
        if (rng() % 8 == 0) {
            size = sizes[rng() % std::size(sizes)];
            size -= rng() % 3;
        }
        if (!h.Copy(at, size)) {
            // The ring is full: the GPU catches up (stage B would bind from guest memory).
            while (!in_flight.empty()) {
                h.ring.Retire(in_flight.front());
                in_flight.pop_front();
            }
            assert(h.Copy(at, size));
        }
        h.EndPacket();
        in_flight.push_back(h.ring.position);
        if (in_flight.size() > 8 + rng() % 8) {
            h.ring.Retire(in_flight.front());
            in_flight.pop_front();
        }
    }
    std::printf("  %s seed %llu: %llu copies, %llu reuses\n",
                mode == StreamDedupe::Mode::Hash ? "hash" : "compare",
                static_cast<unsigned long long>(seed), static_cast<unsigned long long>(h.copies),
                static_cast<unsigned long long>(h.reuses));
    assert(h.reuses > 0 && h.copies > 0);
}

} // namespace

int main() {
    for (const auto mode : {StreamDedupe::Mode::Compare, StreamDedupe::Mode::Hash}) {
        Directed(mode);
        for (u64 seed = 1; seed <= 4; ++seed) {
            Random(mode, seed);
        }
    }
    std::printf("stream dedupe: ok\n");
    return 0;
}
