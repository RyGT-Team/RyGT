// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// FEAT-GT7-1196, see ryty_vr_direct3d.h.

#ifdef RYGT_OPENXR

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "ryty_gpu/ryty_vr_direct3d.h"

#include <d3d11_4.h>
#include <dxgi1_4.h>
#include <vulkan/vulkan_win32.h>

namespace Vulkan::RytyVr {

using Microsoft::WRL::ComPtr;

namespace {
// The kind of handle a texture made with D3D11_RESOURCE_MISC_SHARED has. It belongs to the texture and is not closed.
constexpr auto kHandle = vk::ExternalMemoryHandleTypeFlagBits::eD3D11TextureKmt;
constexpr auto kUsage = vk::ImageUsageFlagBits::eTransferDst;

vk::Format VulkanFormat(bool swapped) {
    return swapped ? vk::Format::eB8G8R8A8Srgb : vk::Format::eR8G8B8A8Srgb;
}
} // namespace

bool Direct3D::Wanted() {
    static const bool wanted = [] {
        const char* const env = std::getenv("SHADGT_VR_DIRECT3D");
        return env && env[0] == '1';
    }();
    return wanted;
}

const char* Direct3D::Start(vk::PhysicalDevice physical_, vk::Device vulkan_, const LUID& card, D3D_FEATURE_LEVEL least) {
    physical = physical_;
    vulkan = vulkan_;
    vk::PhysicalDeviceIDProperties id;
    vk::PhysicalDeviceProperties2 about{.pNext = &id};
    physical.getProperties2(&about);
    static_assert(sizeof(card) == VK_LUID_SIZE);
    if (!id.deviceLUIDValid || std::memcmp(id.deviceLUID.data(), &card, sizeof(card)) != 0) return "the headset is on another graphics card";
    for (const bool swapped : {false, true}) {
        const vk::PhysicalDeviceExternalImageFormatInfo external{.handleType = kHandle};
        const vk::PhysicalDeviceImageFormatInfo2 info{.pNext = &external,
                                                      .format = VulkanFormat(swapped),
                                                      .type = vk::ImageType::e2D,
                                                      .tiling = vk::ImageTiling::eOptimal,
                                                      .usage = kUsage};
        vk::ExternalImageFormatProperties shares;
        vk::ImageFormatProperties2 can{.pNext = &shares};
        if (physical.getImageFormatProperties2(&info, &can) != vk::Result::eSuccess ||
            !(shares.externalMemoryProperties.externalMemoryFeatures & vk::ExternalMemoryFeatureFlagBits::eImportable)) {
            return "the driver cannot share pictures";
        }
    }
    memories = physical.getMemoryProperties();
    handle_properties = vulkan.getProcAddr("vkGetMemoryWin32HandlePropertiesKHR");
    if (!handle_properties) return "the driver cannot share memory";

    const HMODULE dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const HMODULE d3d11 = LoadLibraryExW(L"d3d11.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto make_factory = dxgi ? reinterpret_cast<decltype(&CreateDXGIFactory1)>(GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
    const auto make_device = d3d11 ? reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(d3d11, "D3D11CreateDevice")) : nullptr;
    if (!make_factory || !make_device) return "Direct3D 11 is missing";
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(make_factory(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumAdapterByLuid(card, IID_PPV_ARGS(&adapter)))) {
        return "Direct3D does not know the graphics card";
    }
    const D3D_FEATURE_LEVEL levels[]{D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL level{};
    if (FAILED(make_device(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, UINT(std::size(levels)),
                           D3D11_SDK_VERSION, &device, &level, &context)) || level < least) {
        return "no Direct3D 11 device";
    }
    // A layer may use the context from a thread of its own.
    if (ComPtr<ID3D11Multithread> threads; SUCCEEDED(context.As(&threads))) threads->SetMultithreadProtected(TRUE);
    // The copies are short and wanted at once, while the game's drawing fills the card.
    if (ComPtr<IDXGIDevice> priority; SUCCEEDED(device.As(&priority))) (void)priority->SetGPUThreadPriority(7);
    // One of each kind, so that whatever does not work shows before the session is made.
    for (const bool swapped : {false, true}) {
        Shared trial;
        const bool made = Make(trial, 64, 64, 1, swapped);
        Free(trial);
        if (!made) return "a shared picture could not be made";
    }
    return nullptr;
}

bool Direct3D::Make(Shared& shared, u32 width, u32 height, u32 layers, bool swapped) {
    Free(shared);
    for (Shared::Set& set : shared.sets) {
        if (!Make(set, width, height, layers, swapped)) {
            Free(shared);
            return false;
        }
    }
    return true;
}

bool Direct3D::Make(Shared::Set& set, u32 width, u32 height, u32 layers, bool swapped) {
    const D3D11_QUERY_DESC event{.Query = D3D11_QUERY_EVENT};
    if (FAILED(device->CreateQuery(&event, &set.done))) return false;
    for (u32 layer = 0; layer < layers; ++layer) {
        Shared::Part& part = set.parts.emplace_back();
        const D3D11_TEXTURE2D_DESC desc{.Width = width,
                                        .Height = height,
                                        .MipLevels = 1,
                                        .ArraySize = 1,
                                        .Format = Format(swapped),
                                        .SampleDesc = {1, 0},
                                        .Usage = D3D11_USAGE_DEFAULT,
                                        .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
                                        .MiscFlags = D3D11_RESOURCE_MISC_SHARED};
        ComPtr<IDXGIResource> resource;
        HANDLE handle = nullptr;
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &part.texture)) || FAILED(part.texture.As(&resource)) ||
            FAILED(resource->GetSharedHandle(&handle)) || !handle) {
            return false;
        }
        if (!Import(handle, kHandle, width, height, 1, swapped, part.image, part.memory)) return false;
    }
    return true;
}

