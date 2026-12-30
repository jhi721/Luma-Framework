// What Luma adds to a game's VkDeviceCreateInfo, and how its calls on the game's graphics queue take turns with the game's, checked without a driver: no Vulkan call leaves this process, so it needs no GPU lock.
// Exit code: the failures.

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "Hooks/Vulkan/VulkanQueues.cpp"
#include "Hooks/Vulkan/VulkanRequirements.cpp"
#include "Hooks/Vulkan/VulkanShaderSupport.cpp"

using namespace Luma;
using Hooks::Vulkan::UpscalerFeature;

uint32_t Hooks::Vulkan::FindQueueFamily(VkQueue queue)
{
   return queue == reinterpret_cast<VkQueue>(uintptr_t(2)) ? 2 : 0;
}

namespace {
UpscalerFeature missing_feature = UpscalerFeature::Count; // The driver's extension comes without it
std::string warnings;
Hooks::Vulkan::FeatureNeeds needs;
bool optional_supported = true; // Swapchain scaling and the fault report
bool has_debug_utils = true; // The instance
bool address_supported = true;
bool several_devices_supported = true; // bufferDeviceAddressMultiDevice, of the KHR version
bool storage_supported = true;
std::vector<const char*> driver_extensions;
uint32_t driver_revision = 2; // Of all of them
uint32_t card_version = VK_API_VERSION_1_3;
uint32_t card_vendor = 0x10DE; // DLSS' only one
int failures = 0;

const VkQueue GRAPHICS_QUEUE = reinterpret_cast<VkQueue>(uintptr_t(1)), COMPUTE_QUEUE = reinterpret_cast<VkQueue>(uintptr_t(2));
std::atomic<int> queue_users = 0;
std::atomic<bool> overlapped = false;
std::atomic<bool> waiting = false, presented = false;

void Check(bool passed, const char* name)
{
   std::printf("  %s %s\n", passed ? "ok  " : "FAIL", name);
   failures += passed ? 0 : 1;
}

VkResult VKAPI_CALL EnumerateExtensions(VkPhysicalDevice, const char*, uint32_t* count, VkExtensionProperties* properties)
{
   for (uint32_t i = 0; properties && i < *count; ++i)
   {
      strcpy_s(properties[i].extensionName, driver_extensions[i]);
      properties[i].specVersion = driver_revision;
   }
   *count = uint32_t(driver_extensions.size());
   return VK_SUCCESS;
}

void VKAPI_CALL GetFeatures(VkPhysicalDevice, VkPhysicalDeviceFeatures* features)
{
   *features = {};
   features->shaderStorageImageReadWithoutFormat = storage_supported;
   features->shaderStorageImageWriteWithoutFormat = storage_supported;
   features->samplerAnisotropy = VK_TRUE; // Without sampleRateShading
   features->fragmentStoresAndAtomics = VK_TRUE;
   features->shaderInt16 = VK_TRUE;
}

void VKAPI_CALL GetFeatures2(VkPhysicalDevice physical_device, VkPhysicalDeviceFeatures2* features)
{
   GetFeatures(physical_device, &features->features);
   for (auto* structure = static_cast<VkBaseOutStructure*>(features->pNext); structure; structure = structure->pNext)
   {
      if (structure->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES)
      {
         reinterpret_cast<VkPhysicalDeviceBufferDeviceAddressFeatures*>(structure)->bufferDeviceAddress = address_supported;
         reinterpret_cast<VkPhysicalDeviceBufferDeviceAddressFeatures*>(structure)->bufferDeviceAddressMultiDevice = several_devices_supported;
      }
      if (structure->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT)
         reinterpret_cast<VkPhysicalDeviceDescriptorBufferFeaturesEXT*>(structure)->descriptorBufferPushDescriptors = VK_TRUE;
      if (structure->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT)
         reinterpret_cast<VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT*>(structure)->swapchainMaintenance1 = optional_supported;
      if (structure->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT)
         reinterpret_cast<VkPhysicalDeviceFaultFeaturesEXT*>(structure)->deviceFault = optional_supported;
      if (structure->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ADDRESS_BINDING_REPORT_FEATURES_EXT)
         reinterpret_cast<VkPhysicalDeviceAddressBindingReportFeaturesEXT*>(structure)->reportAddressBinding = optional_supported;
      for (const Hooks::Vulkan::UpscalerFeatureInfo& feature : Hooks::Vulkan::UPSCALER_FEATURES)
      {
         if (feature.type == structure->sType && feature.feature != UpscalerFeature::BufferDeviceAddress && feature.feature != missing_feature)
            Hooks::Vulkan::GetFeature(static_cast<void*>(structure), feature.offset) = VK_TRUE;
      }
   }
}

void VKAPI_CALL GetProperties(VkPhysicalDevice, VkPhysicalDeviceProperties* properties)
{
   *properties = {.apiVersion = card_version, .vendorID = card_vendor, .limits = {.maxFragmentOutputAttachments = 5}};
}

void VKAPI_CALL GetProperties2(VkPhysicalDevice, VkPhysicalDeviceProperties2* properties)
{
   for (auto* structure = static_cast<VkBaseOutStructure*>(properties->pNext); structure; structure = structure->pNext)
   {
      if (structure->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT)
         reinterpret_cast<VkPhysicalDeviceDescriptorBufferPropertiesEXT*>(structure)->bufferlessPushDescriptors = VK_TRUE;
      if (structure->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES)
         reinterpret_cast<VkPhysicalDeviceSubgroupProperties*>(structure)->supportedStages = VK_SHADER_STAGE_COMPUTE_BIT;
   }
}

VkResult VKAPI_CALL EnumerateInstanceExtensions(const char*, uint32_t* count, VkExtensionProperties* properties)
{
   if (properties && *count > 0)
      strcpy_s(properties[0].extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
   *count = 1;
   return VK_SUCCESS;
}

PFN_vkVoidFunction VKAPI_CALL GetInstanceProc(VkInstance, const char* name)
{
   if (std::strcmp(name, "vkGetPhysicalDeviceProperties2") == 0)
      return reinterpret_cast<PFN_vkVoidFunction>(GetProperties2);
   if (std::strcmp(name, "vkEnumerateInstanceExtensionProperties") == 0)
      return reinterpret_cast<PFN_vkVoidFunction>(EnumerateInstanceExtensions);
   return has_debug_utils && std::strcmp(name, "vkCreateDebugUtilsMessengerEXT") == 0 ? reinterpret_cast<PFN_vkVoidFunction>(GetProperties2) : nullptr; // Never called
}

struct Result
{
   bool changed = false;
   bool has_extension = false;
   bool address_on = false;
   bool ext_address_on = false; // Of the EXT version
   bool several_devices_on = false; // bufferDeviceAddressMultiDevice, next to it
   bool storage_on = false;
   bool storage_reported = false;
   bool anisotropy_reported = false;
   bool sample_shading_reported = false;
   bool pushes_on = false;
   bool pushes_reported = false;
   bool low_latency = false;
   Hooks::Vulkan::DeviceCreation creation;
   Hooks::Vulkan::UpscalerFeatures upscaler_features;
   std::vector<std::string> extensions;
   std::vector<VkStructureType> chain;
   std::vector<const void*> structures;
};

// What the driver would get
Result Create(const void* chain, std::vector<const char*> extensions = {}, uint32_t api_version = VK_API_VERSION_1_3)
{
   warnings.clear();
   const Hooks::Vulkan::InstanceDispatch dispatch = {
      .api_version = api_version,
      .get_instance_proc_addr = GetInstanceProc,
      .get_physical_device_properties = GetProperties,
      .get_physical_device_features = GetFeatures,
      .get_physical_device_features2 = GetFeatures2,
      .enumerate_device_extension_properties = EnumerateExtensions,
   };
   const VkDeviceCreateInfo game = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = chain,
      .enabledExtensionCount = uint32_t(extensions.size()),
      .ppEnabledExtensionNames = extensions.data(),
   };
   const Hooks::Vulkan::DeviceRequirements requirements(game, needs, VK_NULL_HANDLE, &dispatch);
   const VkDeviceCreateInfo& info = requirements.Get() ? *requirements.Get() : game;
   const Hooks::Vulkan::DeviceCreation creation = Hooks::Vulkan::GetCreation(info, VK_NULL_HANDLE, &dispatch, game);
   Result result = {.changed = requirements.Get() != nullptr,
      .storage_reported = creation.HasStorageWithoutFormat(),
      .anisotropy_reported = creation.sampler_anisotropy,
      .sample_shading_reported = creation.sample_rate_shading,
      .pushes_reported = creation.descriptors.pushes_with_buffers,
      .low_latency = creation.low_latency,
      .creation = creation,
      .upscaler_features = creation.upscaler_features,
      .extensions = creation.extensions};
   for (uint32_t i = 0; i < info.enabledExtensionCount; ++i)
      result.has_extension |= std::strcmp(info.ppEnabledExtensionNames[i], VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME) == 0;
   const VkPhysicalDeviceFeatures* features = info.pEnabledFeatures;
   for (auto* structure = static_cast<const VkBaseInStructure*>(info.pNext); structure; structure = structure->pNext)
   {
      result.chain.push_back(structure->sType);
      result.structures.push_back(structure);
      if (structure->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES)
      {
         result.address_on |= reinterpret_cast<const VkPhysicalDeviceVulkan12Features*>(structure)->bufferDeviceAddress == VK_TRUE;
         result.several_devices_on |= reinterpret_cast<const VkPhysicalDeviceVulkan12Features*>(structure)->bufferDeviceAddressMultiDevice == VK_TRUE;
      }
      if (structure->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES_EXT)
         result.ext_address_on = reinterpret_cast<const VkPhysicalDeviceBufferDeviceAddressFeaturesEXT*>(structure)->bufferDeviceAddress == VK_TRUE;
      if (structure->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES)
      {
         result.address_on |= reinterpret_cast<const VkPhysicalDeviceBufferDeviceAddressFeatures*>(structure)->bufferDeviceAddress == VK_TRUE;
         result.several_devices_on |= reinterpret_cast<const VkPhysicalDeviceBufferDeviceAddressFeatures*>(structure)->bufferDeviceAddressMultiDevice == VK_TRUE;
      }
      if (structure->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT)
         result.pushes_on |= reinterpret_cast<const VkPhysicalDeviceDescriptorBufferFeaturesEXT*>(structure)->descriptorBufferPushDescriptors == VK_TRUE;
      if (structure->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2)
         features = &reinterpret_cast<const VkPhysicalDeviceFeatures2*>(structure)->features;
   }
   result.storage_on = features && features->shaderStorageImageReadWithoutFormat && features->shaderStorageImageWriteWithoutFormat;
   return result;
}

template <typename T>
bool IsSame(const T& a, const T& b)
{
   return std::memcmp(&a, &b, sizeof(T)) == 0;
}

// A call of the driver's on the graphics queue
void UseQueue()
{
   if (queue_users.fetch_add(1) != 0)
      overlapped = true;
   std::this_thread::yield();
   queue_users.fetch_sub(1);
}

VkResult VKAPI_CALL CreateFence(VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*, VkFence*)
{
   return VK_SUCCESS;
}

void VKAPI_CALL DestroyFence(VkDevice, VkFence, const VkAllocationCallbacks*)
{
}

VkResult VKAPI_CALL QueueSubmit(VkQueue, uint32_t, const VkSubmitInfo*, VkFence)
{
   UseQueue();
   return VK_SUCCESS;
}

// For work that waits for what the presenting thread does next
VkResult VKAPI_CALL WaitForFences(VkDevice, uint32_t, const VkFence*, VkBool32, uint64_t)
{
   waiting = true;
   const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
   while (!presented && std::chrono::steady_clock::now() < end)
      std::this_thread::yield();
   return presented ? VK_SUCCESS : VK_TIMEOUT;
}

VkResult VKAPI_CALL QueueWaitIdle(VkQueue)
{
   return WaitForFences(VK_NULL_HANDLE, 0, nullptr, VK_TRUE, 0);
}

int pools = 0;
bool out_of_memory = false;

VkResult VKAPI_CALL CreateCommandPool(VkDevice, const VkCommandPoolCreateInfo*, const VkAllocationCallbacks*, VkCommandPool* pool)
{
   pools++;
   *pool = (VkCommandPool)uintptr_t(1);
   return VK_SUCCESS;
}

void VKAPI_CALL DestroyCommandPool(VkDevice, VkCommandPool pool, const VkAllocationCallbacks*)
{
   pools -= pool != VK_NULL_HANDLE ? 1 : 0;
}

VkResult VKAPI_CALL AllocateCommandBuffers(VkDevice, const VkCommandBufferAllocateInfo*, VkCommandBuffer* command_buffer)
{
   *command_buffer = out_of_memory ? VK_NULL_HANDLE : reinterpret_cast<VkCommandBuffer>(uintptr_t(1));
   return out_of_memory ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_SUCCESS;
}

std::unique_ptr<Hooks::Vulkan::DeviceDispatch> CreateDispatch(std::vector<uint32_t> compute_families)
{
   auto dispatch = std::make_unique<Hooks::Vulkan::DeviceDispatch>();
   dispatch->creation.queue_families = compute_families;
   dispatch->creation.queue_families.push_back(0);
   dispatch->creation.compute_families = std::move(compute_families);
   dispatch->graphics_queue_family = 0;
   dispatch->graphics_queue = GRAPHICS_QUEUE;
   if (!dispatch->creation.compute_families.empty())
      dispatch->graphics_queue_use = std::make_shared<Hooks::Vulkan::GraphicsQueueUse>();
   dispatch->functions.CreateFence = &CreateFence;
   dispatch->functions.DestroyFence = &DestroyFence;
   dispatch->functions.QueueSubmit = &QueueSubmit;
   dispatch->functions.QueueWaitIdle = &QueueWaitIdle;
   dispatch->functions.WaitForFences = &WaitForFences;
   dispatch->functions.CreateCommandPool = &CreateCommandPool;
   dispatch->functions.DestroyCommandPool = &DestroyCommandPool;
   dispatch->functions.AllocateCommandBuffers = &AllocateCommandBuffers;
   return dispatch;
}

void CheckQueues()
{
   using namespace Hooks::Vulkan;
   const auto one_family = CreateDispatch({});
   Check(!LacksGraphics(*one_family, GRAPHICS_QUEUE) && ShareGraphicsQueue(*one_family) == VK_NULL_HANDLE, "queues: nothing is shared on a device with graphics queues only");
   const auto both = CreateDispatch({2});
   Check(LacksGraphics(*both, COMPUTE_QUEUE) && !LacksGraphics(*both, GRAPHICS_QUEUE), "queues: which have no graphics");
   const auto transfer = CreateDispatch({});
   transfer->creation.other_families = {2};
   Check(LacksGraphics(*transfer, COMPUTE_QUEUE) && !LacksGraphics(*transfer, GRAPHICS_QUEUE), "queues: nor has one without compute");
   {
      const QueueCall call(*both, GRAPHICS_QUEUE);
      const QueueCall other(*both, COMPUTE_QUEUE);
      Check(both->graphics_queue_use->calls == 1 && both->graphics_queue_use->mutex.try_lock(), "queues: no lock before the first present without graphics");
      both->graphics_queue_use->mutex.unlock();
   }

   // The game's thread is in any place of its calls when the queue gets shared, or a library starts to use it: the graphics queue, or another one
   // Fewer rounds when other work takes the processors, but each of the three kinds
   const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
   for (int round = 0; round < 900 && (round < 3 || std::chrono::steady_clock::now() < deadline); round++)
   {
      const auto dispatch = CreateDispatch({2});
      const VkQueue used = round % 3 == 2 ? COMPUTE_QUEUE : GRAPHICS_QUEUE;
      std::atomic<bool> started = false, stop = false;
      std::thread game([&] {
         while (!stop)
         {
            const QueueCall call(*dispatch, used);
            UseQueue();
            started = true;
         }
      });
      while (!started)
         std::this_thread::yield();
      if (round % 3 == 0)
         ShareGraphicsQueue(*dispatch);
      else
         TakeTurns(*dispatch, used);
      for (int i = 0; i < 20; i++)
      {
         const QueueCall call(*dispatch, used);
         const QueueCall nested(*dispatch, used);
         UseQueue();
      }
      stop = true;
      game.join();
   }
   Check(!overlapped, "queues: the game's calls and Luma's take turns");

   {
      TakeTurns(*both, GRAPHICS_QUEUE);
      const QueueCall present(*both, GRAPHICS_QUEUE, QueueCall::Kind::Present);
      const QueueCall other(*both, COMPUTE_QUEUE);
      bool submitted = false;
      std::thread([&] {
         submitted = both->graphics_queue_use->mutex.try_lock();
         if (submitted)
            both->graphics_queue_use->mutex.unlock();
      }).join();
      Check(submitted, "queues: a library's thread can use the queue in the game's present, and no other queue takes turns");
      EndTurns(*both);
      const QueueCall call(*both, GRAPHICS_QUEUE);
      Check(both->graphics_queue_use->calls == 2, "queues: no lock once the library is done with it");
   }

   for (int round = 0; round < 200 && (round < 2 || std::chrono::steady_clock::now() < deadline + std::chrono::seconds(2)); round++)
   {
      std::atomic<bool> started = false, stop = false;
      std::thread game([&] {
         while (!stop)
         {
            const QueueCall call(*both, GRAPHICS_QUEUE, round % 2 == 0 ? QueueCall::Kind::Call : QueueCall::Kind::Present);
            UseQueue();
            started = true;
         }
      });
      while (!started)
         std::this_thread::yield();
      for (int i = 0; i < 20; i++)
      {
         const ExclusiveQueues exclusive(*both);
         const QueueCall nested(*both, GRAPHICS_QUEUE);
         UseQueue();
      }
      stop = true;
      game.join();
   }
   Check(!overlapped, "queues: the game's calls and presents wait for a thread that has the queues alone");
   {
      // The library's thread comes after that one started to wait for the present
      TakeTurns(*both, GRAPHICS_QUEUE);
      std::atomic<bool> submitted = false, alone = false;
      std::optional<QueueCall> present(std::in_place, *both, GRAPHICS_QUEUE, QueueCall::Kind::Present);
      std::thread upscaler([&] {
         const ExclusiveQueues exclusive(*both);
         alone = true;
      });
      while (!both->graphics_queue_use->exclusive)
         std::this_thread::yield();
      std::thread([&] {
         const QueueCall call(*both, GRAPHICS_QUEUE);
         submitted = !alone;
      }).join();
      present.reset();
      upscaler.join();
      Check(submitted && alone, "queues: which lets a present end first, with the calls of a library's threads in it");
      Check(both->graphics_queue_use->library_queue == GRAPHICS_QUEUE && !both->graphics_queue_use->exclusive, "queues: and leaves the library its turns");
      EndTurns(*both);
   }

   const auto dispatch = CreateDispatch({2});
   VkResult result = VK_NOT_READY;
   std::thread game([&] { result = WaitIdle(*dispatch, GRAPHICS_QUEUE); });
   while (!waiting)
      std::this_thread::yield();
   {
      const QueueCall call(*dispatch, ShareGraphicsQueue(*dispatch));
      presented = true;
   }
   game.join();
   Check(result == VK_SUCCESS, "queues: a present goes on while the game waits for the graphics queue");

   VkCommandPool pool = VK_NULL_HANDLE;
   VkCommandBuffer command_buffer = VK_NULL_HANDLE;
   out_of_memory = true;
   Check(CreateCommandBuffer(*dispatch, 0, pool, command_buffer) != VK_SUCCESS && pool == VK_NULL_HANDLE && pools == 0, "queues: no pool is left without its command buffer");
   out_of_memory = false;
   Check(CreateCommandBuffer(*dispatch, 0, pool, command_buffer) == VK_SUCCESS && pool && command_buffer && pools == 1, "queues: the next present makes both");
}

// Ends the process when a check doesn't: its threads can't be stopped, and the next GPU tests wait for this one's lock
class Watchdog
{
public:
   explicit Watchdog(const char* name) : thread([this, name] {
                                            std::unique_lock lock(mutex);
                                            if (changed.wait_for(lock, std::chrono::seconds(60), [this] { return done; }))
                                               return;
                                            std::printf("  FAIL %s: it hangs after the last line above\n", name);
                                            std::fflush(stdout);
                                            std::_Exit(1);
                                         })
   {
   }

