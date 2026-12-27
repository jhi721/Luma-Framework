// Core's state of Vulkan swapchains and memory with two devices whose handles are equal, as those that aren't pointers may be, and with one that is
// destroyed: each has its own, and only its own goes with it. No Vulkan call leaves this process.

#include <cstdio>
#include <map>
#include <set>
#include <vector>

#include "Display/DisplayMode.hpp"
#include "Display/Swapchain.hpp"
#include "Display/Vulkan/VulkanComposition.hpp"
#include "Display/Vulkan/VulkanMirror.hpp"
#include "Display/Vulkan/VulkanPresentSemaphores.hpp"
#include "Display/Vulkan/VulkanQueueTransfer.hpp"
#include "Effects/FrameGeneration/Vulkan/VulkanFrameGeneration.hpp"
#include "Effects/LowLatency/LowLatencyModule.hpp"
#include "Handlers/Vulkan/VulkanLateSwapchains.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Log/Log.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Trace/DebugDraw.hpp"
#include "Trace/Vulkan/VulkanMemoryStats.hpp"
#include "Tracking/Vulkan/VulkanPasses.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"

using namespace Luma;
using namespace Luma::Display::Swapchain::Vulkan;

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

constexpr uint32_t GRAPHICS = 0, COMPUTE = 1;
const VkSwapchainKHR SWAPCHAIN = ToHandle<VkSwapchainKHR>(1001); // Both devices'
const VkSurfaceKHR SURFACE = ToHandle<VkSurfaceKHR>(501);

// What the driver has of a device's, by handles that count from the same for each
struct Objects
{
   uint64_t next = 7000;
   std::multiset<uint64_t> alive;
   bool busy = false; // Its fences aren't signaled
};

std::map<VkDevice, Objects> driver;
uint32_t applied = 0; // How often the shaders got a swapchain's display settings
std::vector<VkDevice> waited; // The devices of Handlers::Vulkan::WaitForSwapchain

template <typename Info, typename Handle>
VkResult VKAPI_CALL Create(VkDevice device, const Info*, const VkAllocationCallbacks*, Handle* handle)
{
   Objects& objects = driver.at(device);
   objects.alive.insert(objects.next);
   *handle = ToHandle<Handle>(objects.next++);
   return VK_SUCCESS;
}

template <typename Handle>
void VKAPI_CALL Destroy(VkDevice device, Handle handle, const VkAllocationCallbacks*)
{
   std::multiset<uint64_t>& alive = driver.at(device).alive;
   if (const auto found = alive.find((uint64_t)handle); found != alive.end())
      alive.erase(found);
   else if (handle != VK_NULL_HANDLE)
      Check(false, "the driver: an object is destroyed with the device that has it");
}

void SetFakes(DeviceDispatch& dispatch, uint64_t handle)
{
   dispatch.device = ToHandle<VkDevice>(handle);
   dispatch.graphics_queue = ToHandle<VkQueue>(handle * 10 + GRAPHICS);
   dispatch.graphics_queue_family = GRAPHICS;
   dispatch.graphics_queue_use = std::make_shared<Hooks::Vulkan::GraphicsQueueUse>();
   dispatch.creation.compute_families = {COMPUTE};
   dispatch.get_swapchain_images = [](VkDevice, VkSwapchainKHR, uint32_t* count, VkImage* images) {
      *count = 1;
      if (images)
         *images = ToHandle<VkImage>(9000);
      return VK_SUCCESS;
   };
   Hooks::Vulkan::DeviceFunctions& vk = dispatch.functions;
   vk.CreateImage = &Create<VkImageCreateInfo, VkImage>;
   vk.DestroyImage = &Destroy<VkImage>;
   vk.GetImageMemoryRequirements = [](VkDevice, VkImage, VkMemoryRequirements* requirements) { *requirements = {.size = 1, .alignment = 1, .memoryTypeBits = 1}; };
   vk.AllocateMemory = &Create<VkMemoryAllocateInfo, VkDeviceMemory>;
   vk.FreeMemory = &Destroy<VkDeviceMemory>;
   vk.BindImageMemory = [](VkDevice, VkImage, VkDeviceMemory, VkDeviceSize) { return VK_SUCCESS; };
   vk.CreateSemaphore = &Create<VkSemaphoreCreateInfo, VkSemaphore>;
   vk.DestroySemaphore = &Destroy<VkSemaphore>;
   vk.CreateFence = &Create<VkFenceCreateInfo, VkFence>;
   vk.DestroyFence = &Destroy<VkFence>;
   vk.ResetFences = [](VkDevice, uint32_t, const VkFence*) { return VK_SUCCESS; };
   vk.WaitForFences = [](VkDevice device, uint32_t, const VkFence*, VkBool32, uint64_t timeout) {
      return driver.at(device).busy && timeout != UINT64_MAX ? VK_TIMEOUT : VK_SUCCESS;
   };
   vk.CreateCommandPool = &Create<VkCommandPoolCreateInfo, VkCommandPool>;
   vk.DestroyCommandPool = &Destroy<VkCommandPool>;
   vk.AllocateCommandBuffers = [](VkDevice, const VkCommandBufferAllocateInfo*, VkCommandBuffer* command_buffer) {
      *command_buffer = ToHandle<VkCommandBuffer>(41);
      return VK_SUCCESS;
   };
   vk.BeginCommandBuffer = [](VkCommandBuffer, const VkCommandBufferBeginInfo*) { return VK_SUCCESS; };
   vk.EndCommandBuffer = [](VkCommandBuffer) { return VK_SUCCESS; };
   vk.CmdPipelineBarrier = [](VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags, uint32_t, const VkMemoryBarrier*, uint32_t,
                              const VkBufferMemoryBarrier*, uint32_t, const VkImageMemoryBarrier*) {};
   vk.QueueSubmit = [](VkQueue, uint32_t, const VkSubmitInfo*, VkFence) { return VK_SUCCESS; };
}