bool Direct3D::Import(HANDLE handle, vk::ExternalMemoryHandleTypeFlagBits kind, u32 width, u32 height, u32 layers, bool swapped, vk::Image& image,
                      vk::DeviceMemory& memory) {
    const vk::ExternalMemoryImageCreateInfo external{.handleTypes = kind};
    const vk::ImageCreateInfo info{.pNext = &external,
                                   .imageType = vk::ImageType::e2D,
                                   .format = VulkanFormat(swapped),
                                   .extent = {width, height, 1},
                                   .mipLevels = 1,
                                   .arrayLayers = layers,
                                   .samples = vk::SampleCountFlagBits::e1,
                                   .tiling = vk::ImageTiling::eOptimal,
                                   .usage = kUsage};
    if (vulkan.createImage(&info, nullptr, &image) != vk::Result::eSuccess) {
        image = nullptr;
        return false;
    }
    VkMemoryWin32HandlePropertiesKHR fits{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
    const vk::MemoryRequirements needs = vulkan.getImageMemoryRequirements(image);
    u32 type = VK_MAX_MEMORY_TYPES;
    if (reinterpret_cast<PFN_vkGetMemoryWin32HandlePropertiesKHR>(handle_properties)(
            vulkan, VkExternalMemoryHandleTypeFlagBits(kind), handle, &fits) == VK_SUCCESS) {
        for (u32 i = 0; i < memories.memoryTypeCount && type == VK_MAX_MEMORY_TYPES; ++i) {
            if ((fits.memoryTypeBits & needs.memoryTypeBits & (1u << i)) && (memories.memoryTypes[i].propertyFlags & vk::MemoryPropertyFlagBits::eDeviceLocal)) type = i;
        }
    }
    const VkImportMemoryWin32HandleInfoKHR import{.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
                                                  .handleType = VkExternalMemoryHandleTypeFlagBits(kind),
                                                  .handle = handle};
    const vk::MemoryDedicatedAllocateInfo dedicated{.pNext = &import, .image = image};
    const vk::MemoryAllocateInfo allocation{.pNext = &dedicated, .allocationSize = needs.size, .memoryTypeIndex = type};
    if (type == VK_MAX_MEMORY_TYPES || vulkan.allocateMemory(&allocation, nullptr, &memory) != vk::Result::eSuccess) {
        memory = nullptr;
        return false;
    }
    if (vulkan.bindImageMemory(image, memory, 0) != vk::Result::eSuccess) return false;
    return true;
}

const char* Direct3D::Open(Straight& straight, std::span<ID3D11Texture2D* const> textures, u32 width, u32 height, u32 layers, bool swapped) {
    Close(straight);
    static const bool on = [] {
        const char* const env = std::getenv("SHADGT_VR_DIRECT3D_WRITE");
        return env && env[0] == '1';
    }();
    if (!on) return "SHADGT_VR_DIRECT3D_WRITE is off";
    constexpr auto kKind = vk::ExternalMemoryHandleTypeFlagBits::eD3D11Texture;
    const vk::PhysicalDeviceExternalImageFormatInfo external{.handleType = kKind};
    const vk::PhysicalDeviceImageFormatInfo2 info{.pNext = &external,
                                                  .format = VulkanFormat(swapped),
                                                  .type = vk::ImageType::e2D,
                                                  .tiling = vk::ImageTiling::eOptimal,
                                                  .usage = kUsage};
    vk::ExternalImageFormatProperties shares;
    vk::ImageFormatProperties2 can{.pNext = &shares};
    if (physical.getImageFormatProperties2(&info, &can) != vk::Result::eSuccess || can.imageFormatProperties.maxArrayLayers < layers ||
        !(shares.externalMemoryProperties.externalMemoryFeatures & vk::ExternalMemoryFeatureFlagBits::eImportable)) {
        return "the driver cannot open them";
    }
    const D3D11_QUERY_DESC event{.Query = D3D11_QUERY_EVENT};
    if (FAILED(device->CreateQuery(&event, &straight.ready))) return "no query";
    for (ID3D11Texture2D* const texture : textures) {
        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);
        ComPtr<IDXGIResource1> resource;
        HANDLE handle = nullptr;
        const char* wrong = nullptr;
        if (desc.Width != width || desc.Height != height || desc.ArraySize != layers || desc.MipLevels != 1 || desc.SampleDesc.Count != 1) {
            wrong = "they are parts of larger ones";
        } else if (!(desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE) || FAILED(texture->QueryInterface(IID_PPV_ARGS(&resource))) ||
                   FAILED(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle))) {
            wrong = "they are not shared";
        } else {
            Straight::Image& one = straight.images.emplace_back();
            if (!Import(handle, kKind, width, height, layers, swapped, one.image, one.memory)) wrong = "opening one failed";
            CloseHandle(handle); // (Vulkan keeps what it stands for)
        }
        if (wrong) {
            Close(straight);
            return wrong;
        }
    }
    return nullptr;
}

