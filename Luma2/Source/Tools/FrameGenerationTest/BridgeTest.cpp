// Luma's own swapchain for frame generation in the 64 bit helper (VulkanBridgeFG.cpp) with a driver and a helper that do nothing: a game's work on the
// GPU that waits for something while its frames are to be shown, and a device that fails. No Vulkan call leaves this process, and no process starts.

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "Effects/FrameGeneration/FGBridgeProcess.hpp"
#include "Effects/FrameGeneration/FrameGeneration.hpp"
#include "Effects/FrameGeneration/Vulkan/VulkanFrameGenerationProviders.hpp"
#include "Effects/LowLatency/FramePacer.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Log/Log.hpp"
#include "Notifications/Notifications.hpp"
#include "Resources/Vulkan/VulkanImports.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "System/Modules.hpp"
#include "System/MonitorDisplay.hpp"

using namespace Luma;
using namespace Luma::Effects;
using Hooks::Vulkan::DeviceDispatch;

namespace {
int failures = 0;
bool generates = false; // What the user picked

void Check(bool passed, const std::string& what)
{
   std::printf("%s %s\n", passed ? "  ok  " : "FAILED", what.c_str());
   failures += passed ? 0 : 1;
}

template <typename Handle>
Handle ToHandle(uint64_t value)
{
   return (Handle)value;
}

const VkQueue GAME_QUEUE = ToHandle<VkQueue>(21);
constexpr uint32_t PRESENT_QUEUE = 22, ACQUIRE_QUEUE = 23;
const HWND WINDOW = ToHandle<HWND>(1);
constexpr VkFormat FORMAT = VK_FORMAT_B8G8R8A8_UNORM;

// The driver, whose queues are done with what they get at once. The game's one is stuck at times: what it gets then waits for something.
struct
{
   std::mutex mutex; // Of these
   std::condition_variable changed;
   std::map<VkSemaphore, uint64_t> values; // Of the timelines
   std::vector<std::pair<VkSemaphore, uint64_t>> stuck_signals;
   VkSemaphore fence_in = VK_NULL_HANDLE, fence_out = VK_NULL_HANDLE; // The helper answers at once
   uint64_t last_handle = 100;
   bool is_stuck = false;
   bool is_lost = false;
   uint32_t acquires = 0, presents = 0;
   uint32_t objects = 0; // That aren't destroyed
   bool used_after = false; // Something went that the stuck work uses
   std::vector<std::string> warnings;
   uint32_t started_helpers = 0, ended_helpers = 0;
   bool is_helper_ending = false;
   // With `holds_images`, the present of a game's image waits until the game has that image back
   std::vector<VkImage> game_images;
   bool holds_images = false;
   bool copied_games = false; // By the last copy to the swapchain
   uint32_t shown_games = 0, images_back = 0;
   bool came_late = false; // One wasn't back
} driver;

constexpr uint64_t FIRST_REAL_IMAGE = 71;
constexpr uint32_t REAL_IMAGES = 4;

// With the mutex
void Signal(VkSemaphore semaphore, uint64_t value)
{
   driver.values[semaphore] = value;
   if (semaphore == driver.fence_in)
      driver.values[driver.fence_out] = value;
}

void SetStuck(bool stuck)
{
   {
      const std::scoped_lock lock(driver.mutex);
      driver.is_stuck = stuck;
      if (!stuck)
      {
         for (const auto& [semaphore, value] : driver.stuck_signals)
            Signal(semaphore, value);
         driver.stuck_signals.clear();
      }
   }
   driver.changed.notify_all();
}

struct Counts
{
   uint32_t acquires, presents, objects, ended_helpers;
   size_t warnings;
};

Counts GetCounts()
{
   const std::scoped_lock lock(driver.mutex);
   return {driver.acquires, driver.presents, driver.objects, driver.ended_helpers, driver.warnings.size()};
}

template <typename Handle>
Handle Make()
{
   const std::scoped_lock lock(driver.mutex);
   driver.objects++;
   return ToHandle<Handle>(++driver.last_handle);
}

// `is_games`: work on the game's queue uses it
void Destroy(bool is_games)
{
   const std::scoped_lock lock(driver.mutex);
   driver.objects--;
   driver.used_after |= is_games && !driver.stuck_signals.empty();
}

std::map<VkCommandPool, uint32_t> pool_families; // Of the pools

void SetFakes(DeviceDispatch& dispatch)
{
   dispatch.device = ToHandle<VkDevice>(11);
   dispatch.graphics_queue = GAME_QUEUE;
   dispatch.graphics_queue_family = 0;
   dispatch.textures = std::shared_ptr<Resources::Database::Vulkan::DeviceState>(std::shared_ptr<void>(), reinterpret_cast<Resources::Database::Vulkan::DeviceState*>(1)); // It's only there
   dispatch.get_device_queue = [](VkDevice, uint32_t, uint32_t index, VkQueue* queue) { *queue = ToHandle<VkQueue>(PRESENT_QUEUE + index); };
   dispatch.create_swapchain = [](VkDevice, const VkSwapchainCreateInfoKHR*, const VkAllocationCallbacks*, VkSwapchainKHR* swapchain) {
      *swapchain = ToHandle<VkSwapchainKHR>(61);
      return VK_SUCCESS;
   };
   dispatch.destroy_swapchain = [](VkDevice, VkSwapchainKHR, const VkAllocationCallbacks*) {};
   dispatch.get_swapchain_images = [](VkDevice, VkSwapchainKHR, uint32_t* count, VkImage* images) {
      *count = REAL_IMAGES;
      for (uint32_t i = 0; images && i < *count; i++)
         images[i] = ToHandle<VkImage>(FIRST_REAL_IMAGE + i);
      return VK_SUCCESS;
   };
   dispatch.acquire_next_image = [](VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore, VkFence, uint32_t* image) {
      const std::scoped_lock lock(driver.mutex);
      *image = driver.acquires++ % REAL_IMAGES;
      return VK_SUCCESS;
   };
   dispatch.queue_present = [](VkQueue, const VkPresentInfoKHR*) {
      std::unique_lock lock(driver.mutex);
      if (driver.holds_images && driver.copied_games)
      {
         const uint32_t n = ++driver.shown_games;
         if (!driver.changed.wait_for(lock, std::chrono::seconds(5), [&] { return driver.images_back >= n; }))
         {
            driver.came_late = true;
            driver.holds_images = false;
         }
      }
      driver.presents++;
      return VK_SUCCESS;
   };
   dispatch.device_wait_idle = [](VkDevice) {
      std::unique_lock lock(driver.mutex);
      driver.changed.wait(lock, [] { return !driver.is_stuck; });
      return VK_SUCCESS;
   };
   auto& functions = dispatch.functions;
   functions.CreateSemaphore = [](VkDevice, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*, VkSemaphore* semaphore) {
      *semaphore = Make<VkSemaphore>();
      return VK_SUCCESS;
   };
   functions.DestroySemaphore = [](VkDevice, VkSemaphore, const VkAllocationCallbacks*) { Destroy(false); }; // Those of the presenter
   functions.DestroyCommandPool = [](VkDevice, VkCommandPool pool, const VkAllocationCallbacks*) { Destroy(pool_families[pool] == 0); };
   functions.BeginCommandBuffer = [](VkCommandBuffer, const VkCommandBufferBeginInfo*) { return VK_SUCCESS; };
   functions.EndCommandBuffer = [](VkCommandBuffer) { return VK_SUCCESS; };
   functions.CmdPipelineBarrier = [](VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags, uint32_t, const VkMemoryBarrier*, uint32_t, const VkBufferMemoryBarrier*,
                                     uint32_t, const VkImageMemoryBarrier*) {};
   functions.CmdCopyImage = [](VkCommandBuffer, VkImage source, VkImageLayout, VkImage target, VkImageLayout, uint32_t, const VkImageCopy*) {
      const std::scoped_lock lock(driver.mutex);
      const uint64_t real_image = (uint64_t)target - FIRST_REAL_IMAGE;
      if (real_image < REAL_IMAGES)
         driver.copied_games = std::ranges::contains(driver.game_images, source);
   };
   functions.QueueWaitIdle = [](VkQueue) { return VK_SUCCESS; }; // Luma's
   functions.QueueSubmit = [](VkQueue queue, uint32_t, const VkSubmitInfo* submit, VkFence) {
      {
         const std::scoped_lock lock(driver.mutex);
         const auto* const timeline = static_cast<const VkTimelineSemaphoreSubmitInfo*>(submit->pNext);
         for (uint32_t i = 0; timeline && i < submit->signalSemaphoreCount; i++)
         {
            if (queue == GAME_QUEUE && driver.is_stuck)
               driver.stuck_signals.emplace_back(submit->pSignalSemaphores[i], timeline->pSignalSemaphoreValues[i]);
            else
               Signal(submit->pSignalSemaphores[i], timeline->pSignalSemaphoreValues[i]);
         }
      }
      driver.changed.notify_all();
      return VK_SUCCESS;
   };
   functions.WaitSemaphores = [](VkDevice, const VkSemaphoreWaitInfo* info, uint64_t timeout) {
      std::unique_lock lock(driver.mutex);
      const auto is_there = [&] { return driver.is_lost || driver.values[info->pSemaphores[0]] >= info->pValues[0]; };
      if (timeout == UINT64_MAX)
         driver.changed.wait(lock, is_there);
      else if (!driver.changed.wait_for(lock, std::chrono::nanoseconds(timeout), is_there))
         return VK_TIMEOUT;
      return driver.is_lost ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
   };
   functions.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore semaphore, uint64_t* value) {
      const std::scoped_lock lock(driver.mutex);
      *value = driver.values[semaphore];
      return VK_SUCCESS;
   };
}

