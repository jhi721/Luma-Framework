// Core's frame generation on Vulkan (Effects/FrameGeneration/Vulkan) with a provider that generates nothing and a driver that only notes its calls:
// whose swapchain the provider gets, what a game's other windows change for it, and what the user is told. No Vulkan call leaves this process.

#include <cstdio>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "Compatibility/CompatibilityModule.hpp"
#include "Compatibility/ReShade/Vulkan/VulkanReShade.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Display/DisplayKeys.hpp"
#include "Display/Swapchain.hpp"
#include "Effects/FrameGeneration/FrameGenerationKeys.hpp"
#include "Effects/FrameGeneration/FrameGenerationMigration.hpp"
#include "Effects/FrameGeneration/Vulkan/VulkanFrameGeneration.hpp"
#include "Effects/FrameGeneration/Vulkan/VulkanFrameGenerationProviders.hpp"
#include "Effects/LowLatency/GameFrames.hpp"
#include "Effects/LowLatency/LowLatencyModule.hpp"
#include "Effects/SMAA/SmaaModule.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#include "Game/GameRegistry.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanExportHooks.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Log/Log.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Settings/SettingsStorage.hpp"
#include "Shaders/Shaders.hpp"
#include "System/Modules.hpp"
#include "System/MonitorDisplay.hpp"

using namespace Luma;
using namespace Luma::Effects;
using Hooks::Vulkan::DeviceDispatch;

namespace {
int failures = 0;

void Check(bool passed, const char* what)
{
   std::printf("%s %s\n", passed ? "  ok  " : "FAILED", what);
   failures += passed ? 0 : 1;
}

template <typename Handle>
Handle ToHandle(uint64_t value)
{
   return (Handle)value;
}

const VkSwapchainKHR MAIN = ToHandle<VkSwapchainKHR>(1001), OTHER = ToHandle<VkSwapchainKHR>(2001);
const VkSemaphore READ = ToHandle<VkSemaphore>(3001);

struct
{
   std::shared_ptr<DeviceDispatch> dispatch;
   std::map<std::string, Settings::Value, std::less<>> settings, launch_settings;
   std::vector<Settings::Setting> descriptors;
   std::vector<Settings::Compatibility::Rule> rules;
   Settings::Storage::Migration migration = nullptr;
   Api api = Api::Vulkan; // The game's
   bool compatibility_mode = false;
   bool adds_reshade = false; // Its layer
   std::set<std::string> resources;
   bool native_fg = false; // The game's own
   bool has_inputs = false; // The game tagged them this frame
   FrameInfo frame;
   std::vector<std::string> calls; // The driver's and the provider's
   bool driver_has_turn = false, provider_has_turn = false; // At the last call of each: no other thread's can be on the queue
   uint64_t next_handle = 5000;
   VkSwapchainKHR next_swapchain = VK_NULL_HANDLE; // The driver's next one, null when it refuses
   std::function<void()> on_destroyed; // On another thread, as soon as the driver's swapchain is gone
   std::set<VkSemaphore> semaphores;
   bool has_providers = false; // They can be made
   bool is_layer = false;
   uint32_t vendor = 0x10DE;
   std::vector<std::weak_ptr<const void>> depths; // Of each frame with inputs
   bool are_fences_done = false;
   uint64_t read_value = 0; // READ's
   uint32_t late_waits = 0; // The next waits for a fence that time out
   VkResult read_result = VK_SUCCESS; // Of the waits for READ
   double late_s = 0.0; // How long those took
   std::map<FG::Type, std::string> obstacles; // Of the providers that can't start here
   std::string prepared; // The providers whose SDK was loaded
   bool prepared_early = false; // Before its turn
   uint32_t refresh_rate_calls = 0;
   uint32_t warnings = 0; // In the log
   VkResult fence_result = VK_SUCCESS, submit_result = VK_SUCCESS; // Of the calls that make and submit one
} world;

void Turn(bool on)
{
   world.settings[std::string(FG::Keys::FG_ENABLED.key)] = on;
}

void Pick(FG::Provider provider)
{
   world.settings[std::string(FG::Keys::FG_PROVIDER.key)] = int32_t(provider);
}

// The game starts with these settings
void Launch(FG::Provider provider, bool on = true)
{
   world.settings.clear();
   Pick(provider);
   Turn(on);
   world.launch_settings = world.settings;
}

// Asked on another thread: the lock is a recursive one
bool HasTurn()
{
   bool free = false;
   std::thread([&] {
      std::unique_lock lock(world.dispatch->graphics_queue_use->mutex, std::try_to_lock);
      free = lock.owns_lock();
   }).join();
   return !free;
}

// ---- The provider ----

struct FakeProvider final : FG::Vulkan::Provider
{
   FG::Capabilities capabilities = {.max_generated_frames = 1, .version = "a test"};
   std::string refusal;
   uint32_t swapchains = 0;
   bool asks_for_another = false; // The game's other thread makes a swapchain meanwhile
   VkSwapchainKHR other = VK_NULL_HANDLE;
   std::vector<uint64_t> frame_ids;
   bool had_inputs = false;
   const char* idle_reason = nullptr;
   FG::Type type = FG::Type::FsrFg;
   std::vector<std::string_view> refused_extensions;
   bool knows_read = true;
   uint32_t turned_off = 0;
   bool can_turn_off = true;
   std::string obstacle;

   FG::Type GetType() const override { return type; }

   std::string FindStartObstacle(uint32_t) const override { return obstacle; }

   std::span<const std::string_view> GetRefusedExtensions() const override { return refused_extensions; }

   std::string GetIdleReason() const override { return idle_reason ? idle_reason : ""; }

   std::optional<FG::LowLatencyType> GetLowLatency() const override { return FG::LowLatencyType::Reflex; }

   const FG::Capabilities& GetCapabilities() const override { return capabilities; }

   std::expected<Hooks::Vulkan::DeviceAdditions, std::string> Prepare(VkPhysicalDevice, const Hooks::Vulkan::InstanceDispatch&) override
   {
      world.prepared += FG::GetTypeName(type);
      return {};
   }

   void OnCreateDevice(const DeviceDispatch&, std::span<const Hooks::Vulkan::AddedQueues>) override {}

   std::expected<VkSwapchainKHR, std::string> CreateSwapchain(const VkSwapchainCreateInfoKHR& info, HWND) override
   {
      if (!refusal.empty())
         return std::unexpected(refusal);
      swapchains++;
      if (std::exchange(asks_for_another, false))
         other = FG::Vulkan::CreateSwapchain(*world.dispatch, info, ToHandle<HWND>(2));
      return MAIN;
   }

   void DestroySwapchain() override { world.calls.push_back("the swapchain goes"); }

   VkResult GetImages(uint32_t*, VkImage*) override { return VK_SUCCESS; }

   VkResult Acquire(uint64_t, VkSemaphore, VkFence, uint32_t*) override { return VK_SUCCESS; }

   VkResult Present(VkQueue, const VkPresentInfoKHR&) override
   {
      world.calls.push_back("provider");
      world.provider_has_turn = HasTurn();
      return VK_SUCCESS;
   }

