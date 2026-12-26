#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

#include <Windows.h>

namespace Luma {
namespace Compatibility {
namespace ReShade {
// Without it, an injected ReShade's DllMain fails unless a "ReShade.ini" is in the game's folder
constexpr const wchar_t* LOADING_CHECK_VARIABLE = L"RESHADE_DISABLE_LOADING_CHECK";

enum class LoadState : uint8_t
{
   NotLoaded, // Not next to Luma, turned off, or declined (the reason is in DescribeLoadState)
   LoadedByLuma, // After Luma's loader notification, so its hooks go in after Luma's
   LoadedByAnotherModule, // Another module exports "ReShadeVersion" (ReShade as dxgi.dll, or injected by something else): not loaded twice
};

// Before saved settings are loaded.
void Register();
// From Loader::Attach, after Luma's loader notification is registered and the loaded dlls were seen, never from the notification
void Load();
// The presenting thread, on D3D after Hooks::VerifyOnPresent. Once: finds a ReShade loaded after Luma, logs whether its hooks sit above Luma's.
void CheckHookOrderAtFirstPresent();
// At a swapchain's creation, before ReShade wraps it: a ReShade loaded after Luma, found while none is known
// `before_addons`: ReShade hasn't loaded its add-ons yet
void FindReShadeLoadedAfterLuma(bool before_addons = false);
// The loader notification, before the module's DllMain: hooks ReShade's Vulkan layer
void OnModuleLoaded(std::wstring_view name, void* base);
// Vulkan. Before Luma's overlay draws: whether it does below ReShade, so on top of its effects (logged once each way)
void RecordWhereOverlayDrew(bool below);
// Before Luma's overlay draws: whether the present work ran at ReShade's present event (logged once each way)
void RecordWherePresentWorkRan(bool at_event);
// The ReShade next to Luma for a Vulkan instance to load as its layer, empty when there is none, it's turned off or another one is loaded
std::filesystem::path FindOwnLibrary();
// It can't be the instance's layer
void ReportNoLayer(std::string_view reason);
// ReShade's overlay is open: Luma's stays closed, one overlay at a time
bool IsOverlayOpen();

LoadState GetLoadState();
// For the Info tab and luma_status: whether ReShade is loaded and by whom, or why it isn't
std::string DescribeLoadState();
std::string DescribeBridge();
// Whether ReShade's own reads of the Mirror swapchain get the real one, and the output switches through its wrapper
std::string DescribeMirrorSwapchainView();
} // namespace ReShade
} // namespace Compatibility
} // namespace Luma