   Watchdog(const Watchdog&) = delete;
   Watchdog& operator=(const Watchdog&) = delete;

   ~Watchdog()
   {
      {
         std::scoped_lock lock(mutex);
         done = true;
      }
      changed.notify_one();
      thread.join();
   }

private:
   std::mutex mutex;
   std::condition_variable changed;
   bool done = false;
   std::thread thread;
};

// ---- What a provider of frame generation asks for ----

std::array<VkQueueFamilyProperties, 3> families;
uint32_t presenting_family = 0;

void VKAPI_CALL GetFamilies(VkPhysicalDevice, uint32_t* count, VkQueueFamilyProperties* properties)
{
   *count = uint32_t(families.size());
   if (properties)
      std::ranges::copy(families, properties);
}

VkBool32 VKAPI_CALL CanPresent(VkPhysicalDevice, uint32_t family)
{
   return family == presenting_family;
}

struct Planned
{
   std::string refusal;
   std::vector<Hooks::Vulkan::AddedQueues> added;
   // Of the driver's create info
   std::vector<VkDeviceQueueCreateInfo> queues;
   std::vector<std::vector<float>> priorities;
   Hooks::Vulkan::DeviceCreation creation;
};

Planned Plan(const VkDeviceCreateInfo& game, const Hooks::Vulkan::DeviceAdditions& additions, uint32_t api_version = VK_API_VERSION_1_3)
{
   const Hooks::Vulkan::InstanceDispatch dispatch = {
      .api_version = api_version,
      .get_instance_proc_addr = GetInstanceProc,
      .get_physical_device_features = GetFeatures,
      .get_physical_device_queue_family_properties = GetFamilies,
      .get_physical_device_features2 = GetFeatures2,
      .enumerate_device_extension_properties = EnumerateExtensions,
      .get_physical_device_win32_presentation_support = CanPresent,
   };
   const Hooks::Vulkan::DeviceRequirements requirements(game, needs, VK_NULL_HANDLE, &dispatch, &additions);
   const VkDeviceCreateInfo& info = requirements.Get() ? *requirements.Get() : game;
   Planned planned = {.refusal = requirements.GetRefusal(),
      .added = requirements.GetAddedQueues(),
      .queues = {info.pQueueCreateInfos, info.pQueueCreateInfos + info.queueCreateInfoCount},
      .creation = Hooks::Vulkan::GetCreation(info, VK_NULL_HANDLE, &dispatch, game)};
   for (const VkDeviceQueueCreateInfo& queues : planned.queues)
      planned.priorities.emplace_back(queues.pQueuePriorities, queues.pQueuePriorities + queues.queueCount);
   return planned;
}

void CheckAdditions(VkPhysicalDeviceVulkan12Features* features12)
{
   constexpr VkQueueFlags GRAPHICS = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
   families = {VkQueueFamilyProperties{.queueFlags = GRAPHICS, .queueCount = 4}, {.queueFlags = VK_QUEUE_TRANSFER_BIT, .queueCount = 2}, {.queueFlags = VK_QUEUE_COMPUTE_BIT, .queueCount = 2}};
   driver_extensions = {VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
   constexpr float GAME_PRIORITIES[] = {0.25f, 0.5f};
   const VkDeviceQueueCreateInfo game_queues[] = {
      {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .flags = VK_DEVICE_QUEUE_CREATE_PROTECTED_BIT, .queueCount = 1, .pQueuePriorities = GAME_PRIORITIES},
      {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 2, .pQueuePriorities = GAME_PRIORITIES}};
   const VkDeviceCreateInfo game = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = features12, .queueCreateInfoCount = 2, .pQueueCreateInfos = game_queues};
   Hooks::Vulkan::DeviceAdditions additions = {
      .extensions = {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME}, .queues = {{.flags = VK_QUEUE_GRAPHICS_BIT}, {.flags = VK_QUEUE_COMPUTE_BIT, .count = 2}}};
   additions.features[size_t(UpscalerFeature::Synchronization2)] = true;
   features12->timelineSemaphore = VK_FALSE;

   Planned planned = Plan(game, additions);
   Check(planned.refusal.empty() && planned.creation.upscaler_features[size_t(UpscalerFeature::Synchronization2)] &&
         std::ranges::contains(planned.creation.extensions, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME),
      "frame generation: its features and extensions");
   Check(planned.added.size() == 2 && planned.added[0].family == 0 && planned.added[0].first == 3 && planned.added[1].family == 2 && planned.added[1].first == 0,
      "frame generation: its queues come after the game's, the compute ones away from graphics");
   Check(planned.priorities == std::vector<std::vector<float>>{{0.25f}, {0.25f, 0.5f, 1.f}, {1.f, 1.f}} && planned.queues[0].flags == game_queues[0].flags && game_queues[1].queueCount == 2,
      "frame generation: the game's queues keep their priorities, in copies");
   Check(planned.creation.queue_families == std::vector<uint32_t>{0}, "frame generation: its queues aren't the game's");

   Check(!planned.creation.Has(UpscalerFeature::PartiallyBound), "frame generation: none of an SDK's features without it");
   driver_extensions.push_back(VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME);
   additions.sdks = Hooks::Vulkan::SDK_FSR;
   planned = Plan(game, additions);
   Check(planned.refusal.empty() && planned.creation.Has(UpscalerFeature::PartiallyBound) && !planned.creation.Has(UpscalerFeature::MemoryModel) && planned.creation.shader_int16,
      "frame generation: those of its SDK's features the device has");
   additions.sdks = 0;

   additions.queues = {{.flags = VK_QUEUE_COMPUTE_BIT, .count = 2}, {.flags = VK_QUEUE_COMPUTE_BIT}};
   planned = Plan(game, additions);
   Check(planned.refusal.empty() && planned.added.size() == 2 && planned.added[1].family == 0 && planned.added[1].first == 3, "frame generation: compute in the graphics family when the others are full");
   additions.queues.push_back({.flags = VK_QUEUE_GRAPHICS_BIT});
   Check(!Plan(game, additions).refusal.empty(), "frame generation: refused without enough queues");
   additions.queues = {{.flags = VK_QUEUE_COMPUTE_BIT, .presents = true}};
   planned = Plan(game, additions);
   Check(planned.refusal.empty() && planned.added[0].family == 0, "frame generation: a queue that presents is of a family that can");
   presenting_family = 1;
   Check(!Plan(game, additions).refusal.empty(), "frame generation: refused when none can");
   presenting_family = 0;
   const VkDeviceQueueCreateInfo present_queues[] = {
      game_queues[1], {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 1, .queueCount = 1, .pQueuePriorities = GAME_PRIORITIES}};
   VkDeviceCreateInfo with_transfer = game;
   with_transfer.pQueueCreateInfos = present_queues;
   planned = Plan(with_transfer, {});
   Check(planned.creation.queue_families == std::vector<uint32_t>{0} && planned.creation.compute_families.empty() && planned.creation.other_families == std::vector<uint32_t>{1} && planned.creation.HasGraphics(),
      "queues: a family without graphics and compute is known as one, and shares no image");

   Check(Plan(game, additions, VK_API_VERSION_1_0).refusal.contains("1.1"), "frame generation: refused on a 1.0 instance");
   // As DLSS-G asks for it
   VkPhysicalDeviceBufferDeviceAddressFeaturesEXT ext = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES_EXT, .bufferDeviceAddress = VK_TRUE};
   constexpr const char* EXT_EXTENSION = VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME;
   VkDeviceCreateInfo ext_game = game;
   ext_game.pNext = &ext;
   ext_game.enabledExtensionCount = 1;
   ext_game.ppEnabledExtensionNames = &EXT_EXTENSION;
   const std::vector<const char*> other_extensions = driver_extensions;
   driver_extensions.push_back(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
   additions.features[size_t(UpscalerFeature::BufferDeviceAddress)] = true;
   planned = Plan(ext_game, additions);
   Check(planned.refusal.empty() && planned.creation.replaces_address_extension && planned.creation.Has(UpscalerFeature::BufferDeviceAddress),
      "frame generation: not refused for a game with VK_EXT_buffer_device_address, which is replaced");
   ext.bufferDeviceAddressCaptureReplay = VK_TRUE;
   Check(Plan(ext_game, additions).refusal.contains("bufferDeviceAddress"), "frame generation: refused when that one stays");
   additions.features[size_t(UpscalerFeature::BufferDeviceAddress)] = false;
   driver_extensions = other_extensions;
   missing_feature = UpscalerFeature::Synchronization2;
   Check(Plan(game, additions).refusal.contains("synchronization2"), "frame generation: refused without a feature, which is named");
   missing_feature = UpscalerFeature::Count;
   additions.extensions.push_back(VK_NV_OPTICAL_FLOW_EXTENSION_NAME);
   Check(Plan(game, additions).refusal.contains(VK_NV_OPTICAL_FLOW_EXTENSION_NAME), "frame generation: refused without an extension, which is named");
}
} // namespace