struct FakeDispatch : DeviceDispatch
{
   FakeDispatch() { SetFakes(*this); }
};

const std::shared_ptr<Hooks::Vulkan::InstanceDispatch>& GetInstance()
{
   static const auto instance = [] {
      auto made = std::make_shared<Hooks::Vulkan::InstanceDispatch>();
      made->get_physical_device_surface_capabilities = [](VkPhysicalDevice, VkSurfaceKHR, VkSurfaceCapabilitiesKHR* surface) {
         *surface = {.minImageCount = 2, .supportedUsageFlags = VK_IMAGE_USAGE_TRANSFER_DST_BIT};
         return VK_SUCCESS;
      };
      made->get_physical_device_surface_support = [](VkPhysicalDevice, uint32_t, VkSurfaceKHR, VkBool32* supported) {
         *supported = VK_TRUE;
         return VK_SUCCESS;
      };
      return made;
   }();
   return instance;
}

// A game with one device
struct Game
{
   FakeDispatch dispatch;
   std::unique_ptr<FG::Vulkan::Provider> provider = FG::Vulkan::CreateBridge(FG::Type::FsrFg);
   std::vector<uint32_t> acquired;
   uint64_t frame_id = 0;
   const uint32_t asked_images;

   explicit Game(uint32_t asked_images = 5) : asked_images(asked_images)
   {
      const bool prepared = provider->Prepare(VK_NULL_HANDLE, *GetInstance()).has_value();
      if (!prepared)
         Check(false, "the provider can start");
      const Hooks::Vulkan::AddedQueues queues[] = {{1, 0}, {0, 1}};
      provider->OnCreateDevice(dispatch, queues);
      CreateSwapchain();
   }