   void SetHdrMetadata(const VkHdrMetadataEXT&) override {}

   VkResult WaitIdle() override { return VK_SUCCESS; }

   bool BeginFrame(const FG::Vulkan::FrameRequest& frame) override
   {
      frame_ids.push_back(frame.frame_id);
      had_inputs = frame.inputs.depth && frame.inputs.motion_vectors;
      idle_reason = frame.idle_reason;
      return frame.config.generate;
   }

   FG::Vulkan::PresentResult EndFrame(uint64_t) override
   {
      if (!knows_read)
         return {.knows_read = false};
      return {.frames = 2, .inputs_ready = READ, .inputs_value = frame_ids.size()};
   }

   std::vector<uint64_t> started_ids;
   std::function<void()> on_start; // Once

   void StartFrame(uint64_t frame_id) override
   {
      started_ids.push_back(frame_id);
      if (const std::function<void()> run = std::exchange(on_start, nullptr))
         run();
   }

   bool TurnOff() override
   {
      turned_off++;
      return can_turn_off;
   }
};

// ---- The driver ----

VkResult VKAPI_CALL QueuePresent(VkQueue, const VkPresentInfoKHR*)
{
   world.calls.push_back("driver");
   world.driver_has_turn = HasTurn();
   return VK_SUCCESS;
}

VkResult VKAPI_CALL WaitSemaphores(VkDevice, const VkSemaphoreWaitInfo* info, uint64_t)
{
   world.calls.push_back(info->pSemaphores[0] == READ ? "wait " + std::to_string(info->pValues[0]) : "wait for another");
   return world.read_result;
}

VkResult VKAPI_CALL WaitForFences(VkDevice, uint32_t, const VkFence*, VkBool32, uint64_t timeout_ns)
{
   if (world.late_waits == 0)
   {
      world.calls.push_back("fence");
      return VK_SUCCESS;
   }
   world.late_waits--;
   world.late_s += timeout_ns / 1e9;
   world.calls.push_back("fence, too late");
   return VK_TIMEOUT;
}

VkResult VKAPI_CALL QueueSubmit(VkQueue, uint32_t count, const VkSubmitInfo* submits, VkFence)
{
   if (world.submit_result != VK_SUCCESS)
      return world.submit_result;
   for (const VkSubmitInfo& submit : std::span(submits, count))
      world.calls.push_back(std::ranges::contains(std::span(submit.pWaitSemaphores, submit.waitSemaphoreCount), READ) ? "queue waits" : "queue does something else");
   return VK_SUCCESS;
}

VkResult VKAPI_CALL CreateFenceFake(VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*, VkFence* fence)
{
   if (world.fence_result != VK_SUCCESS)
      return world.fence_result;
   *fence = ToHandle<VkFence>(world.next_handle++);
   return VK_SUCCESS;
}

VkResult VKAPI_CALL CreateSwapchainFake(VkDevice, const VkSwapchainCreateInfoKHR*, const VkAllocationCallbacks*, VkSwapchainKHR* swapchain)
{
   *swapchain = world.next_swapchain;
   return world.next_swapchain != VK_NULL_HANDLE ? VK_SUCCESS : VK_ERROR_UNKNOWN;
}

void VKAPI_CALL DestroySwapchainFake(VkDevice, VkSwapchainKHR, const VkAllocationCallbacks*)
{
   if (world.on_destroyed)
      std::exchange(world.on_destroyed, nullptr)();
}

// A device made for the provider, and what the game's main thread does with it
struct Game
{
   FakeProvider* provider = nullptr;

   Game()
   {
      Launch(FG::Provider::Auto);
      world.calls.clear();
      world.has_inputs = false;
      world.frame = {};
      world.depths.clear();
      world.are_fences_done = false;
      world.read_value = 0;
      world.dispatch = std::make_shared<DeviceDispatch>();
      DeviceDispatch& dispatch = *world.dispatch;
      dispatch.device = ToHandle<VkDevice>(11);
      dispatch.graphics_queue_family = 0;
      dispatch.create_swapchain = CreateSwapchainFake;
      dispatch.destroy_swapchain = DestroySwapchainFake;
      dispatch.get_swapchain_images = [](VkDevice, VkSwapchainKHR, uint32_t* count, VkImage*) {
         *count = 3;
         return VK_SUCCESS;
      };
      dispatch.queue_present = QueuePresent;
      dispatch.device_wait_idle = [](VkDevice) {
         world.driver_has_turn = HasTurn();
         return VK_SUCCESS;
      };
      dispatch.functions.QueueWaitIdle = [](VkQueue) {
         world.calls.push_back("queue idle");
         return VK_SUCCESS;
      };
      dispatch.functions.WaitSemaphores = WaitSemaphores;
      dispatch.functions.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t* value) {
         *value = world.read_value;
         return VK_SUCCESS;
      };
      dispatch.functions.CreateFence = CreateFenceFake;
      dispatch.functions.CreateSemaphore = [](VkDevice, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*, VkSemaphore* semaphore) {
         *semaphore = ToHandle<VkSemaphore>(world.next_handle++);
         world.semaphores.insert(*semaphore);
         return VK_SUCCESS;
      };
      dispatch.functions.DestroySemaphore = [](VkDevice, VkSemaphore semaphore, const VkAllocationCallbacks*) { world.semaphores.erase(semaphore); };
      dispatch.functions.DestroyFence = [](VkDevice, VkFence, const VkAllocationCallbacks*) {};
      dispatch.functions.GetFenceStatus = [](VkDevice, VkFence) { return world.are_fences_done ? VK_SUCCESS : VK_NOT_READY; };
      dispatch.functions.ResetFences = [](VkDevice, uint32_t, const VkFence*) { return VK_SUCCESS; };
      dispatch.functions.WaitForFences = WaitForFences;
      dispatch.functions.QueueSubmit = QueueSubmit;
      auto created = std::make_unique<FakeProvider>();
      provider = created.get();
      FG::Vulkan::DevicePlan plan;
      plan.provider = std::move(created);
      FG::Vulkan::OnCreateDevice(world.dispatch->device, std::move(plan), {});
   }

   ~Game()
   {
      FG::Vulkan::Suspend(*world.dispatch);
      FG::Vulkan::OnDestroyDevice(*world.dispatch);
      world.dispatch.reset();
   }

   VkSwapchainKHR Create(uint64_t window = 1)
   {
      const VkSwapchainCreateInfoKHR info = {
         .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .imageFormat = VK_FORMAT_A2B10G10R10_UNORM_PACK32, .imageExtent = {1920, 1080}};
      return FG::Vulkan::CreateSwapchain(*world.dispatch, info, ToHandle<HWND>(window));
   }

   void Destroy() { world.dispatch->destroy_swapchain(world.dispatch->device, MAIN, nullptr); }

   // What Luma's part of a present does before the driver's (VulkanHandlers)
   void Update(VkSwapchainKHR swapchain)
   {
      const bool ends_frame = FG::Vulkan::EndsFrame(*world.dispatch, {&swapchain, 1});
      FG::Vulkan::UpdateAtPresent(*world.dispatch, {&swapchain, 1});
      if (ends_frame)
         world.has_inputs = false;
   }