void Log::Write(Level level, std::string_view message)
{
   if (level >= Level::Warning)
      warnings.append(message).append("\n");
}

void CheckDxvkSets()
{
   using Hooks::Vulkan::BindsDxvkThroughSets;
   using Hooks::Vulkan::Function;
   Hooks::Vulkan::Functions events;
   Hooks::Vulkan::SetRequirementOptions({});
   Check(!BindsDxvkThroughSets(false, events), "DXVK's descriptors: its own choice for a module without code at the game's draws");
   events.set(size_t(Function::Copy));
   Check(!BindsDxvkThroughSets(false, events), "DXVK's descriptors: and for one with code at its copies");
   events.set(size_t(Function::Draw));
   Check(BindsDxvkThroughSets(false, events), "DXVK's descriptors: sets for an event of a draw command");
   events.reset();
   Check(BindsDxvkThroughSets(true, events), "DXVK's descriptors: sets for draw callbacks");
   Hooks::Vulkan::SetRequirementOptions({.dxvk_sets = false});
   Check(!BindsDxvkThroughSets(true, events), "DXVK's descriptors: not when the module says no");
   Hooks::Vulkan::SetRequirementOptions({.dxvk_sets = true});
   Check(BindsDxvkThroughSets(false, events), "DXVK's descriptors: sets when the module says so");
   Hooks::Vulkan::SetRequirementOptions({});
}