   void CreateSwapchain()
   {
      acquired.clear();
      const auto made = provider->CreateSwapchain({.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .minImageCount = asked_images, .imageFormat = FORMAT, .imageExtent = {1920, 1080}}, WINDOW);
      if (!made)
         Check(false, "a swapchain: " + made.error());
   }

   VkResult Acquire(uint64_t timeout_ms = 3000)
   {
      uint32_t image = 0;
      const VkResult result = provider->Acquire(timeout_ms * 1'000'000, VK_NULL_HANDLE, VK_NULL_HANDLE, &image);
      if (result == VK_SUCCESS)
         acquired.push_back(image);
      return result;
   }

   VkResult Present()
   {
      FG::Vulkan::FrameInputs inputs;
      inputs.constants.render_size = {1920, 1080};
      inputs.depth.image = inputs.motion_vectors.image = ToHandle<VkImage>(41);
      inputs.depth.extent = inputs.motion_vectors.extent = {1920, 1080, 1};
      inputs.depth.format = VK_FORMAT_R32_SFLOAT;
      inputs.motion_vectors.format = VK_FORMAT_R16G16_SFLOAT;
      provider->BeginFrame({.config = {.generate = generates, .generated_frames = 1}, .inputs = inputs, .frame_id = ++frame_id});
      const uint32_t image = acquired.front();
      acquired.erase(acquired.begin());
      const VkResult result = provider->Present(GAME_QUEUE, {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .swapchainCount = 1, .pImageIndices = &image});
      if (result == VK_SUCCESS)
         provider->EndFrame(frame_id);
      return result;
   }

