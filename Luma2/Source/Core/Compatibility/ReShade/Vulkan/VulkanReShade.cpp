#include "Compatibility/ReShade/Vulkan/VulkanReShade.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <utility>

#include <vulkan/vk_layer.h>

#include "Compatibility/ReShade/ReShade.hpp"
#include "Game/GameRegistry.hpp"
#include "Handlers/Vulkan/VulkanHandlers.hpp"
#include "Hooks/HookManager.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Log/Log.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"
#include "Utils/Files.hpp"
#include "Utils/Strings.hpp"
#include "Utils/Vulkan/VulkanLayers.hpp"

namespace Luma {
namespace Compatibility {
namespace ReShade {
namespace Vulkan {
namespace {
// Not VK_LAYER_reshade, which a ReShade installed for all games has
constexpr const char* LAYER = "VK_LAYER_luma_reshade";

// The next layer's, or the driver's
struct BelowDevice
{
   PFN_vkGetDeviceProcAddr get_device_proc_addr = nullptr;
   PFN_vkQueuePresentKHR queue_present = nullptr;
   PFN_vkDestroyDevice destroy_device = nullptr;
};

PFN_vkCreateInstance original_create_instance = nullptr;
PFN_vkCreateDevice original_create_device = nullptr;

std::atomic<HMODULE> hooked_module = nullptr;
std::atomic<LayerOrder> layer_order = LayerOrder::Unknown;

std::shared_mutex below_mutex; // Never held during a call to the next layer
// By the loader's dispatch table, which a device shares with its queues
std::unordered_map<const void*, BelowDevice> below_devices;
thread_local PFN_vkGetDeviceProcAddr creating_next = nullptr; // Of the device this thread creates: ReShade asks before the call returns

BelowDevice FindBelow(const void* dispatchable_handle)
{
   std::shared_lock lock(below_mutex);
   const auto found = below_devices.find(Hooks::Vulkan::GetDispatchKey(dispatchable_handle));
   return found != below_devices.end() ? found->second : BelowDevice();
}

VkResult VKAPI_CALL PresentBelow(VkQueue queue, const VkPresentInfoKHR* info)
{
   const BelowDevice below = FindBelow(queue);
   if (!below.queue_present)
      return VK_ERROR_DEVICE_LOST;
   if (!info)
      return below.queue_present(queue, info);
   VkPresentInfoKHR modified = *info;
   Handlers::Vulkan::PresentBelowReShade present(queue, modified);
   return below.queue_present(queue, &modified);
}

// Last of what ReShade does with the device: another one can get its dispatch table's address, with no ReShade below it
void VKAPI_CALL DestroyBelow(VkDevice device, const VkAllocationCallbacks* allocator)
{
   PFN_vkDestroyDevice destroy = FindBelow(device).destroy_device;
   if (!destroy && creating_next) // ReShade couldn't use it
      destroy = reinterpret_cast<PFN_vkDestroyDevice>(creating_next(device, "vkDestroyDevice"));
   {
      std::scoped_lock lock(below_mutex);
      below_devices.erase(Hooks::Vulkan::GetDispatchKey(device));
   }
   if (destroy)
      destroy(device, allocator);
}

// What ReShade gets as the next layer's
PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddrBelow(VkDevice device, const char* name)
{
   const PFN_vkGetDeviceProcAddr next = creating_next ? creating_next : FindBelow(device).get_device_proc_addr;
   const PFN_vkVoidFunction function = next && name ? next(device, name) : nullptr;
   if (function && std::strcmp(name, "vkQueuePresentKHR") == 0)
      return reinterpret_cast<PFN_vkVoidFunction>(&PresentBelow);
   return function && std::strcmp(name, "vkDestroyDevice") == 0 ? reinterpret_cast<PFN_vkVoidFunction>(&DestroyBelow) : function;
}

// Before ReShade loads its add-ons, and without the loader lock
VkResult VKAPI_CALL DetourCreateInstance(const VkInstanceCreateInfo* info, const VkAllocationCallbacks* allocator, VkInstance* instance)
{
   // The loader frees its layers with the instance. The next one finds the same module then, with Luma's hooks and Luma as its add-on.
   HMODULE pinned = nullptr;
   GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
      reinterpret_cast<LPCWSTR>(hooked_module.load(std::memory_order_acquire)), &pinned);
   FindReShadeLoadedAfterLuma(true);
   return original_create_instance(info, allocator, instance);
}

VkLayerDeviceCreateInfo* FindLink(const VkDeviceCreateInfo* create_info)
{
   for (auto* link = static_cast<const VkLayerDeviceCreateInfo*>(create_info ? create_info->pNext : nullptr); link; link = static_cast<const VkLayerDeviceCreateInfo*>(link->pNext))
   {
      if (link->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && link->function == VK_LAYER_LINK_INFO)
         return const_cast<VkLayerDeviceCreateInfo*>(link);
   }
   return nullptr;
}

VkResult VKAPI_CALL DetourCreateDevice(VkPhysicalDevice physical_device, const VkDeviceCreateInfo* info, const VkAllocationCallbacks* allocator, VkDevice* device)
{
   VkLayerDeviceCreateInfo* const link = FindLink(info);
   if (!link || !link->u.pLayerInfo)
      return original_create_device(physical_device, info, allocator, device);
   // Luma creates the game's device in a scope of its own: a layer above Luma's is called before it
   const LayerOrder order = Hooks::Scope::IsActive() ? LayerOrder::LumaAbove : LayerOrder::ReShadeAbove;
   if (layer_order.exchange(order, std::memory_order_relaxed) != order)
      Log::Info("ReShade: its Vulkan layer is {}", order == LayerOrder::LumaAbove ? "below Luma" : "above Luma's: the loader has it first");
   if (order != LayerOrder::LumaAbove)
      return original_create_device(physical_device, info, allocator, device);

   VkLayerDeviceLink* const given = link->u.pLayerInfo;
   VkLayerDeviceLink changed = *given;
   changed.pfnNextGetDeviceProcAddr = &GetDeviceProcAddrBelow;
   link->u.pLayerInfo = &changed;
   const PFN_vkGetDeviceProcAddr outer = std::exchange(creating_next, given->pfnNextGetDeviceProcAddr);
   const VkResult result = original_create_device(physical_device, info, allocator, device);
   creating_next = outer;
   if (link->u.pLayerInfo == &changed) // It failed before it went on to the next layer
      link->u.pLayerInfo = given;
   if (result != VK_SUCCESS)
      return result;
   const BelowDevice below = {.get_device_proc_addr = given->pfnNextGetDeviceProcAddr,
      .queue_present = reinterpret_cast<PFN_vkQueuePresentKHR>(given->pfnNextGetDeviceProcAddr(*device, "vkQueuePresentKHR")),
      .destroy_device = reinterpret_cast<PFN_vkDestroyDevice>(given->pfnNextGetDeviceProcAddr(*device, "vkDestroyDevice"))};
   std::scoped_lock lock(below_mutex);
   below_devices[Hooks::Vulkan::GetDispatchKey(*device)] = below;
   return result;
}

// The folder of a manifest with ReShade's dll, empty when it can't be written
std::filesystem::path WriteManifest(const std::filesystem::path& library)
{
   std::string path = Utils::Strings::ToUtf8(library);
   for (size_t at = 0; (at = path.find('\\', at)) != std::string::npos; at += 2)
      path.insert(at, 1, '\\');
   const std::string text = std::format(R"({{
   "file_format_version": "1.0.0",
   "layer": {{
      "name": "{}",
      "type": "GLOBAL",
      "library_path": "{}",
      "api_version": "1.4.0",
      "implementation_version": "1",
      "description": "The ReShade next to Luma"
   }}
}}
)",
      LAYER, path);
   const std::filesystem::path folder = System::Paths::GetCache() / L"ReShadeLayer", file = folder / L"ReShade.json";
   {
      std::ifstream current(file, std::ios::binary);
      if (current && std::string(std::istreambuf_iterator<char>(current), {}) == text)
         return folder;
   }
   return Utils::Files::WriteAtomically(file, text) ? std::filesystem::path() : folder;
}

// Of the ReShade next to Luma, empty when it isn't loaded as a layer
std::filesystem::path FindLayerLibrary()
{
   return IsLayerGame() ? FindOwnLibrary() : std::filesystem::path();
}

bool IsVariableSet(const wchar_t* name)
{
   return GetEnvironmentVariableW(name, nullptr, 0) != 0;
}
} // namespace