   void Present(VkSwapchainKHR swapchain, VkQueue queue = VK_NULL_HANDLE)
   {
      const uint32_t image = 0;
      const VkPresentInfoKHR info = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .swapchainCount = 1, .pSwapchains = &swapchain, .pImageIndices = &image};
      world.dispatch->queue_present(queue, &info);
   }

   // What the user is told after a present
   std::string GetReason()
   {
      Update(MAIN);
      Present(MAIN);
      return FG::GetRuntimeInfo().unavailable_reason;
   }
};

std::unique_ptr<FG::Vulkan::Provider> CreateFake(FG::Type type, std::vector<std::string_view> refused_extensions)
{
   if (!world.has_providers)
      return nullptr;
   auto created = std::make_unique<FakeProvider>();
   created->type = type;
   created->refused_extensions = std::move(refused_extensions);
   created->obstacle = world.obstacles[type];
   return created;
}

// ---- Tests ----

Hooks::Vulkan::InstanceDispatch CreateInstance()
{
   Hooks::Vulkan::InstanceDispatch instance;
   instance.get_physical_device_properties = [](VkPhysicalDevice, VkPhysicalDeviceProperties* properties) { *properties = {.vendorID = world.vendor}; };
   return instance;
}

// The names of the providers for a device of the instance, each of which gets its turn
std::string Plan(const Hooks::Vulkan::InstanceDispatch& instance, std::vector<const char*> extensions = {})
{
   extensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
   const VkDeviceCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .enabledExtensionCount = uint32_t(extensions.size()), .ppEnabledExtensionNames = extensions.data()};
   std::string types;
   world.prepared.clear();
   std::vector<FG::Vulkan::DevicePlan> plans = FG::Vulkan::PlanDevice(VK_NULL_HANDLE, &instance, info);
   world.prepared_early = !world.prepared.empty();
   for (FG::Vulkan::DevicePlan& found : plans)
   {
      if (FG::Vulkan::Prepare(found, VK_NULL_HANDLE, instance))
         types += FG::GetTypeName(found.provider->GetType());
   }
   return types;
}

// At the next present of a device without a provider
std::string GetPlanReason()
{
   FG::Vulkan::UpdateAtPresent(DeviceDispatch(), {});
   return FG::GetRuntimeInfo().unavailable_reason;
}

// What DXVK doesn't find on the device, and what a game that uses it all the same is told
void TestExtensions()
{
   std::printf("the extensions\n");
   const Hooks::Vulkan::InstanceDispatch instance = CreateInstance();
   const auto get_hidden = [&](FG::Provider provider, bool on = true) {
      Launch(provider, on);
      std::string hidden;
      for (const std::string_view extension : {"VK_wait", "VK_id"})
      {
         if (std::ranges::contains(FG::Vulkan::GetHiddenExtensions(VK_NULL_HANDLE, instance), extension))
            hidden += extension;
      }
      return hidden;
   };
   Check(get_hidden(FG::Provider::Auto).empty(), "none is hidden in a build without a provider");
   world.has_providers = true;
   Check(get_hidden(FG::Provider::Auto) == "VK_waitVK_id", "those of each provider that Auto may take");
   Check(get_hidden(FG::Provider::DlssG) == "VK_wait", "those of the picked provider alone");
   Check(get_hidden(FG::Provider::DlssG, false).empty(), "none when frame generation is off");
   world.native_fg = true;
   Check(get_hidden(FG::Provider::Auto).empty(), "none with the game's own frame generation");
   world.native_fg = false;
   world.is_layer = true;
   Check(get_hidden(FG::Provider::Auto).empty(), "none when Luma is a layer, which generates nothing");
   world.is_layer = false;
   get_hidden(FG::Provider::Auto);
   Check(Plan(instance) == "DLSS-GXeSS-FGFSR FG", "every provider for a game that uses none of them, in D3D's order for the card");
   Check(!world.prepared_early && world.prepared == "DLSS-GXeSS-FGFSR FG", "each SDK is loaded when its provider's turn comes: another vendor's may not be needed");
   Check(Plan(instance, {"VK_id"}) == "DLSS-G" && GetPlanReason() == "FSR FG isn't available, the game uses VK_id", "one that refuses a game's extension is left out, with the reason");
   Check(Plan(instance, {"VK_other", "VK_wait"}).empty() && GetPlanReason() == "FSR FG isn't available, the game uses VK_wait", "none for a game that waits for its presents, with the reason");
   world.obstacles = {{FG::Type::XeSSFG, "no library"}};
   Check(get_hidden(FG::Provider::Auto) == "VK_waitVK_id", "with FSR's library there, FSR's are hidden behind DLSS-G too");
   world.obstacles[FG::Type::FsrFg] = "no library";
   Check(get_hidden(FG::Provider::Auto) == "VK_wait", "one that can't start here hides nothing");
   Check(Plan(instance, {"VK_id"}) == "DLSS-G" && GetPlanReason() == "FSR FG isn't available, no library" && world.prepared == "DLSS-G", "nor is it tried, and the reason is why it can't start");
   world.obstacles[FG::Type::DlssG] = "no library";
   Check(get_hidden(FG::Provider::Auto).empty(), "none is hidden when nothing can start");
   world.obstacles.clear();
   world.has_providers = false;
}

// NVIDIA's presents would hang where the driver knows of DXVK
void TestDxvk()
{
#if defined(LUMA_USE_FG_BRIDGE)
   constexpr const char *ALL_ON_NVIDIA = "DLSS-GFSR FG", *TOLD_ON_NVIDIA = "", *ALL_ON_AMD = "FSR FGDLSS-G", *LAST = "FSR FG";
#else
   constexpr const char *ALL_ON_NVIDIA = "DLSS-GXeSS-FGFSR FG", *TOLD_ON_NVIDIA = "XeSS-FGFSR FG", *ALL_ON_AMD = "FSR FGXeSS-FGDLSS-G", *LAST = "DLSS-G";
#endif
   Launch(FG::Provider::Auto);
   world.has_providers = true;
   Hooks::Vulkan::InstanceDispatch instance = CreateInstance();
   instance.is_dxvk = true;
   const std::string reason = std::string(LAST) + " isn't available, it was picked after the game's start: restart the game";
   Check(Plan(instance) == TOLD_ON_NVIDIA && GetPlanReason() == reason, "DXVK: none that would hang on NVIDIA's GPU where the driver knows of it, with the reason");
   world.vendor = 0x1002;
   Check(Plan(instance) == ALL_ON_AMD, "DXVK: on AMD's they can start");
   world.vendor = 0x10DE;
   instance.is_dxvk_untold = true;
   Check(Plan(instance) == ALL_ON_NVIDIA, "DXVK: and on NVIDIA's where the driver doesn't");
   const VkApplicationInfo application = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pEngineName = "DXVK"};
   Check(FG::Vulkan::AdaptApplication(application, true, false).has_value(), "DXVK: the driver isn't told of it when one that would hang may start");
   Check(!FG::Vulkan::AdaptApplication(application, false, false), "DXVK: it is as a layer, without Luma's output");
   world.obstacles = {{FG::Type::DlssG, "no library"}, {FG::Type::FsrFg, "no library"}};
   Check(!FG::Vulkan::AdaptApplication(application, true, false), "DXVK: it is when none can");
   world.obstacles[FG::Type::XeSSFG] = "no library"; // Else the driver has to present when it can't start
   Check(!FG::Vulkan::AdaptApplication(application, true, true), "DXVK: nor when Luma picks the output and presents through DXGI, which keeps its HDR");
   Check(FG::Vulkan::AdaptApplication(application, false, true).has_value(), "DXVK: it isn't as a layer, where the driver presents and the HDR would be lost");
   world.adds_reshade = true;
   Check(FG::Vulkan::AdaptApplication(application, true, true).has_value(), "DXVK: nor with ReShade's layer, which gets nothing of DXGI's");
   world.adds_reshade = false;
   world.obstacles.clear();
   world.has_providers = false;
}

