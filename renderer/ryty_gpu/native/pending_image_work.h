// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <mutex>
#include <vector>

namespace Native {

class PendingImageWork {
public:
    void Publish(bool any) {
        pending.store(any, std::memory_order_release); // PERF-SGT-223: read before the mutex is taken
    }

    template <class T>
    bool Any(std::mutex& mutex, const std::vector<T>& queue) const {
        if (!pending.load(std::memory_order_acquire)) {
            return false;
        }
        std::scoped_lock lock{mutex};
        return !queue.empty();
    }

private:
    std::atomic<bool> pending{false};
};

} // namespace Native
