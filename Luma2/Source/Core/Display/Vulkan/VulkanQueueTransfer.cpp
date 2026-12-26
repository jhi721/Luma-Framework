#include "Display/Vulkan/VulkanQueueTransfer.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>

#include "Display/Vulkan/VulkanMirror.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Log/Log.hpp"
#include "Tracking/Vulkan/VulkanPasses.hpp"

namespace Luma {
namespace Display {
namespace Swapchain {
namespace Vulkan {
namespace {
using Hooks::Vulkan::DeviceDispatch;

constexpr uint64_t PRESENT_WAIT_NS = 2'000'000'000;

// A command buffer on a queue, and the semaphore it signals
struct Half
{
   uint32_t family = UINT32_MAX;
   VkCommandPool pool = VK_NULL_HANDLE;
   VkCommandBuffer commands = VK_NULL_HANDLE;
   VkSemaphore done = VK_NULL_HANDLE;
   VkFence fence = VK_NULL_HANDLE;
   bool in_flight = false; // Something signals the fence: nothing does after a submit that failed
};

// The images released by one queue, then acquired by the other
using Way = std::array<Half, 2>;

// Of a swapchain that is the first of its presents
struct Objects
{
   VkDevice device = VK_NULL_HANDLE;
   Hooks::Vulkan::DeviceFunctions functions;
   std::vector<std::array<Way, 2>> images; // To the graphics queue and back

   bool WaitForWork(uint64_t timeout_ns)
   {
      for (std::array<Way, 2>& ways : images)
      {
         for (Way& way : ways)
         {
            for (Half& half : way)
            {
               if (half.in_flight && !Hooks::Vulkan::IsOver(functions, device, half.fence, timeout_ns))
                  return false;
               half.in_flight = false;
            }
         }
      }
      return true;
   }