void TestCreation()
{
   {
      Game game;
      Turn(false);
      const bool made = game.Create() == MAIN;
      const auto generates = [&] {
         world.has_inputs = true;
         game.Update(MAIN);
         game.Present(MAIN);
         return FG::GetRuntimeInfo().generating;
      };
      world.refresh_rate_calls = 0;
      Check(made && !generates(), "creation: while it's off, the swapchain is the provider's, which generates nothing");
      Check(world.refresh_rate_calls == 0, "creation: nor is the display asked for its refresh rate");
      Turn(true);
      Check(generates() && world.refresh_rate_calls == 1, "creation: turned on after it, it generates");
   }
   {
      Game game;
      world.native_fg = true;
      Check(game.Create() == VK_NULL_HANDLE && game.provider->swapchains == 0, "creation: with the game's own frame generation, it's the driver's");
      world.native_fg = false;
   }
   {
      Game game;
      game.provider->refusal = "no memory";
      Check(game.Create() == VK_NULL_HANDLE && game.GetReason().contains("no memory"), "creation: a refusal's reason is shown");
      game.provider->refusal.clear();
      Check(game.Create() == MAIN, "creation: the next one can work");
      game.Destroy();
      Check(game.GetReason().empty(), "creation: and the old reason is gone after it too");
   }
   {
      Game game;
      game.provider->asks_for_another = true;
      Check(game.Create() == MAIN && game.provider->swapchains == 1 && game.provider->other == VK_NULL_HANDLE,
         "creation: another window's swapchain during the provider's is the driver's");
      Check(game.Create(2) == VK_NULL_HANDLE && game.provider->swapchains == 1, "creation: and one after it");
      game.Destroy();
      Check(game.Create(2) == MAIN && game.provider->swapchains == 2, "creation: once it's destroyed, the provider makes another");
   }
}

void TestWindows()
{
   Game game;
   game.Create();
   const auto play = [&](uint64_t frame_index) {
      world.frame.timing.frame_index = frame_index;
      world.has_inputs = true;
      game.Update(MAIN);
      game.Present(MAIN);
   };
   play(1);
   Check(game.provider->had_inputs && FG::GetRuntimeInfo().generating, "windows: the main one's frame has its inputs");
   play(2);

   world.calls.clear();
   game.Present(OTHER);
   Check(world.calls == std::vector<std::string>{"driver"}, "windows: another one's present waits for nothing");

   world.frame.timing.frame_index = 3;
   world.has_inputs = true;
   game.Update(OTHER);
   game.Present(OTHER);
   game.Update(MAIN);
   game.Update(OTHER); // Between Luma's part of the main one's present and the provider's
   game.Present(MAIN);
   Check(game.provider->had_inputs && !game.provider->idle_reason, "windows: other ones' presents leave the main one's inputs");
   play(20); // Whatever the game's frame counter does
   Check(game.provider->frame_ids == std::vector<uint64_t>{1, 2, 3, 4}, "windows: FSR's frame ids count up by one");

   bool ends_frame = false;
   for (uint32_t i = 0; i < 100; i++)
   {
      ends_frame |= FG::Vulkan::EndsFrame(*world.dispatch, {&OTHER, 1});
      game.Update(OTHER);
      game.Present(OTHER);
   }
   Check(!ends_frame && FG::Vulkan::EndsFrame(*world.dispatch, {&MAIN, 1}), "windows: only the main one's present ends a frame");
   for (uint32_t i = 0; i < 100; i++)
   {
      game.Update(OTHER);
      game.Present(OTHER);
   }
   Check(FG::Vulkan::EndsFrame(*world.dispatch, {&OTHER, 1}), "windows: unless the game has stopped presenting it");
   play(21);
   Check(!FG::Vulkan::EndsFrame(*world.dispatch, {&OTHER, 1}), "windows: until it does again");
   Check(FG::Vulkan::OwnsLatency(*world.dispatch), "windows: the provider's Reflex is the device's");
   game.Destroy();
   Check(FG::Vulkan::EndsFrame(*world.dispatch, {&OTHER, 1}) && !FG::Vulkan::OwnsLatency(*world.dispatch), "windows: without the provider's swapchain every present ends one");
}

