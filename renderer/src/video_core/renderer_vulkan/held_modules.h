// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>
#include <unordered_map>

namespace Vulkan {

/// FIX-SGT-609: which shader modules a pipeline library still needs. Vulkan lets a module go once the library is made, but AMD's driver
/// (26.11.2; amdvlk64.dll+0x1bbfa4) reads its words again when a link has to compile the library anew. With the module gone it crashed
/// there (RyGT #514, RX 5600 XT with 862 MB of RAM free; on a Radeon 610M a program that does only this crashes at its first link), and
/// where another shader has its memory by then the driver can take that one's. A module asked to go meanwhile goes with the last of them.
template <typename Module>
class HeldModules {
public:
    void Hold(Module module) {
        std::scoped_lock lock{mutex};
        ++held[module].libraries;
    }
    /// A library is gone. True: destroy the module now.
    [[nodiscard]] bool Release(Module module) {
        std::scoped_lock lock{mutex};
        const auto it = held.find(module);
        if (it == held.end() || --it->second.libraries != 0) return false;
        const bool wanted_gone = it->second.wanted_gone;
        held.erase(it);
        return wanted_gone;
    }
    /// Nothing else needs the module. True: destroy it now; else its last library's Release says so.
    [[nodiscard]] bool LetGo(Module module) {
        std::scoped_lock lock{mutex};
        const auto it = held.find(module);
        if (it == held.end()) return true;
        it->second.wanted_gone = true;
        return false;
    }

private:
    struct State {
        unsigned libraries = 0;
        bool wanted_gone = false;
    };
    std::mutex mutex;
    std::unordered_map<Module, State> held; // a handle here is not destroyed, so the driver gives it to no other shader
};

} // namespace Vulkan
