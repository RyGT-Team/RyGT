// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <tsl/robin_set.h>
#include "common/fast_hash.h"

namespace Native {
class ImageEntry;
}

namespace Vulkan {

class KeptTextureSet {
    using Key = const Native::ImageEntry*;
    tsl::robin_set<Key, Common::PointerHash> entries;

public:
    bool contains(Key image) const {
        return entries.contains(image);
    }

    void insert(Key image) {
        entries.insert(image);
    }

    std::size_t erase(Key image) {
        return entries.erase(image);
    }

    void clear() {
        entries.clear();
    }
};

} // namespace Vulkan