// The provider's waits, for a game that starts its frames itself (LowLatency::StartGameFrame) and one that doesn't
void TestGameStart()
{
   using Ids = std::vector<uint64_t>;
   Game game;
   game.provider->type = FG::Type::DlssG;
   Pick(FG::Provider::DlssG);
   game.Create();
   LowLatency::GameFrames& frames = LowLatency::GetGameFrames();
   const void* const device = world.dispatch->device;
   // As LowLatency.cpp does
   const auto present = [&] {
      std::thread([&] {
         const bool is_game_frame = frames.BeginPresent(device, 1.0);
         game.Update(MAIN);
         game.Present(MAIN);
         if (is_game_frame)
            frames.EndPresent(device, 1.0);
      }).join();
   };
   const auto call = [&] {
      if (const std::optional<LowLatency::GameFrames::Start> start = frames.BeginStart(1.0))
         frames.EndStart({.number = start->number, .fg_id = FG::Vulkan::StartGameFrame(*world.dispatch), .start_ms = 1.0});
   };
   FakeProvider& provider = *game.provider;
   present();
   present();
   Check(provider.frame_ids == Ids{1, 2} && provider.started_ids == Ids{2, 3}, "game start: without calls the provider waits after each present, for the next frame");
   call();
   present();
   call();
   present();
   Check(provider.frame_ids == Ids{1, 2, 3, 4} && provider.started_ids == Ids{2, 3, 4}, "game start: the first present after the first call still does");
   call();
   present();
   Check(provider.started_ids == Ids{2, 3, 4, 5} && provider.frame_ids.back() == 5, "game start: then the call does, and the present has its frame's ID");
   call();
   call();
   present();
   const uint64_t first = provider.frame_ids.back();
   present();
   Check(first == 6 && provider.frame_ids.back() == 7 && provider.started_ids == Ids{2, 3, 4, 5, 6, 7}, "game start: and with the next frame started before it");
   present();
   present();
   Check(provider.frame_ids.back() == 9 && provider.started_ids.back() == 10 && std::ranges::is_sorted(provider.started_ids), "game start: presents without a call wait again, with the IDs they started");
   call();
   present();
   call();

   // A loading screen's present in the middle of the game's wait isn't one of its frames. XeLL and Reflex need the later ones to have their starts' IDs.
   for (const size_t begun : {1, 2}) // Frames, at each present
   {
      present();
      call();
      present();
      provider.on_start = present;
      for (size_t i = 0; i < begun; i++)
         call();
      const auto run = [&](int count) {
         for (int i = 0; i < count; i++)
         {
            present();
            call();
         }
      };
      run(3); // The first ones move on
      constexpr int COUNT = 6;
      const size_t started = provider.started_ids.size() - begun, presented = provider.frame_ids.size();
      run(COUNT);
      const std::span starts = std::span(provider.started_ids).subspan(started, COUNT), presents = std::span(provider.frame_ids).subspan(presented);
      Check(std::ranges::equal(starts, presents) && starts.back() - starts.front() == COUNT - 1, begun == 1 ? "game start: after a present in the game's wait the IDs are the starts' again, one after the other" : "game start: and in a game that is always a frame ahead");
      for (size_t i = 0; i < begun; i++)
         present();
   }
   Check(std::ranges::adjacent_find(provider.frame_ids, std::greater_equal{}) == provider.frame_ids.end(), "game start: no present has an ID twice");
   present();
   call();
   present();
   call();

   // On the presenting thread, in the middle of the game's wait
   std::atomic<bool> gone = false;
   bool lived = false;
   std::jthread other;
   present();
   provider.on_start = [&] {
      other = std::jthread([&] {
         game.Destroy();
         gone = true;
      });
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      lived = !gone;
   };
   call();
   other.join();
   const size_t started = provider.started_ids.size();
   call();
   Check(lived && gone && provider.started_ids.size() == started, "game start: the provider's swapchain goes after its wait, and then nothing waits");
   frames.Forget(device);
   Pick(FG::Provider::Auto);
}

// The images are written again by the game's next frame
void TestInputs()
{
   Game game;
   game.Create();
   const auto play = [&](bool has_inputs) {
      world.calls.clear();
      world.has_inputs = has_inputs;
      game.Update(MAIN);
      game.Present(MAIN, ToHandle<VkQueue>(21));
      return world.calls;
   };
   using Calls = std::vector<std::string>;
   const auto submit = [](VkQueue queue) {
      world.calls.clear();
      FG::Vulkan::WaitBeforeSubmit(*world.dispatch, queue);
      return world.calls;
   };
   const VkQueue queue = ToHandle<VkQueue>(21), other_queue = ToHandle<VkQueue>(22);
   Check(submit(queue).empty(), "inputs: before the first present, a submission waits for nothing");
   Check(play(true) == Calls{"provider"}, "inputs: the queue doesn't wait after the present, which would stop the GPU until the provider's signal");
   Check(submit(other_queue).empty(), "inputs: nor does a submission to another queue");
   Check(submit(queue) == Calls{"wait 1"}, "inputs: the game's next one to that queue comes after the provider has read them");
   Check(submit(queue).empty(), "inputs: only the first one waits");
   play(true);
   Check(submit(queue) == Calls{"wait 2"}, "inputs: each present has its own wait");
   Check(play(false) == Calls{"provider"} && submit(queue).empty(), "inputs: and there is none after a frame without them");
   play(true);
   world.warnings = 0;
   world.read_result = VK_TIMEOUT;
   Check(submit(queue) == Calls{"wait 4"} && world.warnings == 1 && submit(queue).empty(), "inputs: a signal that doesn't come lets the game go on, with a warning");
   world.read_result = VK_SUCCESS;
   play(true);
   game.Destroy();
   Check(submit(queue).empty(), "inputs: once the swapchain is gone, with its semaphore, nothing waits");
}

// Of the frames from `first` on
uint32_t CountHeld(size_t first = 0)
{
   return uint32_t(std::ranges::count_if(world.depths.begin() + first, world.depths.end(), [](const auto& depth) { return !depth.expired(); }));
}

// How long the inputs live: freed too early, the provider or the queue reads freed memory
void TestHeldInputs()
{
   using Calls = std::vector<std::string>;
   const auto play = [](Game& game, uint32_t frames = 1) {
      world.calls.clear();
      for (uint32_t i = 0; i < frames; i++)
      {
         world.has_inputs = true;
         game.Update(MAIN);
         game.Present(MAIN);
      }
      return world.calls;
   };
   {
      Game game;
      game.Create();
      world.are_fences_done = true;
      game.provider->knows_read = false;
      play(game, 3);
      Check(CountHeld() == 3, "held: a provider that can't tell whether it has read them keeps them");
      game.provider->knows_read = true;
      world.read_value = 3;
      play(game, 2);
      Check(CountHeld() == 5, "held: until it has read a later frame's");
      world.read_value = 4;
      play(game);
      Check(CountHeld() == 2, "held: which is after them");
      world.read_value = 6;
      game.provider->knows_read = false;
      play(game, 40);
      Check(CountHeld() <= 8 && game.provider->turned_off != 0, "held: one that never tells is turned off before they fill the memory");
      play(game, 2);
      FG::Vulkan::Suspend(*world.dispatch);
      Check(CountHeld() == 0, "held: turned off, it reads none");
   }
   {
      Game game;
      game.Create();
      world.are_fences_done = true;
      game.provider->knows_read = false;
      world.warnings = 0;
      play(game, 40);
      const FG::RuntimeInfo info = FG::GetRuntimeInfo();
      Check(!info.generating && info.unavailable_reason.contains("doesn't tell") && game.provider->turned_off == 1 && world.warnings == 1,
         "gives up: a provider that never tells stays off, and the user and the log are told, once");
      Check(CountHeld() == 0, "gives up: it holds nothing then");
      Turn(false);
      play(game);
      Turn(true);
      play(game);
      Check(FG::GetRuntimeInfo().generating, "gives up: the user can turn it on again");
      play(game, 40);
      Check(!FG::GetRuntimeInfo().generating, "gives up: which it does again");
      FG::Vulkan::Suspend(*world.dispatch);
      game.Destroy();
      game.Create();
      play(game);
      Check(FG::GetRuntimeInfo().generating, "gives up: a new swapchain starts it too");
   }
   {
      Game game;
      game.Create();
      world.are_fences_done = true;
      game.provider->knows_read = game.provider->can_turn_off = false;
      play(game, 40);
      Check(CountHeld() == 8, "gives up: what one that can't be turned off may read stays, and no more comes");
      FG::Vulkan::Suspend(*world.dispatch);
      Check(CountHeld() == 8, "gives up: through a suspend too");
      game.Destroy();
      Check(CountHeld() == 0, "gives up: until its swapchain goes");
   }
   {
      Game game;
      game.Create();
      play(game);
      world.calls.clear();
      world.late_waits = 1;
      FG::Vulkan::Suspend(*world.dispatch);
      game.Destroy();
      Check(world.calls == Calls{"fence, too late", "fence", "wait 1", "the swapchain goes"}, "held: the swapchain stays until the provider has read them");
   }
   {
      Game game;
      game.Create();
      play(game);
      world.late_waits = UINT32_MAX;
      world.late_s = 0.0;
      // As vkCreateSwapchainKHR with the old one
      FG::Vulkan::Suspend(*world.dispatch);
      FG::Vulkan::Suspend(*world.dispatch);
      FG::Vulkan::Retire(*world.dispatch, MAIN, nullptr);
      Check(world.late_s > 4.0 && world.late_s < 5.5, "held: a queue that never ends keeps a new swapchain for five seconds at most");
      game.Create();
      play(game);
      world.late_s = 0.0;
      FG::Vulkan::Suspend(*world.dispatch);
      Check(world.late_s > 1.5 && world.late_s < 2.5, "held: after another present it's waited for again");
      world.late_waits = 0;
   }
   for (const bool makes : {false, true})
   {
      Game game;
      game.Create();
      (makes ? world.submit_result : world.fence_result) = VK_ERROR_OUT_OF_HOST_MEMORY;
      Check(play(game) == Calls{"provider", "wait 1", "queue idle"}, makes ? "held: with a fence that isn't submitted, they go after a wait for both" : "held: and with one that isn't made");
      world.submit_result = world.fence_result = VK_SUCCESS;
      world.read_value = 1;
      play(game);
      Check(CountHeld() == 1, "held: at the next present");
   }
}