void CheckOptional()
{
   const auto has = [](const Result& result, const char* extension, VkStructureType type) {
      const bool enabled = std::ranges::contains(result.extensions, extension);
      return enabled && std::ranges::contains(result.chain, type);
   };
   const auto scales = [&](const Result& result) {
      return has(result, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT);
   };
   const auto reports = [&](const Result& result) {
      return has(result, VK_EXT_DEVICE_FAULT_EXTENSION_NAME, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT);
   };
   const auto reports_addresses = [&](const Result& result) {
      return has(result, VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ADDRESS_BINDING_REPORT_FEATURES_EXT);
   };
   const auto has_markers = [](const Result& result) { return std::ranges::contains(result.extensions, VK_AMD_BUFFER_MARKER_EXTENSION_NAME); };
   const auto adds_messages = [] {
      const VkInstanceCreateInfo game = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
      const Hooks::Vulkan::InstanceRequirements requirements(game, needs, GetInstanceProc);
      const VkInstanceCreateInfo* const info = requirements.Get();
      return info && info->enabledExtensionCount == 1 && std::strcmp(info->ppEnabledExtensionNames[0], VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0;
   };
   driver_extensions = {
      VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME, VK_EXT_DEVICE_FAULT_EXTENSION_NAME, VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME, VK_AMD_BUFFER_MARKER_EXTENSION_NAME};
   Check(!Create(nullptr, {VK_KHR_SWAPCHAIN_EXTENSION_NAME}).changed, "optional: neither scaling nor the report of a lost device unless asked for");
   Check(!adds_messages(), "optional: no VK_EXT_debug_utils for the instance unless asked for");
   needs.scales_swapchains = true;
   Check(!Create(nullptr).changed, "optional: no scaling without a swapchain");
   Result result = Create(nullptr, {VK_KHR_SWAPCHAIN_EXTENSION_NAME});
   Check(scales(result) && !reports(result), "optional: scaling with a swapchain");
   needs.scales_swapchains = false;
   needs.reports_lost_device = true;
   result = Create(nullptr);
   Check(reports(result) && !scales(result), "optional: the fault report");
   Check(reports_addresses(result), "optional: with the objects' addresses");
   Check(has_markers(result), "optional: with the markers of the GPU's progress");
   Check(adds_messages(), "optional: with VK_EXT_debug_utils for the instance, which the addresses come through");
   driver_extensions.push_back(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
   Check(!Create(nullptr).address_on, "optional: no buffer addresses where the driver tells of buffers");
   needs.keeps_buffer_addresses = true;
   Check(Create(nullptr).address_on, "optional: with buffer addresses where it doesn't");
   needs.keeps_buffer_addresses = false;
   has_debug_utils = false;
   result = Create(nullptr);
   Check(reports(result) && has_markers(result) && !reports_addresses(result), "optional: no addresses from an instance without VK_EXT_debug_utils");
   has_debug_utils = true;
   needs.scales_swapchains = true;
   optional_supported = false;
   result = Create(nullptr, {VK_KHR_SWAPCHAIN_EXTENSION_NAME});
   Check(result.chain.empty() && !reports(result) && !reports_addresses(result) && !scales(result), "optional: the driver has the extensions without their features");
   Check(has_markers(result), "optional: the markers have no feature");
   optional_supported = true;
   driver_extensions.clear();
   Check(!Create(nullptr, {VK_KHR_SWAPCHAIN_EXTENSION_NAME}).changed, "optional: the driver has no such extensions");
   needs.scales_swapchains = false;
   needs.reports_lost_device = false;
}

// A game with VK_EXT_buffer_device_address, which excludes the KHR version that DLSS needs
void CheckReplacedAddresses()
{
   constexpr VkStructureType EXT_TYPE = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES_EXT, KHR_TYPE = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES;
   const std::vector<const char*> game_extensions = {VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME};
   const auto is_replaced = [&](const Result& result) {
      return result.changed && result.has_extension && result.address_on && result.creation.replaces_address_extension && result.creation.Has(UpscalerFeature::BufferDeviceAddress) &&
         !std::ranges::contains(result.extensions, VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME) && !std::ranges::contains(result.chain, EXT_TYPE) &&
         std::ranges::count(result.extensions, VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME) == 1 && warnings.empty();
   };
   const auto is_kept = [](const Result& result) {
      return !result.has_extension && !result.address_on && !result.creation.replaces_address_extension && !result.creation.Has(UpscalerFeature::BufferDeviceAddress) &&
         std::ranges::contains(result.extensions, VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
   };
   VkPhysicalDeviceBufferDeviceAddressFeaturesEXT ext = {.sType = EXT_TYPE, .bufferDeviceAddress = VK_TRUE};
   Hooks::Vulkan::SetRequirementOptions({});
   Result result = Create(&ext, game_extensions);
   Check(!result.changed && is_kept(result), "EXT addresses: the game's stay for a module without upscalers");
   Hooks::Vulkan::SetRequirementOptions({.upscalers = true});

   Check(is_replaced(Create(nullptr, game_extensions)), "EXT addresses: replaced without a structure of the game");
   auto game = ext;
   result = Create(&ext, game_extensions);
   Check(is_replaced(result) && result.chain == std::vector{KHR_TYPE} && !result.several_devices_on, "EXT addresses: replaced, the KHR version's structure in the place of the game's");
   Check(IsSame(ext, game), "EXT addresses: the game's structure isn't written to");
   ext.bufferDeviceAddress = VK_FALSE;
   Check(is_replaced(Create(&ext, game_extensions)) && !ext.bufferDeviceAddress, "EXT addresses: replaced where the game has the feature off");
   ext.bufferDeviceAddress = VK_TRUE;

   // Ahead of it, behind it, and both
   VkPhysicalDevice16BitStorageFeatures first = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES, .pNext = &ext};
   VkBaseInStructure unknown = {.sType = VkStructureType(1999999000)};
   ext.pNext = &unknown;
   game = ext;
   const auto game_first = first;
   result = Create(&first, game_extensions);
   Check(is_replaced(result) && result.chain == std::vector{first.sType, KHR_TYPE, unknown.sType} && result.structures[2] == &unknown, "EXT addresses: replaced in the middle of the chain");
   Check(IsSame(ext, game) && IsSame(first, game_first), "EXT addresses: neither the structure nor the one ahead of it is written to");

   VkPhysicalDeviceVulkan12Features features12;
   std::memset(&features12, 0, sizeof(features12));
   features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
   ext.pNext = nullptr;
   ext.bufferDeviceAddressMultiDevice = VK_TRUE;
   features12.pNext = &ext;
   game = ext;
   VkPhysicalDeviceVulkan12Features game12 = features12;
   result = Create(&features12, game_extensions);
   Check(is_replaced(result) && result.chain == std::vector{features12.sType} && result.several_devices_on, "EXT addresses: in the game's Vulkan 1.2 features ahead of them, with bufferDeviceAddressMultiDevice");
   Check(IsSame(features12, game12) && IsSame(ext, game), "EXT addresses: the Vulkan 1.2 features aren't written to");
   features12.pNext = &unknown;
   ext.pNext = &features12;
   first.pNext = &ext;
   game = ext;
   game12 = features12;
   result = Create(&first, game_extensions);
   Check(is_replaced(result) && result.chain == std::vector{first.sType, features12.sType, unknown.sType} && result.several_devices_on, "EXT addresses: in the Vulkan 1.2 features behind them");
   Check(IsSame(features12, game12) && IsSame(ext, game) && first.pNext == &ext, "EXT addresses: nor when they come later");
   VkPhysicalDeviceBufferDeviceAddressFeatures khr = {.sType = KHR_TYPE, .pNext = &ext};
   ext.pNext = nullptr;
   result = Create(&khr, game_extensions);
   Check(is_replaced(result) && result.chain == std::vector{KHR_TYPE} && result.several_devices_on && !khr.bufferDeviceAddress, "EXT addresses: next to the KHR version's structure, one is left");
   result = Create(&ext, game_extensions);
   Check(is_replaced(result) && result.several_devices_on, "EXT addresses: replaced with bufferDeviceAddressMultiDevice");

   // Where they stay, with the game's chain as it is
   const auto stays = [&](const void* chain, const char* name, bool warns = true) {
      const Result kept = Create(chain, game_extensions);
      Check(is_kept(kept) && (!chain || kept.structures[0] == chain) && warnings.contains(VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME) == warns, name);
   };
   several_devices_supported = false;
   stays(&ext, "EXT addresses: stay when the KHR version doesn't have bufferDeviceAddressMultiDevice");
   several_devices_supported = true;
   ext.bufferDeviceAddressMultiDevice = VK_FALSE;
   ext.bufferDeviceAddressCaptureReplay = VK_TRUE;
   stays(&ext, "EXT addresses: stay for a game that captures them");
   ext.bufferDeviceAddressCaptureReplay = VK_FALSE;
   unknown.pNext = reinterpret_cast<const VkBaseInStructure*>(&ext);
   stays(&unknown, "EXT addresses: stay behind an unknown structure");
   ext.pNext = &unknown;
   unknown.pNext = reinterpret_cast<const VkBaseInStructure*>(&features12);
   features12.pNext = nullptr;
   stays(&ext, "EXT addresses: stay when the Vulkan 1.2 features are behind an unknown structure");
   ext.pNext = nullptr;
   // The chain has a structure of Luma ahead by then
   ext.pNext = &unknown;
   needs.scales_swapchains = true;
   driver_extensions = {VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME};
   result = Create(&ext, {VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME, VK_KHR_SWAPCHAIN_EXTENSION_NAME});
   Check(is_kept(result) && result.ext_address_on && !features12.bufferDeviceAddress &&
         result.chain == std::vector{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT, EXT_TYPE, unknown.sType, features12.sType},
      "EXT addresses: stay with their feature when Luma's own structures are ahead of the chain");
   needs.scales_swapchains = false;
   driver_extensions = {VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
   ext.pNext = nullptr;
   address_supported = false;
   stays(&ext, "EXT addresses: stay when the device doesn't have the KHR version's feature");
   address_supported = true;
   driver_extensions = {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
   stays(&ext, "EXT addresses: stay when the device doesn't have the KHR version");
   driver_extensions = {VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
   card_vendor = 0x1002;
   stays(&ext, "EXT addresses: stay on a card without DLSS", false);
   needs.reports_lost_device = needs.keeps_buffer_addresses = true;
   driver_extensions.push_back(VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME);
   result = Create(&ext, game_extensions);
   Check(result.has_extension && result.address_on && result.creation.replaces_address_extension, "EXT addresses: replaced there for the report of a lost device");
   needs.reports_lost_device = needs.keeps_buffer_addresses = false;
   card_vendor = 0x10DE;
   driver_extensions = {VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
   Check(!Create(&ext, game_extensions, VK_API_VERSION_1_0).creation.replaces_address_extension, "EXT addresses: stay with a 1.0 instance");
   Check(!Create(nullptr).creation.replaces_address_extension && !Create(nullptr, {VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME}).creation.replaces_address_extension,
      "a game without the EXT version has nothing replaced");
}

int main()
{
   CheckOptional();
   driver_extensions = {VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
   // Newer than Luma's headers
   VkBaseInStructure unknown = {.sType = VkStructureType(1999999000)};

   Check(!Create(nullptr).changed, "nothing is added when nothing is asked for");
   Hooks::Vulkan::SetRequirementOptions({.upscalers = true});

   Result result = Create(nullptr);
   Check(result.has_extension && result.address_on && result.chain.size() == 1, "no structure of the game: Luma's own");
   result = Create(&unknown);
   Check(result.has_extension && result.address_on && result.structures.back() == &unknown, "Luma's own goes ahead of the game's unknown structure");

   // Zeroed whole, for the padding
   VkPhysicalDeviceVulkan13Features features13;
   std::memset(&features13, 0, sizeof(features13));
   features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
   features13.dynamicRendering = VK_TRUE;
   VkPhysicalDeviceVulkan12Features features12;
   std::memset(&features12, 0, sizeof(features12));
   features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
   features12.pNext = &features13;
   features12.timelineSemaphore = VK_TRUE;
   const VkPhysicalDeviceVulkan12Features game12 = features12;
   result = Create(&features12);
   Check(result.has_extension && result.address_on, "off in the game's Vulkan 1.2 features: turned on");
   Check(IsSame(features12, game12) && result.structures[0] != &features12, "the game's own structure isn't written to");
   Check(result.chain == std::vector{features12.sType, features13.sType} && result.structures[1] == &features13, "the rest of the chain is the game's");

   VkLayerDeviceCreateInfo loader = {.sType = VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO, .pNext = &features12, .function = VK_LAYER_LINK_INFO};
   VkLayerDeviceLink link = {};
   loader.u.pLayerInfo = &link;
   const VkLayerDeviceCreateInfo game_loader = loader;
   result = Create(&loader);
   Check(result.address_on && result.chain == std::vector{loader.sType, features12.sType, features13.sType}, "behind the loader's structure: turned on, in the same order");
   Check(IsSame(loader, game_loader) && loader.pNext == &features12, "the loader's structure isn't written to");

   unknown.pNext = reinterpret_cast<const VkBaseInStructure*>(&features12);
   result = Create(&unknown);
   Check(!result.has_extension && !result.address_on && !warnings.empty(), "behind an unknown structure: no extension, and a warning");
   Check(result.structures[0] == &unknown && result.structures[1] == &features12, "behind an unknown structure: the game's chain");
   features12.bufferDeviceAddress = VK_TRUE;
   result = Create(&unknown);
   Check(result.has_extension && result.structures[1] == &features12 && warnings.empty(), "on in the game's: nothing is copied");

   VkPhysicalDeviceBufferDeviceAddressFeatures khr = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES, .pNext = &features13};
   result = Create(&khr, {VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME});
   Check(result.address_on && result.chain.size() == 2 && !khr.bufferDeviceAddress, "off in the extension's own structure: turned on in a copy");

   CheckReplacedAddresses();
   Check(!Create(nullptr, {}, VK_API_VERSION_1_0).changed, "a 1.0 instance: nothing");
   address_supported = false;
   result = Create(nullptr);
   Check(!result.has_extension && result.chain.empty(), "the driver has no such feature: no extension");
   address_supported = true;
   driver_extensions = {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
   Check(Create(nullptr).chain.empty(), "the driver has no such extension: no feature");
   driver_extensions.push_back(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);

   needs.upgrades_images = true;
   features12.bufferDeviceAddress = VK_FALSE;
   VkPhysicalDeviceFeatures2 features2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
   features2.features.samplerAnisotropy = VK_TRUE;
   features13.pNext = &features2;
   result = Create(&features12);
   Check(result.storage_on && result.storage_reported && result.address_on, "both features, the storage one behind others");
   Check(!features2.features.shaderStorageImageWriteWithoutFormat && !features12.bufferDeviceAddress && features13.pNext == &features2, "both features: the game's aren't written to");
   Check(result.chain == std::vector{features12.sType, features13.sType, features2.sType}, "both features: each structure once");
   Hooks::Vulkan::SetRequirementOptions({});
   result = Create(nullptr);
   Check(result.storage_on && result.storage_reported, "storage without a format, no features of the game");
   unknown.pNext = reinterpret_cast<const VkBaseInStructure*>(&features2);
   result = Create(&unknown);
   Check(!result.storage_on && !result.storage_reported && !warnings.empty(), "storage without a format behind an unknown structure: not reported, and a warning");
   storage_supported = false;
   Check(!Create(&features2).storage_reported, "storage without a format: the driver has none");

   // The same way for what Luma's own passes and samplers need
   storage_supported = true;
   needs.upgrades_images = false;
   needs.draws = true;
   features2.features.samplerAnisotropy = VK_FALSE;
   VkPhysicalDeviceVulkan11Features features11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &features2};
   result = Create(&features11);
   Check(result.anisotropy_reported && result.storage_on && !features2.features.samplerAnisotropy && result.chain.size() == 2, "Luma's samplers: on in a copy, behind another structure");
   Check(!result.sample_shading_reported, "what the driver hasn't isn't asked for");
   Check(Create(nullptr).anisotropy_reported && Create(&features11).anisotropy_reported, "the same for a module's draw callbacks");
   Check(Create(nullptr).creation.pixel_shader_writes, "what its pixel shaders write needs a feature too");
   Check(Create(nullptr).creation.shaders.pixel_shader_writes && Create(nullptr).creation.shaders.max_render_targets == 5, "patched shaders: what Luma turned on, and the card's limit");
   {
      // By an extension that both versions take in
      const std::string wanted[] = {"SPV_EXT_shader_viewport_index_layer"};
      const auto is_missing = [&] { return !Hooks::Vulkan::FindMissing(Create(nullptr, {}, VK_API_VERSION_1_2).creation.shaders, {}, wanted, {}).empty(); };
      Check(!is_missing() && Create(nullptr, {}, VK_API_VERSION_1_1).creation.shaders.subgroup_stages == VK_SHADER_STAGE_COMPUTE_BIT, "patched shaders: the instance's version, with the card's subgroups");
      card_version = VK_API_VERSION_1_1;
      Check(is_missing(), "patched shaders: an older card's version");
      card_version = VK_API_VERSION_1_3;
      Check(Create(nullptr, {}, VK_API_VERSION_1_0).creation.shaders.subgroup_stages == 0, "patched shaders: no subgroups below Vulkan 1.1");
   }
   needs.draws = false;

   VkPhysicalDeviceDescriptorBufferFeaturesEXT buffers = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT, .descriptorBuffer = VK_TRUE};
   features11.pNext = &buffers;
   result = Create(&features11, {VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME});
   Check(result.pushes_on && result.pushes_reported && !buffers.descriptorBufferPushDescriptors, "descriptor buffers: pushes next to them, in a copy");

   // VkPhysicalDeviceDescriptorHeapFeaturesEXT, as DXVK has them
   struct
   {
      VkStructureType sType = VkStructureType(1000135009);
      const void* pNext = nullptr;
      VkBool32 descriptorHeap = VK_FALSE;
      VkBool32 descriptorHeapCaptureReplay = VK_TRUE;
   } newer;

   newer.pNext = &buffers;
   result = Create(&newer, {VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME});
   Check(result.pushes_on && result.pushes_reported && !buffers.descriptorBufferPushDescriptors && newer.pNext == &buffers, "descriptor buffers behind a structure newer than the headers: pushes in a copy");
   Check(result.structures[0] != &newer && static_cast<const decltype(newer)*>(result.structures[0])->descriptorHeapCaptureReplay, "the newer structure is copied whole");
   unknown.pNext = reinterpret_cast<const VkBaseInStructure*>(&buffers);
   result = Create(&unknown, {VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME});
   Check(!result.pushes_on && !result.pushes_reported && !warnings.empty(), "descriptor buffers behind an unknown structure: not reported, and a warning");
   buffers.descriptorBufferPushDescriptors = VK_TRUE;
   Check(Create(&unknown, {VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME}).pushes_reported && warnings.empty(), "the game's own pushes: nothing is copied");
   result = Create(&buffers, {VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME});
   Check(!result.changed && result.pushes_reported, "a device with the game's own pushes and nothing of Luma's");

   // Each of the upscalers' features, alone on the device
   Hooks::Vulkan::SetRequirementOptions({.upscalers = true});
   features11.pNext = nullptr;
   features12.pNext = nullptr;
   features13.pNext = nullptr;
   features12.timelineSemaphore = VK_FALSE;
   std::vector<Hooks::Vulkan::UpscalerFeatureInfo> upscaler_features;
   Hooks::Vulkan::UpscalerFeatures upscaler_bits;
   for (const Hooks::Vulkan::UpscalerFeatureInfo& feature : Hooks::Vulkan::UPSCALER_FEATURES)
   {
      if (!(feature.sdks & ~(Hooks::Vulkan::REFLEX | Hooks::Vulkan::SR_BRIDGE)))
         continue; // Reflex's, frame generation's own, and the 32 bit bridge's, which this test is built without
      upscaler_features.push_back(feature);
      upscaler_bits[size_t(feature.feature)] = true;
   }
   for (const Hooks::Vulkan::UpscalerFeatureInfo& feature : upscaler_features)
   {
      driver_extensions = {feature.extension};
      Hooks::Vulkan::UpscalerFeatures all;
      for (const Hooks::Vulkan::UpscalerFeatureInfo& other : upscaler_features)
         all[size_t(other.feature)] = std::strcmp(other.extension, feature.extension) == 0;
      const Result with = Create(nullptr);
      const bool with_extension = with.upscaler_features == all && with.creation.supported_features == all && warnings.empty();
      missing_feature = feature.feature;
      address_supported = feature.feature != UpscalerFeature::BufferDeviceAddress;
      Hooks::Vulkan::UpscalerFeatures rest = all;
      rest[size_t(feature.feature)] = false;
      const Result without = Create(nullptr);
      missing_feature = UpscalerFeature::Count;
      address_supported = true;
      const bool is_missing = without.upscaler_features == rest && without.extensions.size() == (rest.any() ? 1 : 0);
      // In the game's structure of a Vulkan version, or in the extension's own
      bool in_core = true;
      if (feature.core_type != VK_STRUCTURE_TYPE_MAX_ENUM)
      {
         void* const core = feature.core_type == features11.sType ? static_cast<void*>(&features11) : feature.core_type == features12.sType ? static_cast<void*>(&features12)
                                                                                                                                            : &features13;
         Hooks::Vulkan::GetFeature(core, feature.core_offset) = VK_FALSE;
         const Result with_core = Create(core);
         in_core = with_core.upscaler_features == all && with_core.chain.size() == 1 && with_core.structures[0] != core &&
            with_core.extensions.empty() == (std::strcmp(feature.extension, VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME) == 0) && !Hooks::Vulkan::GetFeature(core, feature.core_offset);
      }
      alignas(8) std::byte own[1024] = {};
      reinterpret_cast<VkBaseOutStructure*>(own)->sType = feature.type;
      const Result with_own = Create(own);
      const bool in_own = with_own.upscaler_features == all && with_own.chain.size() == 1 && !Hooks::Vulkan::GetFeature(static_cast<const void*>(own), feature.offset);
      Check(with_extension && is_missing && in_core && in_own, feature.name);
   }
   driver_extensions.clear();
   for (const Hooks::Vulkan::UpscalerFeatureInfo& feature : upscaler_features)
   {
      if (std::ranges::none_of(driver_extensions, [&](const char* extension) { return std::strcmp(extension, feature.extension) == 0; }))
         driver_extensions.push_back(feature.extension);
   }
   result = Create(nullptr);
   std::vector<VkStructureType> types = result.chain;
   std::ranges::sort(types);
   Check(result.upscaler_features == upscaler_bits && std::ranges::adjacent_find(types) == types.end(), "all the upscalers' features: each structure once");
   features11.pNext = &features12;
   features12.pNext = &features13;
   result = Create(&features11);
   Check(result.upscaler_features == upscaler_bits && std::ranges::none_of(result.chain, [](VkStructureType type) {
      return std::ranges::any_of(Hooks::Vulkan::UPSCALER_FEATURES,
         [&](const Hooks::Vulkan::UpscalerFeatureInfo& feature) { return feature.type == type && feature.core_type != VK_STRUCTURE_TYPE_MAX_ENUM; });
   }),
      "all of them with a game of Vulkan 1.3: no structure is there twice under two names");
   Check(result.storage_on, "storage without a format, for the upscalers");
   Check(result.creation.shader_int16, "16-bit integers, for FSR");
   constexpr std::array NEEDED = {UpscalerFeature::PartiallyBound};
   Check(Hooks::Vulkan::FindMissingFeature(result.creation, Hooks::Vulkan::SDK_FSR, NEEDED).empty(), "FSR: nothing is missing");
   unknown.pNext = reinterpret_cast<const VkBaseInStructure*>(&features11);
   result = Create(&unknown);
   Check(!result.upscaler_features[size_t(UpscalerFeature::Int8)] && result.upscaler_features[size_t(UpscalerFeature::MutableDescriptorType)] &&
         !std::ranges::contains(result.extensions, VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME) && warnings.contains("shaderInt8"),
      "the upscalers' features behind an unknown structure: off, and a warning names them");
   Check(result.creation.supported_features == upscaler_bits && !Hooks::Vulkan::FindMissingFeature(result.creation, Hooks::Vulkan::SDK_FSR, {}).empty(),
      "FSR: a feature the card has and the device wasn't made with is missing");
   missing_feature = UpscalerFeature::CooperativeMatrix;
   result = Create(nullptr);
   Check(Hooks::Vulkan::FindMissingFeature(result.creation, Hooks::Vulkan::SDK_FSR, NEEDED).empty(), "FSR: one the card doesn't have isn't");
   missing_feature = UpscalerFeature::PartiallyBound;
   result = Create(nullptr);
   Check(Hooks::Vulkan::FindMissingFeature(result.creation, Hooks::Vulkan::SDK_FSR, NEEDED) == "descriptorBindingPartiallyBound", "FSR: but one that it needs is");
   missing_feature = UpscalerFeature::Count;
   result = Create(nullptr, {}, VK_API_VERSION_1_0);
   Check(Hooks::Vulkan::FindMissingFeature(result.creation, Hooks::Vulkan::SDK_FSR, NEEDED) == "descriptorBindingPartiallyBound", "FSR: refused on a 1.0 instance, whose device gets none of them");
   VkPhysicalDeviceCooperativeMatrixFeaturesKHR matrices = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
   unknown.pNext = reinterpret_cast<const VkBaseInStructure*>(&matrices);
   result = Create(&unknown);
   Check(!result.upscaler_features[size_t(UpscalerFeature::CooperativeMatrix)] && !result.upscaler_features[size_t(UpscalerFeature::Float8CooperativeMatrix)] &&
         result.upscaler_features[size_t(UpscalerFeature::Float8)],
      "matrices of 8-bit floats aren't turned on without the matrices");

   // What an SDK asks for, against what the device has
   Hooks::Vulkan::DeviceCreation creation;
   VkPhysicalDeviceVulkan12Features wanted12 = {.sType = features12.sType, .shaderInt8 = VK_TRUE};
   VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT wanted_mutable = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT, .pNext = &wanted12, .mutableDescriptorType = VK_TRUE};
   VkPhysicalDeviceFeatures2 wanted = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &wanted_mutable};
   wanted.features.shaderStorageImageWriteWithoutFormat = VK_TRUE;
   // The four bytes after an odd number of booleans are never set
   for (const auto& [structure, size] : {std::pair<void*, size_t>(&wanted12, sizeof(wanted12)), {&wanted_mutable, sizeof(wanted_mutable)}, {&wanted, sizeof(wanted)}})
      Hooks::Vulkan::GetFeature(structure, size - sizeof(VkBool32)) = VK_TRUE;
   std::vector<std::string> missing;
   missing.push_back(Hooks::Vulkan::FindMissingFeature(creation, &wanted));
   creation.storage_write_without_format = true;
   missing.push_back(Hooks::Vulkan::FindMissingFeature(creation, &wanted));
   creation.upscaler_features[size_t(UpscalerFeature::MutableDescriptorType)] = true;
   missing.push_back(Hooks::Vulkan::FindMissingFeature(creation, &wanted));
   creation.upscaler_features[size_t(UpscalerFeature::Int8)] = true;
   missing.push_back(Hooks::Vulkan::FindMissingFeature(creation, &wanted));
   Check(missing == std::vector<std::string>{"shaderStorageImageWriteWithoutFormat", "mutableDescriptorType", "shaderInt8", ""}, "an SDK's features: those the device lacks are named");
   wanted.features.shaderFloat64 = VK_TRUE;
   unknown.pNext = nullptr;
   Check(!Hooks::Vulkan::FindMissingFeature(creation, &wanted).empty() && !Hooks::Vulkan::FindMissingFeature(creation, &unknown).empty(), "an SDK's features Luma doesn't track: missing");
   // In the extension's structure, whose booleans are even, shaderInt8 is the last. An odd number has four bytes after it that nobody sets,
   // also in the structures without a feature that Luma tracks.
   VkPhysicalDeviceShaderFloat16Int8Features wanted_int8 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES, .shaderInt8 = VK_TRUE};
   Check(Hooks::Vulkan::FindMissingFeature(creation, &wanted_int8).empty() && Hooks::Vulkan::FindMissingFeature({}, &wanted_int8) == "shaderInt8", "an SDK's features: the last of a structure");
   VkPhysicalDeviceTransformFeedbackFeaturesEXT untracked_even = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT};
   VkPhysicalDeviceShaderQuadControlFeaturesKHR untracked_odd = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_QUAD_CONTROL_FEATURES_KHR, .pNext = &untracked_even};
   Hooks::Vulkan::GetFeature(static_cast<void*>(&untracked_odd), offsetof(VkPhysicalDeviceShaderQuadControlFeaturesKHR, shaderQuadControl) + sizeof(VkBool32)) = VK_TRUE;
   Check(Hooks::Vulkan::FindMissingFeature(creation, &untracked_odd).empty(), "an SDK's features: what's after a structure's booleans isn't one");
   untracked_even.geometryStreams = VK_TRUE;
   Check(!Hooks::Vulkan::FindMissingFeature(creation, &untracked_odd).empty(), "an SDK's features: the last of a structure Luma doesn't track");

   Hooks::Vulkan::SetRequirementOptions({});
   Check(!Create(nullptr).changed && Create(&features11).upscaler_features.none(), "none of them for a module without super resolution");

   // Reflex
   const std::vector<const char*> game_extensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
   driver_extensions = {VK_NV_LOW_LATENCY_2_EXTENSION_NAME, VK_KHR_PRESENT_ID_EXTENSION_NAME, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME};
   Check(!Create(nullptr, game_extensions).changed, "Reflex: nothing for a module that doesn't want it");
   Hooks::Vulkan::SetRequirementOptions({.low_latency = true});
   result = Create(nullptr, game_extensions);
   Check(result.low_latency && result.extensions.size() == 4 && result.chain.size() == 2, "Reflex: its extension and what that depends on");
   Check(!result.creation.game_present_ids, "Reflex: the IDs of the presents are Luma's");
   result = Create(&features11, game_extensions);
   Check(result.low_latency && result.chain.size() == 4 && !features12.timelineSemaphore, "Reflex: in a copy of the game's features");
   Check(!Create(nullptr).changed, "Reflex: nothing for a device without swapchains");
   {
      driver_revision = 1;
      Check(!Create(nullptr, game_extensions).changed, "Reflex: nothing with the first revision of its extension, whose timings are read in another way");
      std::vector<const char*> own_extensions = driver_extensions;
      own_extensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
      VkPhysicalDevicePresentIdFeaturesKHR present_id = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR, .presentId = VK_TRUE};
      VkPhysicalDeviceTimelineSemaphoreFeatures timeline = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES, .pNext = &present_id, .timelineSemaphore = VK_TRUE};
      Check(!Create(&timeline, own_extensions).low_latency, "Reflex: nor when the game turned it on");
      driver_revision = 2;
      result = Create(&timeline, own_extensions);
      Check(result.low_latency && result.creation.game_present_ids, "Reflex: with the second one it is there then, and the IDs of the presents are the game's");
      Check(Create(nullptr, {VK_KHR_SWAPCHAIN_EXTENSION_NAME, "VK_KHR_present_id2"}).creation.game_present_ids, "Reflex: so are those of the second extension for them");
   }
   Check(!Create(nullptr, game_extensions, VK_API_VERSION_1_0).changed, "Reflex: nothing on a 1.0 instance");
   for (const Hooks::Vulkan::UpscalerFeature feature : {UpscalerFeature::TimelineSemaphore, UpscalerFeature::PresentId})
   {
      missing_feature = feature;
      result = Create(nullptr, game_extensions);
      Check(!result.low_latency && !std::ranges::contains(result.extensions, VK_NV_LOW_LATENCY_2_EXTENSION_NAME), "Reflex: not without a feature it depends on");
   }
   missing_feature = UpscalerFeature::Count;
   driver_extensions.erase(driver_extensions.begin());
   Check(!Create(nullptr, game_extensions).changed, "Reflex: nothing on another vendor's GPU");

   {
      const Watchdog watchdog("queues");
      CheckQueues();
   }
   Hooks::Vulkan::SetRequirementOptions({});
   features11.pNext = features12.pNext = features13.pNext = nullptr;
   CheckAdditions(&features12);
   CheckDxvkSets();

   std::printf("  %d failures\n", failures);
   return failures;
}
