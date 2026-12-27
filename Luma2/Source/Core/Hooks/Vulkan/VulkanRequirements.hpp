#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "Hooks/HookFunctions.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
struct RequirementOptions
{
   // Raise the game's Vulkan version and add the extensions and features DLSS needs. For games that ask for an old Vulkan: NGX needs 1.1.
   // Always done for a module with super resolution (Effects::SR::Options::enable).
   bool upscalers = false;
   // Add what Luma's Reflex needs, where the device has it. Always done with Effects::LowLatency::Options::enable.
   bool low_latency = false;
   // Add the instance extensions of frame generation's providers
   bool frame_generation = false;
   // Hide VK_EXT_descriptor_heap and VK_EXT_descriptor_buffer from DXVK, which binds through descriptor sets without them. A thread of DXVK's writes the
   // heaps after the draw is recorded: until then what a callback finds bound is an older draw's (Resources::Database::Vulkan::FindBoundImage and the like).
   // Unset: for a module that runs code at the game's draws.
   std::optional<bool> dxvk_sets;
};

// What the features need of the game's instance or device besides that, read when it's created. The instance only gets the first two.
struct FeatureNeeds
{
   bool scales_swapchains = false; // Development.Swapchain.Scale
   bool reports_lost_device = false; // What its report reads
   bool keeps_buffer_addresses = false; // For that report, where the driver doesn't tell them
   bool draws = false; // Passes among the game's, or samplers in place of its own
   bool upgrades_images = false;
};

// What frame generation's provider needs of the device, all of it
struct DeviceAdditions
{
   // Of one family, one after another
   struct Queues
   {
      VkQueueFlags flags = 0;
      uint32_t count = 1;
      bool presents = false;
   };

   std::vector<std::string> extensions;
   UpscalerFeatures features;
   std::vector<Queues> queues;
   uint8_t sdks = 0; // UpscalerSdk: and what the card has of their features
};

// Those the device was given, after the game's in the family
struct AddedQueues
{
   uint32_t family = 0;
   uint32_t first = 0;
};

// The first of them
inline VkQueue GetQueue(const DeviceDispatch& dispatch, const AddedQueues& added)
{
   VkQueue queue = VK_NULL_HANDLE;
   dispatch.get_device_queue(dispatch.device, added.family, added.first, &queue);
   RecordQueueFamily(queue, added.family);
   return queue;
}

void SetRequirementOptions(const RequirementOptions& options);
const RequirementOptions& GetRequirementOptions();
// RequirementOptions::dxvk_sets, or what the module needs: with callbacks at draws (motion vectors too), or among `events`, those of its commands
bool BindsDxvkThroughSets(bool has_draw_callbacks, const Functions& events);

// The game's create info with what Luma needs added. Points into the game's and into itself: use it only during the create call.
class InstanceRequirements
{
public:
   InstanceRequirements(const VkInstanceCreateInfo& game_info, const FeatureNeeds& needs, PFN_vkGetInstanceProcAddr next_gipa);
   InstanceRequirements(const InstanceRequirements&) = delete;
   InstanceRequirements& operator=(const InstanceRequirements&) = delete;

   // Null if there is nothing to add
   const VkInstanceCreateInfo* Get() const { return changed ? &info : nullptr; }

   uint32_t GetApiVersion() const { return application.apiVersion; }

private:
   VkInstanceCreateInfo info = {};
   VkApplicationInfo application = {};
   std::vector<const char*> extensions;
   bool changed = false;
};

// The same for a device
class DeviceRequirements
{
public:
   DeviceRequirements(const VkDeviceCreateInfo& game_info, const FeatureNeeds& needs, VkPhysicalDevice physical_device, const InstanceDispatch* instance_dispatch,
      const DeviceAdditions* additions = nullptr);
   DeviceRequirements(const DeviceRequirements&) = delete;
   DeviceRequirements& operator=(const DeviceRequirements&) = delete;

   // Null if there is nothing to add
   const VkDeviceCreateInfo* Get() const { return changed ? &info : nullptr; }

   // Why the device can't have the additions, empty when it does. The rest is then without them, or with a part of them.
   const std::string& GetRefusal() const { return refusal; }

   // By request (DeviceAdditions::queues)
   const std::vector<AddedQueues>& GetAddedQueues() const { return added_queues; }

private:
   // Pushed descriptors where the game uses descriptor buffers
   void AddDescriptorPushes(VkPhysicalDevice physical_device, const InstanceDispatch& instance_dispatch, const std::vector<VkExtensionProperties>& available);
   // Of the wanted ones, those the device has
   void AddFeatures(VkPhysicalDevice physical_device, const InstanceDispatch& instance_dispatch, std::span<VkBool32 VkPhysicalDeviceFeatures::* const> wanted_features);
   // Those of the users (UpscalerSdk) and the ones `wanted` that the device has, each with its extension
   void AddUpscalerFeatures(VkPhysicalDevice physical_device, const InstanceDispatch& instance_dispatch, const std::vector<VkExtensionProperties>& available, uint8_t users,
      const UpscalerFeatures& wanted);
   // The reason they can't be, empty when they are
   std::string AddQueues(VkPhysicalDevice physical_device, const InstanceDispatch& instance_dispatch, std::span<const DeviceAdditions::Queues> requests);
   void AddExtension(const char* extension, const std::vector<VkExtensionProperties>& available);
   // An extension of Luma's own with the feature at `offset` of its structure, where the device has them (logged when not)
   void AddOptional(VkPhysicalDevice physical_device, const InstanceDispatch& instance_dispatch, const std::vector<VkExtensionProperties>& available, const char* extension,
      VkStructureType type, size_t offset);
   // Of the game's structure or one of Luma's. False when the game's is behind one Luma doesn't know.
   bool TurnOn(VkStructureType type, size_t offset);
   // Luma's own copy of a structure of the chain, null when Luma doesn't know one ahead of it
   VkBaseOutStructure* MakeWritable(VkStructureType type);

   VkDeviceCreateInfo info = {};
   // The game's, with what Luma's own programs and samplers use
   VkPhysicalDeviceFeatures features = {};
   std::vector<std::unique_ptr<std::byte[]>> copies; // And Luma's own structures
   std::vector<const char*> extensions;
   std::vector<VkDeviceQueueCreateInfo> queue_infos;
   std::deque<std::vector<float>> priorities; // Their addresses stay
   std::vector<AddedQueues> added_queues;
   std::string refusal;
   bool changed = false;
   bool unknown_reported = false;
};

// What a device made with `info` has. The queues are the game's.
DeviceCreation GetCreation(const VkDeviceCreateInfo& info, VkPhysicalDevice physical_device, const InstanceDispatch* instance_dispatch, const VkDeviceCreateInfo& game_info);
// The first feature an SDK's chain of features structures turns on and the device doesn't have as far as Luma knows, empty when there is none
std::string FindMissingFeature(const DeviceCreation& creation, const void* wanted_chain);
// The same for an SDK that can't say what it asks for (UpscalerSdk): the first of `needed` the device doesn't have, or of the SDK's the card has
// but the device wasn't made with
std::string FindMissingFeature(const DeviceCreation& creation, uint8_t sdk, std::span<const UpscalerFeature> needed);
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