void TestTurns()
{
   Game game;
   const VkQueue queue = world.dispatch->graphics_queue = ToHandle<VkQueue>(21);
   const auto present = [&](VkSwapchainKHR swapchain) {
      const uint32_t image = 0;
      const VkPresentInfoKHR info = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .swapchainCount = 1, .pSwapchains = &swapchain, .pImageIndices = &image};
      world.dispatch->queue_present(queue, &info);
   };
   present(OTHER);
   world.dispatch->device_wait_idle(world.dispatch->device);
   Check(!world.driver_has_turn, "turns: the game's calls take no lock while no library uses the queue");
   game.Create();
   Hooks::Vulkan::TakeTurns(*world.dispatch, queue); // As FSR's
   present(OTHER);
   Check(world.driver_has_turn, "turns: another window's present takes its turn with the library's calls");
   present(MAIN);
   Check(!world.provider_has_turn, "turns: the provider's own present doesn't keep the queue from the library's threads");
   game.Destroy();
   world.driver_has_turn = false;
   world.dispatch->device_wait_idle(world.dispatch->device);
   Check(world.driver_has_turn, "turns: the game's vkDeviceWaitIdle does too, while the provider's swapchain is made or destroyed");
   Hooks::Vulkan::EndTurns(*world.dispatch);
}

// A handle that isn't a pointer to something of the loader's can come again as soon as what had it is destroyed
void TestReuse()
{
   const VkSwapchainCreateInfoKHR info = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
   const auto create = [&](VkSwapchainKHR handle) {
      world.next_swapchain = handle;
      VkSwapchainKHR created = VK_NULL_HANDLE;
      world.dispatch->create_swapchain(world.dispatch->device, &info, nullptr, &created);
      world.next_swapchain = VK_NULL_HANDLE;
   };
   const auto count_images = [](VkSwapchainKHR swapchain) {
      uint32_t count = 0;
      world.dispatch->get_swapchain_images(world.dispatch->device, swapchain, &count, nullptr);
      return count;
   };
   const auto present = [](std::vector<VkSwapchainKHR> swapchains) {
      const std::vector<uint32_t> images(swapchains.size());
      const VkSemaphore rendered = ToHandle<VkSemaphore>(4001);
      const VkPresentInfoKHR present = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &rendered, .swapchainCount = uint32_t(swapchains.size()), .pSwapchains = swapchains.data(), .pImageIndices = images.data()};
      return world.dispatch->queue_present(VK_NULL_HANDLE, &present);
   };
   {
      Game game;
      game.Create();
      FG::Vulkan::Retire(*world.dispatch, MAIN, nullptr);
      Check(count_images(MAIN) == 0 && present({MAIN}) == VK_ERROR_OUT_OF_DATE_KHR, "reuse: a retired swapchain has no images and presents nothing");
      create(MAIN);
      Check(count_images(MAIN) == 3 && present({MAIN}) == VK_SUCCESS && !FG::Vulkan::IsRetired(*world.dispatch, MAIN), "reuse: the driver's next one with its handle has and does");
      Check(FG::Vulkan::ForgetRetired(*world.dispatch, MAIN) && !FG::Vulkan::ForgetRetired(*world.dispatch, MAIN), "reuse: the game's first vkDestroySwapchainKHR is the retired one's");
      Check(count_images(MAIN) == 3, "reuse: which leaves the other");
   }
   {
      Game game;
      game.Create();
      FG::Vulkan::Retire(*world.dispatch, MAIN, nullptr);
      create(MAIN);
      game.Destroy(); // Luma's own
      Check(FG::Vulkan::IsRetired(*world.dispatch, MAIN), "reuse: once that is gone, the handle is the retired one's again");
   }
   {
      Game game;
      game.Create();
      create(OTHER);
      present({MAIN, OTHER});
      const size_t made = world.semaphores.size();
      std::set<VkSemaphore> others;
      world.on_destroyed = [&] {
         const std::set<VkSemaphore> before = world.semaphores;
         create(OTHER);
         present({MAIN, OTHER});
         std::ranges::set_difference(world.semaphores, before, std::inserter(others, others.end()));
      };
      world.dispatch->destroy_swapchain(world.dispatch->device, OTHER, nullptr);
      Check(made == 2 && others.size() == 1 && world.semaphores.contains(*others.begin()) && world.semaphores.size() == 2,
         "reuse: a swapchain made as soon as another is destroyed has its own semaphores, which stay");
      game.Destroy();
   }
   Check(world.semaphores.empty(), "reuse: none is left without the device");
}

// A device without a provider, whose status has the frame's inputs as in D3D
void TestStatus()
{
   std::printf("the status\n");
   const auto get_info = [] {
      world.has_inputs = true;
      FG::Vulkan::UpdateAtPresent(DeviceDispatch(), {});
      world.has_inputs = false;
      return FG::GetRuntimeInfo();
   };
   Launch(FG::Provider::Auto);
   Check(get_info().has_depth && get_info().has_motion_vectors, "status: without a provider it has the frame's inputs");
   Turn(false);
   Check(!get_info().has_depth && !get_info().has_motion_vectors, "status: off, nobody looks for them");
}