bool IsLayerGame()
{
   const ApiSet apis = Game::Registry::GetSupportedApis();
   return apis.Has(Api::Vulkan) && !apis.Intersects({Api::D3D11, Api::D3D12});
}

bool AddsLayer()
{
   return !FindLayerLibrary().empty();
}

void HookModule(HMODULE module)
{
   if (!module || !Game::Registry::GetSupportedApis().Has(Api::Vulkan))
      return;
   void* const create_instance = System::Modules::FindExport(module, "vkCreateInstance");
   void* const create_device = System::Modules::FindExport(module, "vkCreateDevice");
   if (!create_instance || !create_device || !System::Modules::FindExport(module, "ReShadeVersion"))
      return;
   // A second ReShade refuses to load beside the first one, but is seen here before: its hooks would take the place of the first one's
   HMODULE hooked = nullptr;
   if (!hooked_module.compare_exchange_strong(hooked, module))
      return;
   const Hooks::Hook hooks[] = {
      {Hooks::AddressTarget{create_instance, "ReShade's vkCreateInstance"}, reinterpret_cast<void*>(&DetourCreateInstance), reinterpret_cast<void**>(&original_create_instance)},
      {Hooks::AddressTarget{create_device, "ReShade's vkCreateDevice"}, reinterpret_cast<void*>(&DetourCreateDevice), reinterpret_cast<void**>(&original_create_device)},
   };
   Hooks::Declare(hooks);
}

