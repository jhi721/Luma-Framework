#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <Windows.h>
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>

// On Vulkan ReShade is a layer of the loader. With Luma above it (the hooks of the loader's exports, or an earlier layer), it gets the swapchain Luma
// made and the composed image: its effects are after the composition without an event. What Luma draws last has to go below it, for which its
// device gets a vkQueuePresentKHR of Luma's in place of the next layer's.
namespace Luma {
namespace Compatibility {
namespace ReShade {
namespace Vulkan {
enum class LayerOrder : uint8_t
{
   Unknown, // ReShade has no device (yet)
   LumaAbove,
   ReShadeAbove, // Luma is a layer too, and the loader has ReShade's first: its effects run on the game's image
};

// ReShade is a layer in this game, not hooks of DXGI
bool IsLayerGame();
// Whether Luma adds the ReShade next to it to the game's instances (LayerRequest)
bool AddsLayer();
// Hooks the entry points of its layer. Once per module, also from the loader notification (before its DllMain).
void HookModule(HMODULE module);
void OnModuleUnloaded(const void* base);

LayerOrder GetLayerOrder();
// Whether the device's presents pass Luma again below ReShade
bool RunsBelow(VkDevice device);

// An instance's create info with the ReShade next to Luma as its first layer, when it's wanted: the loader gets a manifest for it. Points into the
// given one and into itself, and sets environment variables while it lives: use it only during the create call.
class LayerRequest
{
public:
   // `next_gipa`: the loader's, null when Luma is a layer itself, whose loader has built the chain by then
   LayerRequest(const VkInstanceCreateInfo& game_info, PFN_vkGetInstanceProcAddr next_gipa);
   ~LayerRequest();
   LayerRequest(const LayerRequest&) = delete;
   LayerRequest& operator=(const LayerRequest&) = delete;

   // Null if there is nothing to add
   const VkInstanceCreateInfo* Get() const { return layers.empty() ? nullptr : &info; }

private:
   struct Variable
   {
      const wchar_t* name = nullptr;
      bool was_set = false;
      std::wstring value; // Before
   };

   void SetVariable(const wchar_t* name, std::wstring_view value);

   VkInstanceCreateInfo info = {};
   std::vector<const char*> layers;
   std::vector<Variable> variables;
};
} // namespace Vulkan
} // namespace ReShade
} // namespace Compatibility
} // namespace Luma
