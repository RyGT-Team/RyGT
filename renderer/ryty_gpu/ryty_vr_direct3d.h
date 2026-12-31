// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// FEAT-GT7-1196 (SHADGT_VR_DIRECT3D=1): the headset's session through Direct3D 11. The game is drawn with Vulkan as
// before; each finished picture goes through a texture both know. OpenXR layers that draw into the headset (overlays)
// can often do so in Direct3D programs only. Everything here is called from the headset's thread.

#include <array>
#include <span>
#include <vector>

#include <windows.h>

#include <d3d11.h>
#include <wrl/client.h>
#undef small // (rpcndr.h makes it char)

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan::RytyVr {

class Direct3D {
public:
    /// The way over for one kind of picture: two sets used in turn, so that Vulkan writes one while Direct3D may still
    /// read the other. A set has a texture for each layer.
    struct Shared {
        struct Part {
            Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
            vk::Image image;
            vk::DeviceMemory memory;
        };
        struct Set {
            std::vector<Part> parts;
            Microsoft::WRL::ComPtr<ID3D11Query> done;
            bool busy = false;
        };
        std::array<Set, 2> sets;
        u32 at = 0;
        Set& Now() { return sets[at]; }
    };

    /// PERF-GT7-1197: the headset's own images, open in Vulkan as well, so that it writes them itself. Direct3D's copy waited some 5 ms
    /// for its turn on the card behind the game's drawing, of 11 a refresh; Vulkan's copy queue needs 0.3.
    struct Straight {
        struct Image {
            vk::Image image;
            vk::DeviceMemory memory;
        };
        std::vector<Image> images; ///< none: the way through `Shared`
        Microsoft::WRL::ComPtr<ID3D11Query> ready;
        bool marked = false, busy = false; ///< for the image held now
        bool free = false;                  ///< and it was waited for: Vulkan may write it
    };

    static bool Wanted();
    /// The device on the graphics card `card`, which has to be the game's too. Null: all is well, else what is wrong.
    const char* Start(vk::PhysicalDevice physical, vk::Device vulkan, const LUID& card, D3D_FEATURE_LEVEL least);
    ID3D11Device* Device() const { return device.Get(); }
    static DXGI_FORMAT Format(bool swapped) { return swapped ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; }

    bool Make(Shared& shared, u32 width, u32 height, u32 layers, bool swapped);
    /// Neither Vulkan nor Direct3D may use it any more.
    void Free(Shared& shared);
    /// Waits until Direct3D has read the set, so that Vulkan may write it again. False: the device is gone.
    bool Wait(Shared::Set& set);
    bool WaitAll(Shared& shared) { return Wait(shared.sets[0]) && Wait(shared.sets[1]); }
    /// Null: all of them are open, else what is wrong, and none is.
    const char* Open(Straight& straight, std::span<ID3D11Texture2D* const> textures, u32 width, u32 height, u32 layers, bool swapped);
    void Close(Straight& straight);
    /// The headset's software gives an image at once and lets Direct3D wait on the card until it has read it (a keyed mutex). Marked right after
    /// it was given and waited for before Vulkan writes.
    void Mark(Straight& straight);
    bool WaitReady(Straight& straight);
    /// The image was given back.
    static void Given(Straight& straight) { straight.marked = straight.free = false; }
    struct Copy {
        Shared* from;
        ID3D11Texture2D* to;
    };
    /// Vulkan is done writing the sets of now (waited for); the other ones are next. False: the device is gone.
    bool Run(std::span<const Copy> copies);

private:
    bool Import(HANDLE handle, vk::ExternalMemoryHandleTypeFlagBits kind, u32 width, u32 height, u32 layers, bool swapped, vk::Image& image, vk::DeviceMemory& memory);
    bool Wait(ID3D11Query* done, bool& busy);
    bool Make(Shared::Set& set, u32 width, u32 height, u32 layers, bool swapped);

    vk::PhysicalDevice physical;
    vk::Device vulkan;
    vk::PhysicalDeviceMemoryProperties memories;
    PFN_vkVoidFunction handle_properties = nullptr;
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
};

} // namespace Vulkan::RytyVr