struct FakeDispatch : DeviceDispatch
{
   explicit FakeDispatch(uint64_t handle) { SetFakes(*this, handle); }
};

// A game with a device for each of its windows
struct Game
{
   FakeDispatch first{11}, second{12};
   Objects &first_objects = driver[first.device] = {}, &second_objects = driver[second.device] = {};
};

SwapchainInfo GetInfo(const DeviceDispatch& dispatch, uint32_t width)
{
   return {.swapchain = SWAPCHAIN, .device = dispatch.device, .surface = SURFACE, .width = width, .height = 1};
}

void TestRegistry()
{
   Game game;
   TrackCreated(GetInfo(game.first, 1));
   TrackCreated(GetInfo(game.second, 2));
   const auto get_width = [](const DeviceDispatch& dispatch) {
      const std::optional<SwapchainInfo> info = Find(dispatch.device, SWAPCHAIN);
      return info ? info->width : 0;
   };
   Check(get_width(game.first) == 1 && get_width(game.second) == 2, "registry: each device's swapchain is its own");
   Check(IsReplaced(game.first.device, SWAPCHAIN) && !IsReplaced(game.second.device, SWAPCHAIN), "registry: the later one has the window");
   TrackDestroyed(game.second.device, SWAPCHAIN);
   Check(get_width(game.first) == 1 && get_width(game.second) == 0, "registry: only the destroyed one goes");
   ForgetDevice(game.first.device);
   Check(!HasSwapchains(), "registry: the rest goes with its device");
}

void TestMirrors()
{
   Game game;
   const auto add = [](const DeviceDispatch& dispatch, uint32_t width, uint32_t images) {
      const VkSwapchainCreateInfoKHR info = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .imageFormat = VK_FORMAT_B8G8R8A8_UNORM, .imageExtent = {width, 1}};
      Request request;
      request.info = info;
      const std::vector<VkImage> real(images);
      return AddMirror(dispatch, SWAPCHAIN, info, request, nullptr, real) && ApplyOutputMode(dispatch.device, SWAPCHAIN);
   };
   const auto count = [](const DeviceDispatch& dispatch) { return GetGameImages(dispatch.device, SWAPCHAIN).size(); };
   const auto compose = [](const DeviceDispatch& dispatch) { return Compose(dispatch, SWAPCHAIN, dispatch.graphics_queue, 0, {}); };
   const bool added = add(game.first, 1, 2) && add(game.second, 2, 3);
   Check(added && count(game.first) == 2 && count(game.second) == 3, "mirror: each device's game has its own images");
   Check(compose(game.first) == ToHandle<VkSemaphore>(11) && compose(game.second) == ToHandle<VkSemaphore>(12), "mirror: and its own composition");
   compose(game.first);
   applied = 0;
   compose(game.second);
   compose(game.second);
   Check(applied == 1, "mirror: the shaders get the display settings of the one that is presented, once");
   RecordStatus(GetInfo(game.second, 2), true);
   RemoveMirror(game.first.device, SWAPCHAIN);
   Check(!HasMirror(game.first.device, SWAPCHAIN) && game.first_objects.alive.empty(), "mirror: a destroyed swapchain's goes, with its images");
   Check(count(game.second) == 3 && game.second_objects.alive.size() == 6 && GetStatus() && GetStatus()->game_size.width == 2, "mirror: the other one stays, and its status");
   RemoveMirrors(game.first.device);
   Check(HasMirror(game.second.device, SWAPCHAIN), "mirror: also when the first device goes");
   RemoveMirrors(game.second.device);
   Check(!HasMirrors() && game.second_objects.alive.empty() && !GetStatus(), "mirror: nothing is left without the second");
}