   bool PresentFrames(int count)
   {
      bool presented = true;
      for (int i = 0; i < count && presented; i++)
         presented = Acquire() == VK_SUCCESS && Present() == VK_SUCCESS;
      return presented;
   }
};

double GetSeconds()
{
   return LowLatency::GetTimeMs() / 1000.0;
}

std::string GetText(uint32_t value)
{
   return " (" + std::to_string(value) + ")";
}

void TestFrames()
{
   Game game;
   const bool presented = game.PresentFrames(20);
   game.provider->WaitIdle();
   const Counts counts = GetCounts();
   Check(presented && counts.presents == 20 && counts.acquires == 20, "the game's frames are shown, each once" + GetText(counts.presents));
}

// DOOM (2016) takes no other number than the two it asks for
void TestTwoImages(const char* name)
{
   const std::string what = std::string(", two images, ") + name;
   Game game(2);
   uint32_t count = 0;
   game.provider->GetImages(&count, nullptr);
   Check(count == 2, "the game gets as many as it asks for" + what + GetText(count));
   std::vector<VkImage> images(count);
   game.provider->GetImages(&count, images.data());
   {
      const std::scoped_lock lock(driver.mutex);
      driver.game_images = images;
      driver.shown_games = driver.images_back = 0;
      driver.came_late = false;
      driver.holds_images = true;
   }
   const Counts before = GetCounts();
   // It has the next frame's image already, so it waits for the one that it just presented
   bool goes_on = game.Acquire() == VK_SUCCESS;
   constexpr int FRAMES = 30;
   for (int i = 0; i < FRAMES && goes_on; i++)
   {
      goes_on = game.acquired.size() == 2 || game.Acquire() == VK_SUCCESS;
      Sleep(40);
      goes_on = goes_on && game.Present() == VK_SUCCESS && game.Acquire(10'000) == VK_SUCCESS;
      if (goes_on)
      {
         const std::scoped_lock lock(driver.mutex);
         driver.images_back++;
      }
      driver.changed.notify_all();
   }
   Check(goes_on, "it draws on" + what);
   game.provider->WaitIdle();
   {
      const std::scoped_lock lock(driver.mutex);
      Check(driver.shown_games == FRAMES && !driver.came_late, "and has each image back before that is shown" + what + GetText(driver.shown_games));
      driver.holds_images = false;
      driver.game_images.clear();
   }
   const uint32_t presents = GetCounts().presents - before.presents;
   Check(presents >= (generates ? 2 * FRAMES - 5 : FRAMES), "all are shown" + what + GetText(presents)); // The first ones have no pace
}

// The game's work waits for a value that the CPU signals later, in a step of the game's own that comes after the call
void TestStuck(const char* name)
{
   const std::string what = std::string(", ") + name;
   Game game;
   game.PresentFrames(20);
   game.provider->WaitIdle();
   const Counts before = GetCounts();
   SetStuck(true);
   bool ahead = true;
   const double start = GetSeconds();
   for (int i = 0; i < 4; i++) // More than Luma has slots
      ahead &= game.Acquire() == VK_SUCCESS && game.Present() == VK_SUCCESS;
   Check(ahead, "the game gets four frames ahead of its stuck work" + what);
   Check(GetSeconds() - start < 2.5, "it waits for that a second at most" + what);
   Check(game.Acquire(0) == VK_SUCCESS && game.Acquire(0) == VK_NOT_READY, "it gets each of its five images, and not one it still draws to" + what);
   Sleep(1500); // Two seconds after the first one
   Counts counts = GetCounts();
   Check(counts.presents == before.presents && counts.acquires == before.acquires, "nothing of an unfinished frame is shown" + what + GetText(counts.presents - before.presents));
   Check(counts.warnings == before.warnings + 1, "the log tells it, once" + what + GetText(uint32_t(counts.warnings - before.warnings)));
   SetStuck(false);
   game.provider->WaitIdle();
   counts = GetCounts();
   Check(counts.presents >= before.presents + 4, "all are shown once the work goes on" + what + GetText(counts.presents - before.presents));
   Check(game.Present() == VK_SUCCESS && game.PresentFrames(5), "and the next ones" + what);
}

void TestStuckWaitIdle()
{
   Game game;
   SetStuck(true);
   game.PresentFrames(1);
   std::thread other([] {
      Sleep(300);
      SetStuck(false);
   });
   game.provider->WaitIdle();
   other.join();
   game.provider->WaitIdle();
   Check(GetCounts().presents != 0, "vkDeviceWaitIdle ends once another thread lets the game's work go on");
   SetStuck(true);
   game.PresentFrames(1);
   const double start = GetSeconds();
   game.provider->TurnOff();
   Check(GetSeconds() - start < 3.0, "turning it off ends while the game's work is stuck");
   SetStuck(false);
}

void TestStuckEnd(const char* name)
{
   const std::string what = std::string(", ") + name;
   const uint32_t objects_before = GetCounts().objects;
   {
      Game game;
      game.PresentFrames(20);
      game.provider->WaitIdle();
      SetStuck(true);
      game.PresentFrames(2);
      const Counts before = GetCounts();
      const double start = GetSeconds();
      game.provider->DestroySwapchain();
      Check(GetSeconds() - start < 3.5, "a swapchain ends while the game's work is stuck" + what); // Its generated frames could still be read, and the last frames shown
      Counts counts = GetCounts();
      Check(counts.presents == before.presents && counts.acquires == before.acquires, "without a present of an unfinished frame" + what);
      Check(!generates || counts.ended_helpers == before.ended_helpers + 1, "its helper ends with it" + what);
      Check(!driver.used_after, "what the stuck work uses stays" + what);
      game.CreateSwapchain();
      SetStuck(false);
      Check(game.PresentFrames(5), "the next swapchain's frames are shown" + what);
      game.provider->WaitIdle();
      game.provider->DestroySwapchain();
      const uint32_t left = GetCounts().objects;
      game.CreateSwapchain();
      game.provider->DestroySwapchain();
      Check(GetCounts().objects < left, "the stuck one's objects go once the GPU is done with them" + what + GetText(left));
   }
   Check(GetCounts().objects == objects_before && !driver.used_after, "nothing is left of the device" + what + GetText(GetCounts().objects - objects_before));
}

// A window that is resized ends a helper for each size
void TestEndingHelper()
{
   Game game;
   const auto get_started = [] {
      const std::scoped_lock lock(driver.mutex);
      return driver.started_helpers;
   };
   const auto set_ending = [](bool ending) {
      const std::scoped_lock lock(driver.mutex);
      driver.is_helper_ending = ending;
   };
   const uint32_t before = get_started();
   set_ending(true);
   Check(game.PresentFrames(5) && get_started() == before, "no helper starts while another is ending");
   Check(game.provider->GetIdleReason().contains("is starting"), "the user is told that it's starting");
   set_ending(false);
   game.PresentFrames(5);
   Check(get_started() == before + 1, "one starts after that" + GetText(get_started() - before));
}

void TestLost()
{
   Game game;
   game.PresentFrames(5);
   game.provider->WaitIdle();
   const Counts before = GetCounts();
   SetStuck(true);
   game.PresentFrames(1);
   {
      const std::scoped_lock lock(driver.mutex);
      driver.is_lost = true;
   }
   driver.changed.notify_all();
   VkResult told = VK_SUCCESS;
   for (int i = 0; i < 100 && told == VK_SUCCESS; i++)
   {
      Sleep(10);
      told = game.Acquire(100);
   }
   const Counts counts = GetCounts();
   Check(told == VK_ERROR_DEVICE_LOST, "the game is told when the device fails before its frame is drawn");
   Check(counts.presents == before.presents && counts.acquires == before.acquires, "nothing of that frame is shown");
   {
      const std::scoped_lock lock(driver.mutex);
      driver.is_lost = false;
   }
   SetStuck(false);
}
} // namespace

