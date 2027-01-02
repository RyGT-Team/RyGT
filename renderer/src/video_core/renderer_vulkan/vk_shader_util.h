// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

/**
 * @brief Creates a vulkan shader module from SPIR-V bytecode.
 * @param code The SPIR-V bytecode data.
 * @param device The vulkan device handle
 */
vk::ShaderModule CompileSPV(std::span<const u32> code, vk::Device device, bool keep_code = false);
inline thread_local u64 g_diag_program = 0; ///< DIAG-GT7-939: the game's program the next CompileSPV is for

std::vector<u32> ModuleCode(vk::Device device, vk::ShaderModule module);
/// shadgt7 form: looks the module up on every device (handles are unique per device).
std::vector<u32> ModuleCode(vk::ShaderModule module);
void ForgetModuleCode(vk::Device device, vk::ShaderModule module);
/// FIX-SGT-192: a module's SPIR-V hash (never 0; 0 when the module is not known). CompileSPV
/// records it; a module made another way is recorded with RememberModuleHash.
void RememberModuleHash(vk::ShaderModule module, std::span<const u32> code);
u64 ModuleHash(vk::ShaderModule module);
/// PERF-SGT-611: whether its words were written out smaller (SmallSpirv::IsSmall).
bool ModuleIsSmall(vk::ShaderModule module);
float InterfaceWhiteNits(); // FIX-GT7-302: matches the guest interface shader patch.
void ClearModuleCode(vk::Device device);

/// FIX-SGT-609: a module nothing else needs goes, with what is kept of it here; on AMD once no library is left that was made of it.
void DestroyModule(vk::Device device, vk::ShaderModule module);
/// Keeps the modules a library is made of for as long as it lives.
class ModuleHold {
public:
    ModuleHold(vk::Device device, std::vector<vk::ShaderModule> modules);
    ~ModuleHold();
    ModuleHold(const ModuleHold&) = delete;
    ModuleHold& operator=(const ModuleHold&) = delete;

private:
    vk::Device device;
    std::vector<vk::ShaderModule> modules;
};

} // namespace Vulkan