void TestSemaphores()
{
   Game game;
   const auto get = [](const DeviceDispatch& dispatch) { return GetPresentSemaphore(dispatch, SWAPCHAIN, PresentWork::Overlay, 0); };
   get(game.first);
   get(game.second);
   Check(game.first_objects.alive.size() == 1 && game.second_objects.alive.size() == 1, "semaphores: each device's present waits for its own");
   DestroyPresentSemaphores(game.first.device, SWAPCHAIN);
   Check(game.first_objects.alive.empty() && game.second_objects.alive.size() == 1, "semaphores: a destroyed swapchain's go, the other one's stay");
   get(game.first);
   DestroyPresentSemaphores(game.second.device);
   Check(game.first_objects.alive.size() == 1 && game.second_objects.alive.empty(), "semaphores: a device's go with it");
   DestroyPresentSemaphores(game.first.device);
}

void TestTransfers()
{
   Game game;
   const auto present = [](const DeviceDispatch& dispatch) {
      QueueTransfer transfer(dispatch, ToHandle<VkQueue>((uint64_t)dispatch.device * 10 + COMPUTE));
      transfer.Add(GetInfo(dispatch, 1), 0);
      return transfer.Begin({}) != VK_NULL_HANDLE && transfer.End({}) != VK_NULL_HANDLE;
   };
   const bool moved = present(game.first) && present(game.second);
   Check(moved && !game.first_objects.alive.empty() && game.first_objects.alive.size() == game.second_objects.alive.size(), "transfer: each device has its own objects");
   game.second_objects.busy = true;
   Check(WaitForTransfer(game.first.device, SWAPCHAIN, 0) && !WaitForTransfer(game.second.device, SWAPCHAIN, 0), "transfer: a wait is for its own device's work");
   RemoveTransfer(game.first.device, SWAPCHAIN);
   Check(game.first_objects.alive.empty() && !game.second_objects.alive.empty(), "transfer: a destroyed swapchain's go, the other one's stay");
   present(game.first);
   RemoveTransfers(game.second.device);
   Check(!game.first_objects.alive.empty() && game.second_objects.alive.empty(), "transfer: a device's go with it");
   RemoveTransfers(game.first.device);
}

void TestLate()
{
   namespace Late = Handlers::Vulkan::LateSwapchains;
   Game game;
   for (const DeviceDispatch* dispatch : {&game.first, &game.second})
      Late::Add({.device = dispatch->device, .swapchain = SWAPCHAIN, .surface = SURFACE});
   const auto taken = Late::TakeFinished(game.second.device, VK_NULL_HANDLE, 0);
   Check(taken && taken->device == game.second.device && waited == std::vector{game.second.device}, "late: a device's swapchain is waited for with its device");
   const auto other = Late::TakeFinished(game.first.device, VK_NULL_HANDLE, 0);
   Check(other && other->device == game.first.device && !Late::Has(SURFACE), "late: the other one is still there to be destroyed");
}

void TestMemory()
{
   namespace Stats = Trace::Stats::Vulkan;
   const Game game;
   const VkDeviceMemory memory = ToHandle<VkDeviceMemory>(7000);
   const auto allocate = [&](const DeviceDispatch& dispatch, VkDeviceSize size) {
      const uint64_t before = Stats::GetMemoryStats().reusable;
      Stats::RecordAllocation(dispatch.device, {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = size}, memory, Stats::GetTicks());
      return Stats::GetMemoryStats().reusable != before; // Whether a pool could have had it
   };
   allocate(game.first, 100);
   allocate(game.second, 10000);
   Stats::RecordFree(game.first.device, memory);
   Check(!allocate(game.second, 100) && allocate(game.first, 100), "memory: what a device freed is its own to use again, in its own size");
   Stats::RecordFree(game.first.device, memory);
   Stats::ForgetDevice(game.first.device);
   Check(!allocate(game.first, 100), "memory: a new device with a destroyed one's handle has none of it");
}
} // namespace