void OnModuleUnloaded(const void* base)
{
   HMODULE module = static_cast<HMODULE>(const_cast<void*>(base));
   hooked_module.compare_exchange_strong(module, nullptr);
}

LayerOrder GetLayerOrder()
{
   return layer_order.load(std::memory_order_relaxed);
}

bool RunsBelow(VkDevice device)
{
   return GetLayerOrder() == LayerOrder::LumaAbove && FindBelow(device).queue_present != nullptr;
}

LayerRequest::LayerRequest(const VkInstanceCreateInfo& game_info, PFN_vkGetInstanceProcAddr next_gipa) : info(game_info)
{
   const std::filesystem::path library = FindLayerLibrary();
   if (library.empty())
      return;
   if (!next_gipa)
   {
      ReportNoLayer("Luma is a Vulkan layer itself, which can't add another to the instance: install ReShade for the game instead");
      return;
   }
   const std::filesystem::path folder = WriteManifest(library);
   if (folder.empty())
   {
      ReportNoLayer("its manifest couldn't be written to Luma's cache folder");
      return;
   }
   // VK_LAYER_PATH is in place of the installed layers, and the other of the two is ignored then
   SetVariable(IsVariableSet(L"VK_LAYER_PATH") ? L"VK_LAYER_PATH" : L"VK_ADD_LAYER_PATH", folder.native());
   if (!Utils::Vulkan::HasLayer(next_gipa, LAYER))
   {
      ReportNoLayer("the Vulkan loader doesn't find its layer: it's an old one, or the game runs as administrator");
      return;
   }
   if (!IsVariableSet(LOADING_CHECK_VARIABLE))
      SetVariable(LOADING_CHECK_VARIABLE, L"1");
   layers.push_back(LAYER);
   layers.append_range(std::span(game_info.ppEnabledLayerNames, game_info.enabledLayerCount));
   info.enabledLayerCount = uint32_t(layers.size());
   info.ppEnabledLayerNames = layers.data();
}

LayerRequest::~LayerRequest()
{
   for (const Variable& variable : variables)
      SetEnvironmentVariableW(variable.name, variable.was_set ? variable.value.c_str() : nullptr);
}

// Before what it has, if that's a list of folders
void LayerRequest::SetVariable(const wchar_t* name, std::wstring_view value)
{
   Variable& variable = variables.emplace_back(Variable{.name = name});
   variable.value.resize(GetEnvironmentVariableW(name, nullptr, 0));
   variable.value.resize(GetEnvironmentVariableW(name, variable.value.data(), DWORD(variable.value.size())));
   variable.was_set = !variable.value.empty();
   SetEnvironmentVariableW(name, (variable.was_set ? std::wstring(value) + L";" + variable.value : std::wstring(value)).c_str());
}
} // namespace Vulkan
} // namespace ReShade
} // namespace Compatibility
} // namespace Luma
