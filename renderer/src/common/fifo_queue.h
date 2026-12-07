// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <type_traits>
#include <utility>
#include <vector>

namespace Common {

/// PERF-SGT-372: a first-in first-out queue held in one vector used as a ring. It allocates only
/// when it holds more than ever before. MSVC's std::deque allocates a block for each element
/// larger than 8 bytes, and frees it when the element leaves: under Wine a long session made
/// each of these allocations a walk through the fragmented heap.
/// The elements are default-constructible and move-assignable; one that leaves is replaced by a
/// default one, so what it owns goes at once.
template <typename T>
class FifoQueue {
    static_assert(std::is_default_constructible_v<T> && std::is_move_assignable_v<T>);

public:
    bool empty() const noexcept {
        return count == 0;
    }
    std::size_t size() const noexcept {
        return count;
    }
    /// How many it holds without allocating.
    std::size_t capacity() const noexcept {
        return slots.size();
    }

    T& front() noexcept {
        return slots[head];
    }
    const T& front() const noexcept {
        return slots[head];
    }
    T& back() noexcept {
        return slots[Slot(count - 1)];
    }
    const T& back() const noexcept {
        return slots[Slot(count - 1)];
    }

    void push_back(T value) {
        if (count == slots.size()) {
            Grow();
        }
        slots[Slot(count)] = std::move(value);
        ++count;
    }
    template <typename... Args>
    T& emplace_back(Args&&... args) {
        push_back(T{std::forward<Args>(args)...});
        return back();
    }

    void pop_front() {
        slots[head] = T{};
        head = Slot(1);
        --count;
    }

    /// Empty, keeping the storage.
    void clear() {
        if constexpr (!std::is_trivially_destructible_v<T>) {
            for (std::size_t i = 0; i < count; ++i) {
                slots[Slot(i)] = T{};
            }
        }
        head = 0;
        count = 0;
    }

private:
    /// The slot of the element `offset` places after the front (capacity is a power of two).
    std::size_t Slot(std::size_t offset) const noexcept {
        return (head + offset) & (slots.size() - 1);
    }

    void Grow() {
        std::vector<T> bigger(std::max<std::size_t>(16, slots.size() * 2));
        for (std::size_t i = 0; i < count; ++i) {
            bigger[i] = std::move(slots[Slot(i)]);
        }
        slots.swap(bigger);
        head = 0;
    }

    std::vector<T> slots;
    std::size_t head = 0;
    std::size_t count = 0;
};

} // namespace Common