// Of the rest of Core, as much as these need
namespace Luma {
void Log::Write(Level, std::string_view) {}

System::Display::Info System::Display::Query(HWND, IDXGIOutput*)
{
   return {};
}

bool System::Display::HasChanged(const Info&)
{
   return false;
}

bool System::Display::SetHdrEnabled(HWND, bool)
{
   return false;
}

namespace Display {
namespace Swapchain {
Mode GetMode()
{
   return Mode::Mirror;
}

bool ManagesOutput(Mode)
{
   return true;
}

bool IsBorderless()
{
   return false;
}

bool SetsHdrMetadata()
{
   return false;
}

float GetScale()
{
   return 1.f;
}

bool StartsScaled()
{
   return false;
}

OutputMode GetOutputMode(bool, bool)
{
   return OutputMode::Sdr;
}

bool RequestsHdr(bool)
{
   return false;
}

bool HasDisplayChanged(const System::Display::Info&, const System::Display::Info&)
{
   return false;
}

void LogDisplay(const System::Display::Info&) {}

std::string_view GetName(OutputMode)
{
   return {};
}
} // namespace Swapchain

void DisplayMode::ApplyOutputMode(bool, const System::Display::Info&, HWND, bool, bool)
{
   applied++;
}

namespace Composition {
std::optional<Pass> Plan(const Inputs&)
{
   return Pass();
}

namespace Vulkan {
// Its semaphore is named after the device it was made with
std::expected<std::unique_ptr<Renderer>, std::string> Renderer::Create(const DeviceDispatch& dispatch, const Images&)
{
   std::unique_ptr<Renderer> renderer(new Renderer());
   renderer->device = dispatch.device;
   return renderer;
}

Renderer::~Renderer() = default;

VkSemaphore Renderer::Compose(const DeviceDispatch&, VkQueue, uint32_t, const Pass&, std::span<const VkSemaphore>, Hudless&)
{
   return ToHandle<VkSemaphore>((uint64_t)device);
}

VkSemaphore Renderer::Prepare(const DeviceDispatch&, VkQueue, uint32_t, std::span<const VkSemaphore>)
{
   return VK_NULL_HANDLE;
}

bool Renderer::WaitForWork(uint64_t)
{
   return true;
}
} // namespace Vulkan
} // namespace Composition
} // namespace Display

namespace Effects {
VkImageLayout FG::Vulkan::GetPresentLayout(const DeviceDispatch&, VkSwapchainKHR)
{
   return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
}

Resources::Database::Vulkan::Image FG::Vulkan::FindHudless(const DeviceDispatch&, VkSwapchainKHR)
{
   return {};
}

void FG::Vulkan::SetComposedHudless(const DeviceDispatch&, const Resources::Database::Vulkan::Image&) {}

bool LowLatency::IsNeeded()
{
   return false;
}
} // namespace Effects

namespace Resources::Upgrade::Vulkan {
bool HasUpgrades(const DeviceDispatch&)
{
   return false;
}

VkFormat GetSwapchainFormat(const DeviceDispatch&, const VkSwapchainCreateInfoKHR& game)
{
   return game.imageFormat;
}

void AddSwapchainImage(const DeviceDispatch&, VkImage, const VkSwapchainCreateInfoKHR&, VkFormat, VkImageUsageFlags) {}

void RemoveImage(DeviceState&, VkImage) {}
} // namespace Resources::Upgrade::Vulkan

bool Utils::Format::Vulkan::IsSrgb(VkFormat)
{
   return false;
}

bool Trace::DebugDraw::IsActive()
{
   return false;
}

VkImageMemoryBarrier Tracking::Vulkan::GetMoveBarrier(VkImage image, const VkImageSubresourceRange&, VkImageLayout, VkImageLayout)
{
   return {.image = image};
}

bool Handlers::Vulkan::WaitForSwapchain(VkDevice device, VkSwapchainKHR, uint64_t)
{
   waited.push_back(device);
   return true;
}

namespace Hooks {
Scope::Guard::Guard() {}

Scope::Guard::~Guard() {}

namespace Vulkan {
std::shared_ptr<InstanceDispatch> FindInstance(const void*)
{
   static const auto INSTANCE = [] {
      auto instance = std::make_shared<InstanceDispatch>();
      instance->get_physical_device_memory_properties = [](VkPhysicalDevice, VkPhysicalDeviceMemoryProperties* properties) {
         *properties = {.memoryTypeCount = 1};
         properties->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
      };
      return instance;
   }();
   return INSTANCE;
}

uint32_t FindQueueFamily(VkQueue queue)
{
   return uint32_t((uint64_t)queue % 10);
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma

bool Luma::Effects::FG::Vulkan::LosesHdr(const Luma::Hooks::Vulkan::DeviceDispatch&)
{
   return false;
}

int main()
{
   setvbuf(stdout, nullptr, _IONBF, 0); // A crash comes after the last check
   TestRegistry();
   TestMirrors();
   TestSemaphores();
   TestTransfers();
   TestLate();
   TestMemory();
   std::printf("%d failed\n", failures);
   return failures;
}
