// SPDX-FileCopyrightText: Copyright 2026 shadGT Contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <new>
#include <type_traits>

namespace Common {

/// PERF-SGT-577: a list of plain values with room for N, its count in front of them. The lists of every draw
/// (DrawBindings) were boost's static_vector, whose count lies behind the room for all: a cache line more for
/// each list, read and written again for every value put in. Room() makes place for values without emptying it.
template <typename T, std::size_t N>
    requires(std::is_trivially_copyable_v<T> && std::is_trivially_destructible_v<T>)
class PlainList {
public:
    using value_type = T;
    using size_type = std::size_t;
    using iterator = T*;
    using const_iterator = const T*;

    PlainList() noexcept {}
    PlainList(const PlainList& other) noexcept {
        *this = other;
    }
    PlainList& operator=(const PlainList& other) noexcept {
        if (this != &other) {
            count = other.count;
            std::uninitialized_copy_n(other.data(), other.count, data());
        }
        return *this;
    }

    T* data() noexcept {
        return std::launder(reinterpret_cast<T*>(room));
    }
    const T* data() const noexcept {
        return std::launder(reinterpret_cast<const T*>(room));
    }
    std::size_t size() const noexcept {
        return count;
    }
    static constexpr std::size_t capacity() noexcept {
        return N;
    }
    bool empty() const noexcept {
        return count == 0;
    }
    T* begin() noexcept {
        return data();
    }
    T* end() noexcept {
        return data() + count;
    }
    const T* begin() const noexcept {
        return data();
    }
    const T* end() const noexcept {
        return data() + count;
    }
    T& operator[](std::size_t at) noexcept {
        return data()[at];
    }
    const T& operator[](std::size_t at) const noexcept {
        return data()[at];
    }
    T& back() noexcept {
        return data()[count - 1];
    }
    const T& back() const noexcept {
        return data()[count - 1];
    }

    void clear() noexcept {
        count = 0;
    }
    void pop_back() noexcept {
        --count;
    }
    T& emplace_back() {
        return *::new (static_cast<void*>(Room(1))) T{};
    }
    void push_back(const T& value) {
        const T copy = value; // (it may be one of this list's)
        ::new (static_cast<void*>(Room(1))) T(copy);
    }
    /// Place for `more` values behind the last, which the caller fills: they have no value yet.
    T* Room(std::size_t more) {
        if (more > N - count) [[unlikely]] {
            throw std::bad_alloc{};
        }
        T* const first = data() + count;
        count += static_cast<std::uint32_t>(more);
        return first;
    }
    void resize(std::size_t size) {
        if (size > count) {
            const std::size_t more = size - count;
            std::uninitialized_value_construct_n(Room(more), more);
        } else {
            count = static_cast<std::uint32_t>(size);
        }
    }
    void assign(std::size_t size, const T& value) {
        const T copy = value;
        count = 0;
        std::uninitialized_fill_n(Room(size), size, copy);
    }
    template <std::forward_iterator It>
    void assign(It first, It last) {
        count = 0;
        const auto size = static_cast<std::size_t>(std::distance(first, last));
        std::uninitialized_copy(first, last, Room(size));
    }

private:
    std::uint32_t count = 0;
    alignas(T) std::byte room[N * sizeof(T)];
};

} // namespace Common