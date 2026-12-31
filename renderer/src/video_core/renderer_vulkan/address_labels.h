// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstdlib>
#include <string_view>

#include "common/types.h"
#include "video_core/renderer_vulkan/gpu_markers.h"

/// DIAG-SGT-586: what this thread is allocating, kept beside the driver's report of the GPU address it got
/// (VK_EXT_device_address_binding_report), so the address of a page fault can be named.
namespace Vulkan::AddressLabels {

/// SHADGT_ADDRESS_REPORTS=1: the address reports alone; the GPU markers always bring them along.
inline bool Wanted() {
    static const bool wanted = [] {
        const char* const env = std::getenv("SHADGT_ADDRESS_REPORTS");
        return (env && env[0] == '1') || GpuMarkers::Requested();
    }();
    return wanted;
}

struct Label {
    char name[28]{};
    u32 width{}, height{}, layers{}, mips{}, format{};
    u64 guest{};
};
inline thread_local Label t_label{};

/// Names what is allocated while it lives; without a name or a guest address, those of the scope around it stay.
class Scope {
public:
    explicit Scope(std::string_view name, u32 width = 0, u32 height = 0, u32 layers = 0, u32 mips = 0, u32 format = 0,
                   u64 guest = 0) {
        if (!Wanted()) return;
        before = t_label;
        Label now{.width = width, .height = height, .layers = layers, .mips = mips, .format = format,
                  .guest = guest ? guest : before.guest};
        if (name.empty()) name = before.name;
        std::copy_n(name.data(), std::min(name.size(), sizeof(now.name) - 1), now.name);
        t_label = now;
    }
    ~Scope() {
        if (Wanted()) t_label = before;
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    Label before;
};

} // namespace Vulkan::AddressLabels