   ~Objects()
   {
      Hooks::Scope::Guard scope;
      for (std::array<Way, 2>& ways : images)
      {
         for (const Way& way : ways)
         {
            for (const Half& half : way)
            {
               // A wait that gave up would free them under a slow GPU. A lost device ends it.
               if (half.in_flight)
                  functions.WaitForFences(device, 1, &half.fence, VK_TRUE, UINT64_MAX);
               functions.DestroyFence(device, half.fence, nullptr);
               functions.DestroyCommandPool(device, half.pool, nullptr);
               functions.DestroySemaphore(device, half.done, nullptr);
            }
         }
      }
   }
};

std::mutex objects_mutex;
// Never destroyed: a game can exit with its device alive
auto& objects = *new std::map<SwapchainKey, std::shared_ptr<Objects>>;

std::shared_ptr<Objects> GetObjects(const DeviceDispatch& dispatch, VkSwapchainKHR swapchain)
{
   std::scoped_lock lock(objects_mutex);
   std::shared_ptr<Objects>& found = objects[{dispatch.device, swapchain}];
   if (!found)
   {
      found = std::make_shared<Objects>();
      found->device = dispatch.device;
      found->functions = dispatch.functions;
   }
   return found;
}

bool Prepare(const DeviceDispatch& dispatch, Half& half, uint32_t family)
{
   const Hooks::Vulkan::DeviceFunctions& functions = dispatch.functions;
   if (half.in_flight && functions.WaitForFences(dispatch.device, 1, &half.fence, VK_TRUE, PRESENT_WAIT_NS) != VK_SUCCESS)
      return false;
   half.in_flight = false;
   if (half.family != family)
   {
      functions.DestroyCommandPool(dispatch.device, half.pool, nullptr);
      half.pool = VK_NULL_HANDLE;
      half.family = family;
   }
   const VkSemaphoreCreateInfo semaphore_info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
   if (half.done == VK_NULL_HANDLE && functions.CreateSemaphore(dispatch.device, &semaphore_info, nullptr, &half.done) != VK_SUCCESS)
      return false;
   const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   if (half.fence == VK_NULL_HANDLE && functions.CreateFence(dispatch.device, &fence_info, nullptr, &half.fence) != VK_SUCCESS)
      return false;
   return half.pool != VK_NULL_HANDLE || Hooks::Vulkan::CreateCommandBuffer(dispatch, family, half.pool, half.commands) == VK_SUCCESS;
}

bool Record(const DeviceDispatch& dispatch, VkCommandBuffer commands, std::span<const VkImageMemoryBarrier> barriers)
{
   const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
   if (dispatch.functions.BeginCommandBuffer(commands, &begin) != VK_SUCCESS)
      return false;
   if (!barriers.empty())
   {
      dispatch.functions.CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr,
         uint32_t(barriers.size()), barriers.data());
   }
   return dispatch.functions.EndCommandBuffer(commands) == VK_SUCCESS;
}

bool SubmitHalf(const DeviceDispatch& dispatch, VkQueue queue, Half& half, std::span<const VkSemaphore> wait_semaphores)
{
   dispatch.functions.ResetFences(dispatch.device, 1, &half.fence);
   half.in_flight =
      Hooks::Vulkan::Submit(dispatch, queue, half.commands, wait_semaphores, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, half.done, half.fence) == VK_SUCCESS;
   return half.in_flight;
}

std::atomic<bool> logged = false;
std::atomic<bool> failure_logged = false;
} // namespace

QueueTransfer::QueueTransfer(const DeviceDispatch& used_dispatch, VkQueue queue) : dispatch(used_dispatch), present_queue(queue), draw_queue(queue)
{
   if (!Hooks::Vulkan::LacksGraphics(dispatch, queue))
      return;
   draw_queue = Hooks::Vulkan::ShareGraphicsQueue(dispatch);
   active = draw_queue != VK_NULL_HANDLE;
   if (logged.exchange(true))
      return;
   if (active)
      Log::Info("Swapchain: the game presents on a queue without graphics (family {}), Luma draws on its graphics queue (family {})", Hooks::Vulkan::FindQueueFamily(queue), dispatch.graphics_queue_family);
   else
      Log::Warning("Swapchain: the game presents on a queue without graphics (family {}) and has no graphics queue: Luma can't draw", Hooks::Vulkan::FindQueueFamily(queue));
}

void QueueTransfer::Add(const SwapchainInfo& swapchain, uint32_t image_index)
{
   if (draw_queue == present_queue)
      return;
   const std::vector<VkImage> own = dispatch.GetSwapchainImages(swapchain.swapchain);
   const std::vector<VkImage> game = GetGameImages(dispatch.device, swapchain.swapchain);
   if (image_index >= own.size())
      return;
   if (images.empty())
      first_index = image_index;
   Image image = {.swapchain = swapchain.swapchain, .index = image_index, .game = own[image_index], .concurrent = swapchain.concurrent};
   if (image_index < game.size())
      image.composed = std::exchange(image.game, game[image_index]);
   images.push_back(image);
}

bool QueueTransfer::Move(bool back, std::span<const VkSemaphore> wait_semaphores, VkSemaphore& semaphore)
{
   Hooks::Scope::Guard scope;
   const std::shared_ptr<Objects> found = GetObjects(dispatch, images.front().swapchain);
   if (found->images.size() <= first_index)
      found->images.resize(first_index + 1);
   Way& way = found->images[first_index][back];
   const std::array queues = {back ? draw_queue : present_queue, back ? present_queue : draw_queue};
   const std::array families = {Hooks::Vulkan::FindQueueFamily(queues[0]), Hooks::Vulkan::FindQueueFamily(queues[1])};

   std::vector<VkImageMemoryBarrier> barriers;
   for (const Image& image : images)
   {
      if (image.concurrent)
         continue;
      // What composition replaces has no contents to keep on the way there
      for (const VkImage moved : {image.game, back && image.is_composed ? image.composed : VK_NULL_HANDLE})
      {
         if (moved == VK_NULL_HANDLE)
            continue;
         // The same on both queues. What the release makes visible, and the acquire available, is ignored.
         VkImageMemoryBarrier& barrier = barriers.emplace_back(Tracking::Vulkan::GetMoveBarrier(moved, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS},
            VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR));
         barrier.srcQueueFamilyIndex = families[0];
         barrier.dstQueueFamilyIndex = families[1];
      }
   }
   for (size_t i = 0; i < way.size(); i++)
   {
      if (!Prepare(dispatch, way[i], families[i]) || !Record(dispatch, way[i].commands, barriers))
         return false;
   }
   // One after the other: the second can fail once the first has taken the semaphores
   for (size_t i = 0; i < way.size(); i++)
   {
      if (!SubmitHalf(dispatch, queues[i], way[i], i == 0 ? wait_semaphores : std::span<const VkSemaphore>(&semaphore, 1)))
         return false;
      semaphore = way[i].done;
   }
   return true;
}

VkSemaphore QueueTransfer::Begin(std::span<const VkSemaphore> wait_semaphores)
{
   if (draw_queue == present_queue)
      return VK_NULL_HANDLE;
   VkSemaphore semaphore = VK_NULL_HANDLE;
   if (active && !images.empty() && Move(false, wait_semaphores, semaphore))
      return semaphore;
   if (active && !failure_logged.exchange(true))
      Log::Error("Swapchain: the game's images couldn't go to its graphics queue, Luma doesn't draw");
   active = false;
   draw_queue = VK_NULL_HANDLE;
   for (const Image& image : images)
   {
      const std::span<const VkSemaphore> waits = semaphore != VK_NULL_HANDLE ? std::span<const VkSemaphore>(&semaphore, 1) : wait_semaphores;
      if (const VkSemaphore prepared = PrepareUncomposed(dispatch, image.swapchain, present_queue, image.index, waits); prepared != VK_NULL_HANDLE)
         semaphore = prepared;
   }
   return semaphore;
}

void QueueTransfer::OnComposed(VkSwapchainKHR swapchain)
{
   if (const auto image = std::ranges::find(images, swapchain, &Image::swapchain); image != images.end())
      image->is_composed = true;
}

VkSemaphore QueueTransfer::End(std::span<const VkSemaphore> wait_semaphores)
{
   if (!active)
      return VK_NULL_HANDLE;
   VkSemaphore semaphore = VK_NULL_HANDLE;
   if (!Move(true, wait_semaphores, semaphore) && !failure_logged.exchange(true))
      Log::Error("Swapchain: the images couldn't go back to the queue the game presents on");
   return semaphore;
}

bool WaitForTransfer(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout_ns)
{
   std::shared_ptr<Objects> found;
   {
      std::scoped_lock lock(objects_mutex);
      if (const auto entry = objects.find({device, swapchain}); entry != objects.end())
         found = entry->second;
   }
   return !found || found->WaitForWork(timeout_ns);
}

void RemoveTransfer(VkDevice device, VkSwapchainKHR swapchain)
{
   // Destroyed after the lock
   const auto removed = [&] {
      std::scoped_lock lock(objects_mutex);
      return objects.extract({device, swapchain});
   }();
}

void RemoveTransfers(VkDevice device)
{
   std::scoped_lock lock(objects_mutex);
   std::erase_if(objects, [device](const auto& entry) { return entry.first.first == device; });
}
} // namespace Vulkan
} // namespace Swapchain
} // namespace Display
} // namespace Luma
