#pragma once

#include "Effects/FrameGeneration/FrameGenerationModule.hpp"

#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
#include <vulkan/vulkan_core.h>

#include <sl.h>
#include <sl_helpers_vk.h>

namespace Luma {
namespace Effects {
namespace FG {
// NVIDIA Streamline, one for the process, whatever the API
namespace Streamline {
struct Api
{
   PFun_slInit* init = nullptr;
   PFun_slShutdown* shutdown = nullptr;
   PFun_slSetD3DDevice* set_device = nullptr;
   PFun_slSetVulkanInfo* set_vulkan_info = nullptr;
   PFun_slIsFeatureSupported* is_supported = nullptr;
   PFun_slGetFeatureRequirements* get_requirements = nullptr;
   PFun_slUpgradeInterface* upgrade = nullptr;
   PFun_slGetFeatureFunction* get_feature_function = nullptr;
   PFun_slGetNewFrameToken* get_frame_token = nullptr;
   PFun_slSetConstants* set_constants = nullptr;
   PFun_slSetTagForFrame* set_tags = nullptr;
};

// Loads it with DLSS-G and Reflex, once: the first call decides for the process. It stays initialized: slInit after slShutdown crashes when
// the device is set (and hangs when tried again), and slShutdown also shuts NGX down under Luma's DLSS SR. Leaving DLSS-G only turns it and
// Reflex off.
bool Initialize(sl::RenderAPI api);
// Only on Vulkan, before the device it runs on is destroyed, which none of its objects may outlive, and only by its last user: it
// shuts NGX down too. It doesn't start again in the process.
void Shutdown();
// After Initialize: whether DLSS-G and what it needs run on the adapter, or the first one's reason not to
sl::Result GetAdapterSupport(const sl::AdapterInfo& adapter);
// Streamline's modules bypass Luma's hooks. After each step that loads some.
void IgnoreModules();

const Api& GetApi();
HMODULE GetInterposer();

template <typename T>
T* GetFeatureFunction(sl::Feature feature, const char* name)
{
   void* function = nullptr;
   return GetApi().get_feature_function(feature, name, function) == sl::Result::eOk ? reinterpret_cast<T*>(function) : nullptr;
}

sl::Constants BuildConstants(const FrameConstants& frame, bool reset);
} // namespace Streamline
} // namespace FG
} // namespace Effects
} // namespace Luma
#endif
