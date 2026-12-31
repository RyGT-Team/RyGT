// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>
#include "video_core/renderer_vulkan/async_mirror_buffer.h"

namespace Vulkan {
/// PERF-GT7-917: several AsyncMirrorBuffer side by side. One alone hands out about one buffer a command list; a course whose
/// meshes are all new was read over PCIe for 10 to 15 seconds then, at 8 to 13 pictures a second, and slow pictures begin few
/// lists. `wide` lets a call use every slot; without it all goes through the first one, as before. One thread calls it.
template <class Buffer, std::size_t Slots = 8>
class AsyncMirrorPool {
public:
    using Slot = AsyncMirrorBuffer<Buffer>;
    using Request = typename Slot::Request;
    using Observation = typename Slot::Observation;
    using Snapshot = typename Slot::Snapshot;
    /// Only the first slot may hold more than this: together they are bounded to 256 + 7 x 32 MB.
    static constexpr std::uint64_t MostBeside = 32ull << 20;
    static constexpr std::uint64_t StaleAfter = 30; ///< pictures an order may wait for the one who asked

    template <class Prepare, class Setup>
    AsyncMirrorPool(Prepare prepare, Setup setup) {
        for (auto& slot : slots) slot = std::make_unique<Slot>(prepare, setup);
    }
    /// Orders of an older mapping, and those nobody came for, make room: their buffers are freed on the workers.
    void BeginFrame(std::uint64_t frame, std::uint64_t generation) {
        now = frame;
        for (std::size_t i = 0; i < Slots; ++i) {
            auto& order = orders[i];
            if (order && (order->request.generation != generation || now > order->since + StaleAfter) && slots[i]->Drop()) order.reset();
        }
    }
    Snapshot TrySnapshot(Request& out) {
        return slots[0]->TrySnapshot(out);
    }
    /// An order that holds this range is under way or done.
    bool Ordered(std::uint64_t begin, std::uint64_t end) const {
        return std::ranges::any_of(orders, [&](const auto& o) { return o && o->request.begin <= begin && end <= o->request.end; });
    }
    /// A new range could be ordered now.
    bool Room() const {
        return std::ranges::any_of(orders, [](const auto& o) { return !o; });
    }
    /// The buffer for this range can be fetched (TryAcquire). If not, it is ordered as soon as there is room.
    bool Bring(Request next) {
        const auto i = Find(next, true);
        if (!i) return false;
        if (orders[*i] && orders[*i]->request == next && slots[*i]->IsReady()) return true;
        Order(*i, next, [] { return true; });
        return false;
    }
    std::unique_ptr<Buffer> TryAcquire(Request next, Observation* observation, bool wide) {
        Observation seen = Observation::None;
        std::unique_ptr<Buffer> result;
        if (const auto i = Find(next, wide)) {
            result = slots[*i]->TryAcquire(next, &seen);
            switch (seen) {
            case Observation::Queued: orders[*i] = Placed{next, now}; break;
            case Observation::Ready:
            case Observation::Reused:
            case Observation::DiscardSize:
            case Observation::DiscardGeneration: orders[*i].reset(); break;
            default: break;
            }
        }
        if (observation) *observation = seen;
        return result;
    }
    template <class Start>
    bool TryPrepare(Request next, Start&& start, bool wide) {
        const auto i = Find(next, wide);
        if (!i) return false;
        if (wide || *i != 0) return Order(*i, next, start);
        if (!slots[0]->TryPrepare(next, start)) return false; // as with one alone: never in place of what is ready
        orders[0] = Placed{next, now};
        return true;
    }

private:
    struct Placed {
        Request request;
        std::uint64_t since;
        std::uint32_t tries = 1;
    };
    template <class Start>
    bool Order(std::size_t i, const Request& next, Start&& start) {
        auto& order = orders[i];
        if (order && order->request == next) {
            // Its preparation gave nothing (memory that cannot be imported ahead): a few times more, then others have their turn.
            if (order->tries >= 4) {
                if (!slots[i]->IsIdle()) return false;
                if (refused.size() > 4096) refused.clear();
                refused[next.begin] = now + 4 * StaleAfter;
                order.reset();
                return false;
            }
            if (!slots[i]->TryPrepare(next, start)) return false;
            ++order->tries; // (not younger by it)
            return true;
        }
        if (order && !slots[i]->Drop()) return false; // the range as it was before it grew
        order.reset();
        if (!slots[i]->TryPrepare(next, start)) return false;
        order = Placed{next, now};
        return true;
    }
    std::optional<std::size_t> Find(const Request& next, bool wide) const {
        for (std::size_t i = 0; i < Slots; ++i) {
            if (orders[i] && orders[i]->request == next) return i;
        }
        if (!wide) return 0;
        if (const auto it = refused.find(next.begin); it != refused.end() && now < it->second) return std::nullopt;
        const bool large = next.end - next.begin > MostBeside;
        for (std::size_t i = 0; i < (large ? 1 : Slots); ++i) { // grown, or cut otherwise: in place of the one it was
            if (orders[i] && orders[i]->request.begin < next.end && next.begin < orders[i]->request.end) return i;
        }
        for (std::size_t i = large ? Slots : 1; i < Slots; ++i) {
            if (!orders[i]) return i;
        }
        return orders[0] ? std::nullopt : std::optional<std::size_t>{0};
    }
    std::unordered_map<std::uint64_t, std::uint64_t> refused; ///< by where a range begins: no order before this picture
    std::array<std::unique_ptr<Slot>, Slots> slots;
    std::array<std::optional<Placed>, Slots> orders{};
    std::uint64_t now = 0;
};
} // namespace Vulkan