void TestSettings()
{
   const auto get_reason = [](std::string_view id) -> std::string {
      for (const Settings::Compatibility::Rule& rule : world.rules)
         if (rule.id == id)
            return rule.check().value_or("");
      return "no rule";
   };
   const auto find = [](std::string_view key) -> const Settings::Setting& { return *Settings::Find(key); };

   const Settings::Setting &toggle = find(FG::Keys::FG_ENABLED.key), &provider = find(FG::Keys::FG_PROVIDER.key);
   Check(&toggle == &world.descriptors.front() && toggle.default_value == Settings::Value(false), "settings: the toggle comes first and is off by default");
   Check(provider.default_value == Settings::Value(int32_t(FG::Provider::Auto)) && provider.enum_labels.size() == size_t(FG::Provider::Count) &&
         provider.enum_labels[size_t(FG::Provider::Auto)] == "Auto" && provider.enum_labels[size_t(FG::Provider::DlssG)] == FG::GetTypeName(FG::Type::DlssG) &&
         provider.enum_labels[size_t(FG::Provider::XeSSFG)] == FG::GetTypeName(FG::Type::XeSSFG) && provider.enum_labels[size_t(FG::Provider::FsrFg)] == FG::GetTypeName(FG::Type::FsrFg),
      "settings: the provider is Auto by default, and each label is its option's");
   Check(world.migration == &FG::MigrateSettings, "settings: an older version's file is migrated");

   FG::PublishRuntimeInfo({});
   Launch(FG::Provider::DlssG, false);
   Check(FG::GetProvider() == FG::Provider::Off && FG::GetCandidates(FG::GetProvider(), 0).empty() && !FG::IsSelected(), "settings: the toggle turns the picked provider off");
   Check(!get_reason("fg.multiplier-off").empty() && !get_reason("fg.fps-limiter-off").empty(), "settings: the multiplier and the limiter wait for the toggle");
   Turn(true);
   Check(FG::GetProvider() == FG::Provider::DlssG && FG::GetCandidates(FG::GetProvider(), 0) == std::vector{FG::Type::DlssG} && FG::IsSelected(), "settings: turned on, the provider is the one picked before");
   Check(get_reason("fg.multiplier-off").empty() && get_reason("fg.fps-limiter-off").empty(), "settings: and they can be changed");

   // Which of the two says that it needs a restart
   const auto get_pending = [&] {
      const std::string pending = std::string(Settings::IsRestartPending(toggle) ? "toggle " : "") + (Settings::IsRestartPending(provider) ? "provider" : "");
      return FG::IsRestartPending() == !pending.empty() ? pending : "IsRestartPending is wrong";
   };
   Launch(FG::Provider::Auto, false);
   Check(get_pending().empty(), "restart: none while it's off");
   Turn(true);
   Check(get_pending() == "toggle ", "restart: turned on without a provider since launch, the toggle needs one");
   FG::Vulkan::UpdateAtPresent(DeviceDispatch(), {});
   Check(FG::GetRuntimeInfo().unavailable_reason.contains("restart the game"), "restart: and the status says so");
   Pick(FG::Provider::FsrFg);
   Check(get_pending() == "toggle ", "restart: with another provider picked too, still the toggle alone, as none runs until then");
   Turn(false);
   Check(get_pending().empty(), "restart: turned off again, none, whatever is picked");
   Launch(FG::Provider::DlssG);
   Pick(FG::Provider::FsrFg);
   Check(get_pending() == "provider", "restart: another provider than at launch needs one");
   FG::PublishRuntimeInfo({.active_provider = FG::Type::FsrFg});
   Launch(FG::Provider::Auto, false); // Its swapchain was made after it was turned on
   Turn(true);
   Check(get_pending().empty(), "restart: none for the toggle while a provider runs");
   Pick(FG::Provider::DlssG);
   Check(get_pending() == "provider", "restart: another one than runs needs one");
   Turn(false);
   Check(get_pending().empty(), "restart: not while it's off");

   // D3D's swapchains get a provider only as they are made
   const auto get_state = [] {
      FG::PublishWithoutProvider(true, false);
      return FG::GetRuntimeInfo().unavailable_reason;
   };
   FG::PublishRuntimeInfo({});
   Launch(FG::Provider::Auto);
   FG::OnCreateSwapchain();
   Check(!FG::IsRestartPending() && get_state().empty(), "D3D: a provider that didn't start isn't one that waits for a restart");
   Turn(false);
   FG::OnCreateSwapchain();
   Check(!FG::IsRestartPending() && get_state().empty(), "D3D: a swapchain made while it's off needs nothing");
   Turn(true);
   Check(FG::IsRestartPending() && get_state().contains("restart the game") && get_state().contains("next one"), "D3D: turned on after it, the status says that it waits for the next one or a restart");
   Check(!Settings::IsRestartPending(toggle) && !Settings::IsRestartPending(provider), "D3D: and no setting claims to differ from its launch");
   Check(FG::GetRuntimeInfo().has_depth && !FG::GetRuntimeInfo().has_motion_vectors, "D3D: the status has the frame's inputs");
   FG::PublishRuntimeInfo({.active_provider = FG::Type::FsrFg});
   Check(!FG::IsRestartPending(), "D3D: not while a provider runs");
   FG::PublishRuntimeInfo({});
   FG::OnCreateSwapchain();
   Check(!FG::IsRestartPending() && get_state().empty(), "D3D: the next swapchain ends the wait");
   Pick(FG::Provider::FsrFg);
   Check(get_state().contains("restart the game"), "D3D: another provider picked after it waits too");
   FG::OnCreateSwapchain();
   Check(FG::IsRestartPending() && get_state().empty(), "D3D: one that the next swapchain couldn't start isn't said to wait for it");

   // This build has XeSS-FG and FSR FG, the game is a Vulkan one
   FG::PublishRuntimeInfo({});
   Launch(FG::Provider::Auto, false);
   world.settings[std::string(Display::Keys::OUTPUT_MODE.key)] = 2; // scRGB
   Check(get_reason("fg.scrgb-output").empty() && get_reason("fg.auto-scrgb").empty() && get_reason("fg.fsr-fg-scrgb").empty(), "scRGB: while it's off, any output and any provider can be picked");
   Check(get_reason("fg.scrgb").contains("XeSS-FG"), "scRGB: it can't be turned on, the reason names the provider that would run");
   Pick(FG::Provider::XeSSFG);
   Check(get_reason("fg.scrgb").contains("XeSS-FG") && get_reason("fg.xess-fg-vulkan") == "no rule", "scRGB: nor with XeSS-FG, which can be picked in a Vulkan game");
   Pick(FG::Provider::DlssG); // This build doesn't have it, so nothing keeps the output from being scRGB
   Turn(true);
   Check(get_reason("fg.fsr-fg-scrgb").contains("FSR FG") && get_reason("fg.xess-fg-scrgb").contains("XeSS-FG"), "scRGB: while it's on, the provider that would run can't be picked");
   Pick(FG::Provider::Auto);
   Check(get_reason("fg.scrgb-output").contains("XeSS-FG"), "scRGB: nor the output");
   Check(get_reason("fg.scrgb").empty(), "scRGB: but it can be turned off");
   FG::PublishRuntimeInfo({.active_provider = FG::Type::FsrFg});
   Turn(false);
   Check(get_reason("fg.scrgb-output").contains("until the game restarts") && get_reason("fg.scrgb").empty(), "scRGB: turned off, a provider that still runs keeps the output, and can be turned on");
   FG::PublishRuntimeInfo({});

   Check(get_reason("fg.fsr-fg-pacing-lines-vulkan").contains("Vulkan"), "settings: FSR's pacing lines can't be picked in a Vulkan game");
   Launch(FG::Provider::Auto);
   world.api = Api::D3D11;
   Check(get_reason("fg.fsr-fg-pacing-lines-vulkan").empty(), "settings: and can in another");
   Check(get_reason("fg.d3d11-compatibility-mode").empty() && FG::IsSelected(), "D3D11: it can be turned on");
   world.compatibility_mode = true;
   Check(!get_reason("fg.d3d11-compatibility-mode").empty() && !get_reason("fg.provider-d3d11-compatibility-mode").empty() && !FG::IsSelected(), "D3D11: not in Compatibility Mode");
   world.compatibility_mode = false;
   world.api = Api::Vulkan;
}

