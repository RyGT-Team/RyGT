// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>

namespace Common {

/// PERF-SGT-516: the memory of one object, seen at several addresses. Each further view is the same memory but for one
/// window, which is the view's own. A thread that calls the object's functions through its view shares all of the object
/// with the others and has the members in the window for itself, at the same offsets: no function has to know.
///
/// What must hold for an object used so: nobody waits on an atomic of it by address (std::atomic::wait) unless the
/// atomic lies in the window; no address of the object that a view hands out is kept beyond the view's own use.
/// Windows only; elsewhere there are no views.
class ObjectViews {
public:
    /// What the window's borders are rounded to.
    static constexpr std::size_t Page = 64 * 1024;

    /// Zeroed memory for the object. Null: not possible.
    static void* Make(std::size_t size) noexcept;
    /// The same memory once more, but for the bytes [from, to), which are the view's own and zeroed. Both are multiples
    /// of Page with 0 < from < to < the object's size. Null: not possible.
    static void* View(void* object, std::size_t from, std::size_t to) noexcept;
    /// Gives the object's memory back with all its views. False: it is not from Make.
    static bool Free(void* object) noexcept;
};

} // namespace Common