// The provider only generates for the window in front. These come before user32.lib's.
// clang-format off
extern "C" {
HWND WINAPI FakeForegroundWindow()
{
   return WINDOW;
}

HWND WINAPI FakeAncestor(HWND window, UINT)
{
   return window;
}

extern const auto __imp_GetForegroundWindow = &FakeForegroundWindow;
extern const auto __imp_GetAncestor = &FakeAncestor;
}
// clang-format on

// Of the rest of Core, as much as the provider needs
namespace Luma {
void Log::Write(Level level, std::string_view message)
{
   const std::scoped_lock lock(driver.mutex);
   if (level != Level::Info)
      driver.warnings.emplace_back(message);
}

void Notifications::Post(Kind, std::string message, Duration)
{
   Check(false, "no failure for the user: " + message);
}

System::Display::Info System::Display::Query(HWND, IDXGIOutput*)
{
   return {};
}

bool System::Modules::IsWine()
{
   return false;
}

namespace Resources {
namespace Database::Vulkan {
const std::shared_ptr<Resources::Vulkan::Owner>& GetOwner(const DeviceDispatch& dispatch)
{
   static const auto owner = std::make_shared<Resources::Vulkan::Owner>(dispatch);
   return owner;
}
} // namespace Database::Vulkan

namespace {
Resources::Vulkan::Owned Own(const std::shared_ptr<Resources::Vulkan::Owner>& owner)
{
   return Resources::Vulkan::Owned(owner, [](const Resources::Vulkan::Owner&) { Destroy(true); });
}
} // namespace

std::expected<Allocator::Vulkan::AllocatedImage, Allocator::Vulkan::AllocationError> Allocator::Vulkan::Allocate(const std::shared_ptr<Owner>& owner, VkImageCreateInfo)
{
   return AllocatedImage{.handle = Make<VkImage>(), .size = 1, .owned = Own(owner)};
}

namespace Imports::Vulkan {
std::expected<LUID, std::string> GetAdapter(const Hooks::Vulkan::InstanceDispatch&, const DeviceDispatch&)
{
   return LUID{};
}

bool CanImport(const Hooks::Vulkan::InstanceDispatch&, VkPhysicalDevice, const ImageDesc&)
{
   return true;
}

std::expected<AllocatedImage, AllocationError> ImportImage(const std::shared_ptr<Owner>& owner, Handle, const ImageDesc&)
{
   return AllocatedImage{.handle = Make<VkImage>(), .size = 1, .owned = Own(owner)};
}

std::expected<Semaphore, AllocationError> CreateTimeline(const std::shared_ptr<Owner>& owner)
{
   return Semaphore{.handle = Make<VkSemaphore>(), .owned = Own(owner)};
}

std::expected<Semaphore, AllocationError> ImportFence(const std::shared_ptr<Owner>& owner, Handle)
{
   auto fence = CreateTimeline(owner);
   const std::scoped_lock lock(driver.mutex);
   if (driver.fence_in == VK_NULL_HANDLE || driver.fence_out != VK_NULL_HANDLE)
   {
      driver.fence_in = fence->handle; // The first of a helper's two
      driver.fence_out = VK_NULL_HANDLE;
   }
   else
      driver.fence_out = fence->handle;
   return fence;
}

Handle TakeHandle(uint64_t&)
{
   return Handle(INVALID_HANDLE_VALUE);
}

void BeginImages(const Hooks::Vulkan::DeviceFunctions&, VkCommandBuffer, std::span<const VkImage>) {}

void GiveImages(const Hooks::Vulkan::DeviceFunctions&, VkCommandBuffer, uint32_t, std::span<const VkImage>) {}

void TakeImages(const Hooks::Vulkan::DeviceFunctions&, VkCommandBuffer, uint32_t, std::span<const VkImage>) {}
} // namespace Imports::Vulkan
} // namespace Resources

namespace Hooks {
Scope::Guard::Guard() {}

Scope::Guard::~Guard() {}

namespace Vulkan {
std::shared_ptr<InstanceDispatch> FindInstance(const void*)
{
   return GetInstance();
}

void RecordQueueFamily(VkQueue, uint32_t) {}

QueueCall::QueueCall(const DeviceDispatch&, VkQueue, Kind) {}

QueueCall::~QueueCall() {}

VkResult WaitIdle(const DeviceDispatch& dispatch, PFN_vkDeviceWaitIdle wait)
{
   return wait(dispatch.device);
}

VkResult CreateCommandBuffer(const DeviceDispatch&, uint32_t family, VkCommandPool& pool, VkCommandBuffer& command_buffer)
{
   pool = Make<VkCommandPool>();
   pool_families[pool] = family;
   command_buffer = ToHandle<VkCommandBuffer>(uint64_t(pool));
   return VK_SUCCESS;
}
} // namespace Vulkan
} // namespace Hooks

namespace Effects {
double LowLatency::GetTimeMs()
{
   return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void LowLatency::SleepUntil(double time_ms)
{
   if (const double left_ms = time_ms - GetTimeMs(); left_ms > 0.0)
      std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(left_ms));
}

void LowLatency::FrameLimiter::Wait(double) {}

namespace FG {
Provider GetProvider()
{
   return Provider::FsrFg;
}

const Options& GetOptions()
{
   static const Options OPTIONS;
   return OPTIONS;
}

bool ShouldGenerate()
{
   return generates;
}

uint32_t ClampGeneratedFrames(uint32_t requested, const Capabilities& capabilities)
{
   return std::clamp(requested, 1u, capabilities.max_generated_frames);
}

// The helper
namespace Bridge {
bool HasFiles(Type)
{
   return true;
}

bool IsHelperEnding()
{
   const std::scoped_lock lock(driver.mutex);
   return driver.is_helper_ending;
}

bool Process::CreateMessage(const LUID&)
{
   static Message shared[8];
   static uint32_t count = 0;
   message = &shared[count++ % 8];
   message->generated_frames = 0;
   return true;
}

bool Process::Launch()
{
   process.Attach(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentProcessId())); // One that runs
   const std::scoped_lock lock(driver.mutex);
   driver.started_helpers++;
   return true;
}

HelperStatus Process::Poll(Capabilities&, std::string&)
{
   return HelperStatus::Ready;
}

void Process::End(std::move_only_function<void(Message&)>)
{
   message = nullptr;
   if (!process.IsValid())
      return;
   process.Close();
   const std::scoped_lock lock(driver.mutex);
   driver.ended_helpers++;
}
} // namespace Bridge
} // namespace FG
} // namespace Effects
} // namespace Luma

int main()
{
   setvbuf(stdout, nullptr, _IONBF, 0); // A crash comes after the last check
   TestFrames();
   TestTwoImages("without generated frames");
   TestStuck("without generated frames");
   TestStuckEnd("without generated frames");
   TestStuckWaitIdle();
   generates = true;
   TestTwoImages("with generated frames");
   TestStuck("with generated frames");
   TestStuckEnd("with generated frames");
   TestEndingHelper();
   generates = false;
   TestLost();
   for (const std::string& warning : driver.warnings)
      std::printf("         the log: %s\n", warning.c_str());
   std::printf("%d failed\n", failures);
   return failures;
}