void TestSmaa()
{
   SMAA::SetEnabled(true);
   SMAA::RegisterResources();
   Check(world.resources.contains("smaa_velocity") && !world.resources.contains("smaa_t2x_a"), "SMAA: its velocity input has an entry without T2x");
}
} // namespace

// Of the rest of Core, as much as these need
namespace Luma {
void Log::Write(Level level, std::string_view)
{
   world.warnings += level == Level::Warning;
}

namespace Settings {
bool Register(std::span<const Setting> settings, Kind)
{
   world.descriptors.assign(settings.begin(), settings.end());
   return true;
}

std::optional<Value> GetValue(std::string_view key)
{
   const auto found = world.settings.find(key);
   return found != world.settings.end() ? std::optional(found->second) : std::nullopt;
}

bool IsEnabled()
{
   return true;
}

bool ChangedSinceLaunch(const Setting& setting)
{
   return GetValue(setting.key) != GetLaunchValue(setting.key);
}

std::optional<Value> GetLaunchValue(std::string_view key)
{
   const auto launched = world.launch_settings.find(key);
   return launched != world.launch_settings.end() ? std::optional(launched->second) : std::nullopt;
}

const Setting* Find(std::string_view key)
{
   const auto found = std::ranges::find(world.descriptors, key, &Setting::key);
   return found != world.descriptors.end() ? &*found : nullptr;
}

bool IsRestartPending(const Setting& setting)
{
   return setting.requires_restart && setting.requires_restart(setting);
}

void Storage::AddMigration(Migration migration)
{
   world.migration = migration;
}

void Compatibility::Register(std::span<const Rule> rules)
{
   world.rules.assign(rules.begin(), rules.end());
}
} // namespace Settings

bool Game::Registry::HasSupportedApi(ApiSet apis)
{
   return apis.Intersects({world.api});
}

bool Compatibility::HasNativeFg()
{
   return world.native_fg;
}

void Compatibility::WatchVulkanNgx() {}

bool Compatibility::ReShade::Vulkan::AddsLayer()
{
   return world.adds_reshade;
}

bool Compatibility::ReShade::Vulkan::RunsBelow(VkDevice)
{
   return false;
}

bool System::Modules::IsWine()
{
   return false;
}

// The game picks the output, so Luma has no swapchain of its own
Display::Swapchain::Mode Display::Swapchain::GetMode()
{
   return {};
}

bool Display::Swapchain::ManagesOutput(Mode)
{
   return false;
}

bool Display::Swapchain::IsCompatibilityMode()
{
   return world.compatibility_mode;
}

uint32_t System::Display::GetRefreshRate(HWND)
{
   world.refresh_rate_calls++;
   return 0;
}

DeviceData::DeviceData(Device device, const Resolutions&) : device(device) {}

FrameInfo DeviceData::GetPresentedFrameInfo() const
{
   return world.frame;
}

DeviceData* Devices::Find(Device)
{
   static DeviceData data({}, {});
   return &data;
}

namespace Resources::Database {
std::optional<uint32_t> Register(Entry entry)
{
   world.resources.insert(entry.name);
   return 0;
}

// The scene's inputs, Luma's own copies
Vulkan::Image Vulkan::FindSubmitted(VkDevice, uint64_t name)
{
   Image found;
   if (!world.has_inputs || (name != Scene::DEPTH && name != Scene::MOTION_VECTORS))
      return found;
   found.image = ToHandle<VkImage>(7000);
   const auto object = std::make_shared<int>();
   found.object = {object, reinterpret_cast<const Allocator::Vulkan::Image*>(object.get())};
   if (name == Scene::DEPTH)
      world.depths.push_back(found.object);
   return found;
}
} // namespace Resources::Database

void Shaders::Files::AddCustom(const CustomShader&) {}

const SR::Options& SR::GetOptions()
{
   static const Options OPTIONS;
   return OPTIONS;
}

LowLatency::Mode LowLatency::GetMode()
{
   return Mode::On;
}

bool FG::MigrateSettings() // SettingsStorageTest has it
{
   return false;
}

std::optional<VkApplicationInfo> FG::Vulkan::AdaptDxvk(const VkApplicationInfo& application, bool)
{
   return application;
}

void FG::Vulkan::RestoreDxvk() {}

#if defined(LUMA_USE_FG_BRIDGE)
std::unique_ptr<FG::Vulkan::Provider> FG::Vulkan::CreateBridge(Type type)
{
   return CreateFake(type, {});
}
#endif

std::unique_ptr<FG::Vulkan::Provider> FG::Vulkan::CreateDxgiOutput()
{
   return nullptr;
}

std::unique_ptr<FG::Vulkan::Provider> FG::Vulkan::CreateDlssG()
{
   return CreateFake(Type::DlssG, {"VK_wait"});
}

std::unique_ptr<FG::Vulkan::Provider> FG::Vulkan::CreateXeSSFG()
{
   return CreateFake(Type::XeSSFG, {"VK_wait", "VK_id"});
}

std::unique_ptr<FG::Vulkan::Provider> FG::Vulkan::CreateFsrFg()
{
   return CreateFake(Type::FsrFg, {"VK_wait", "VK_id"});
}

namespace Hooks {
Scope::Guard::Guard() {}

Scope::Guard::~Guard() {}

bool Vulkan::IsLayer()
{
   return world.is_layer;
}

void Vulkan::WatchProviderCalls() {}

std::shared_ptr<Vulkan::InstanceDispatch> Vulkan::FindInstance(const void*)
{
   return nullptr;
}

std::shared_ptr<Vulkan::DeviceDispatch> Vulkan::FindDevice(const void*)
{
   return world.dispatch;
}

uint32_t Vulkan::FindQueueFamily(VkQueue)
{
   return 0;
}
} // namespace Hooks
} // namespace Luma

int main()
{
   setvbuf(stdout, nullptr, _IONBF, 0); // A crash comes after the last check
   FG::SetOptions({.enable = true});
   FG::Register();
   TestDxvk();
#if !defined(LUMA_USE_FG_BRIDGE) // The rest is the same in a build for 32 bit games
   TestExtensions();
   TestCreation();
   TestWindows();
   TestInputs();
   TestGameStart(); // Last of those that count the presents' waits: the frames are used from here on
   TestHeldInputs();
   TestTurns();
   TestReuse();
   TestStatus();
   TestSettings();
   TestSmaa();
#endif
   std::printf("%d failed\n", failures);
   return failures;
}