void Direct3D::Close(Straight& straight) {
    for (Straight::Image& one : straight.images) {
        if (one.image) vulkan.destroyImage(one.image);
        if (one.memory) vulkan.freeMemory(one.memory);
    }
    straight = {};
}

void Direct3D::Mark(Straight& straight) {
    if (straight.marked) return;
    context->End(straight.ready.Get());
    context->Flush();
    straight.marked = straight.busy = true;
}

bool Direct3D::WaitReady(Straight& straight) {
    if (straight.free) return true;
    Mark(straight);
    return straight.free = Wait(straight.ready.Get(), straight.busy);
}

void Direct3D::Free(Shared& shared) {
    for (Shared::Set& set : shared.sets) {
        for (Shared::Part& part : set.parts) {
            if (part.image) vulkan.destroyImage(part.image);
            if (part.memory) vulkan.freeMemory(part.memory);
        }
    }
    shared = {};
}

bool Direct3D::Wait(Shared::Set& set) {
    return Wait(set.done.Get(), set.busy);
}

bool Direct3D::Wait(ID3D11Query* done, bool& busy) {
    if (!busy) return true;
    const auto from = std::chrono::steady_clock::now();
    for (u32 turn = 0;; ++turn) {
        const HRESULT result = context->GetData(done, nullptr, 0, 0);
        if (result == S_OK) break;
        if (FAILED(result) || std::chrono::steady_clock::now() - from > std::chrono::seconds(5)) return false;
        if (turn > 50) std::this_thread::sleep_for(std::chrono::microseconds(100));
        else std::this_thread::yield();
    }
    busy = false;
    return true;
}

bool Direct3D::Run(std::span<const Copy> copies) {
    for (const Copy& copy : copies) {
        Shared::Set& set = copy.from->Now();
        for (u32 layer = 0; layer < set.parts.size(); ++layer) {
            context->CopySubresourceRegion(copy.to, layer, 0, 0, 0, set.parts[layer].texture.Get(), 0, nullptr); // (one mip level: the layer is the subresource)
        }
        context->End(set.done.Get());
        set.busy = true;
        copy.from->at ^= 1;
    }
    context->Flush();
    return SUCCEEDED(device->GetDeviceRemovedReason());
}

} // namespace Vulkan::RytyVr

#endif
