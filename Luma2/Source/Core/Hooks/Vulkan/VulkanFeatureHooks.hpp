#pragma once

#include <string_view>
#include <vector>

#include "Hooks/HookFunctions.hpp"
#include "Hooks/HookManager.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
// The detours of the functions hooked on request, given to the game by the vk*ProcAddr ones
void SetFeatureFunctions(const Functions& functions);
// Null for a function that isn't hooked
PFN_vkVoidFunction LookupFeatureDetour(std::string_view name);
// The same detours on the loader's exports
std::vector<Hook> GetFeatureExportHooks();
// Tells once of each function that draws or submits in a way Luma doesn't follow yet
void ReportUnfollowed(std::string_view name);
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
