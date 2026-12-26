// When Luma gives back the GPU memory of what isn't used any more: an upscaler's that isn't selected, the database's textures nothing asked for,
// and the cbuffers of the replaced shaders, which a command buffer keeps. And until when the database's tags count. On a Vulkan device made of the functions here, which only count.
// No Vulkan call is made, so it needs no GPU lock. Exit code: the failures.

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <ranges>
#include <set>
#include <thread>
#include <vector>

#include "DeviceData/DeviceData.hpp"
#include "Effects/SuperResolution/SuperResolutionProviders.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Resources/DdsFile.hpp"
#include "Resources/ResourceAllocator.hpp"
#include "Resources/ResourcePool.hpp"
#include "Resources/Vulkan/VulkanLumaCBuffers.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Tracking/Vulkan/VulkanObjects.hpp"
#include "Utils/Hash.hpp"

using namespace Luma;
namespace Database = Resources::Database;
using Database::Invalidation;

namespace {
constexpr uint32_t IDLE_FRAMES = 8;
int failures = 0;
uint64_t frame = 100; // Shaders::GetFrame's
uint8_t contents = 0; // Of the cbuffers
int handle_object = 0;
const VkDevice device = reinterpret_cast<VkDevice>(&handle_object);

std::mutex mutex; // Of what's below
std::set<uint64_t> images; // Alive
uint64_t last_handle = 0;
uint32_t buffers = 0;
std::set<uint64_t> uploaded; // The images a buffer was copied to
bool refuses_memory = false;
bool refuses_staging = false; // That of the buffers alone
bool has_no_type = false; // The resources can't be in the only memory type there is
constexpr VkDeviceSize BUFFER_SIZE = 1 << 20;
std::atomic<uint32_t> dead_clears = 0;

void Check(bool passed, const char* name)
{
   std::printf("  %s %s\n", passed ? "ok  " : "FAIL", name);
   failures += passed ? 0 : 1;
}

template <typename Handle>
Handle MakeHandle()
{
   std::scoped_lock lock(mutex);
   return Handle(++last_handle);
}

bool IsAlive(VkImage image)
{
   std::scoped_lock lock(mutex);
   return images.contains(uint64_t(image));
}

template <typename Info, typename Handle>
VkResult VKAPI_CALL Create(VkDevice, const Info*, const VkAllocationCallbacks*, Handle* created)
{
   *created = MakeHandle<Handle>();
   return VK_SUCCESS;
}

template <typename Handle>
void VKAPI_CALL Destroy(VkDevice, Handle, const VkAllocationCallbacks*)
{
}

const std::shared_ptr<Hooks::Vulkan::DeviceDispatch>& GetDispatch()
{
   static const auto dispatch = [] {
      auto made = std::make_shared<Hooks::Vulkan::DeviceDispatch>();
      made->device = device;
      made->objects = std::make_shared<Tracking::Vulkan::Objects>();
      Hooks::Vulkan::DeviceFunctions& functions = made->functions;
      functions.CreateImage = [](VkDevice, const VkImageCreateInfo*, const VkAllocationCallbacks*, VkImage* image) {
         *image = MakeHandle<VkImage>();
         std::scoped_lock lock(mutex);
         images.insert(uint64_t(*image));
         return VK_SUCCESS;
      };
      functions.DestroyImage = [](VkDevice, VkImage image, const VkAllocationCallbacks*) {
         std::scoped_lock lock(mutex);
         images.erase(uint64_t(image));
      };
      functions.GetImageMemoryRequirements = [](VkDevice, VkImage, VkMemoryRequirements* requirements) { *requirements = {1024, 256, has_no_type ? 2u : 1u}; };
      functions.BindImageMemory = [](VkDevice, VkImage, VkDeviceMemory, VkDeviceSize) { return VK_SUCCESS; };
      functions.CreateImageView = &Create;
      functions.DestroyImageView = &Destroy;
      functions.CreateBuffer = [](VkDevice, const VkBufferCreateInfo*, const VkAllocationCallbacks*, VkBuffer* buffer) {
         *buffer = MakeHandle<VkBuffer>();
         buffers++;
         return VK_SUCCESS;
      };
      functions.DestroyBuffer = [](VkDevice, VkBuffer buffer, const VkAllocationCallbacks*) { buffers -= buffer != VK_NULL_HANDLE; };
      functions.GetBufferMemoryRequirements = [](VkDevice, VkBuffer, VkMemoryRequirements* requirements) { *requirements = {BUFFER_SIZE, 256, has_no_type ? 2u : 1u}; };
      functions.BindBufferMemory = [](VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize) { return VK_SUCCESS; };
      functions.AllocateMemory = [](VkDevice, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks*, VkDeviceMemory* memory) {
         if (refuses_memory || (refuses_staging && info->allocationSize == BUFFER_SIZE))
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
         *memory = VkDeviceMemory(uint64_t(new std::byte[size_t(info->allocationSize)]));
         return VK_SUCCESS;
      };
      functions.FreeMemory = [](VkDevice, VkDeviceMemory memory, const VkAllocationCallbacks*) { delete[] reinterpret_cast<std::byte*>(uint64_t(memory)); };
      functions.MapMemory = [](VkDevice, VkDeviceMemory memory, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags, void** data) {
         *data = reinterpret_cast<void*>(uint64_t(memory));
         return VK_SUCCESS;
      };
      functions.CreateSampler = &Create;
      functions.DestroySampler = &Destroy;
      functions.CreateDescriptorSetLayout = &Create;
      functions.DestroyDescriptorSetLayout = &Destroy;
      functions.CreateDescriptorPool = &Create;
      functions.DestroyDescriptorPool = &Destroy;
      functions.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo* info, VkDescriptorSet* sets) {
         for (uint32_t i = 0; i < info->descriptorSetCount; i++)
            sets[i] = MakeHandle<VkDescriptorSet>();
         return VK_SUCCESS;
      };
      functions.CreateFence = &Create;
      functions.GetFenceStatus = [](VkDevice, VkFence) { return VK_SUCCESS; };
      functions.WaitForFences = [](VkDevice, uint32_t, const VkFence*, VkBool32, uint64_t) { return VK_SUCCESS; };
      functions.DestroyFence = &Destroy;
      functions.DestroySemaphore = &Destroy;
      functions.CreateCommandPool = &Create;
      functions.DestroyCommandPool = &Destroy;
      functions.AllocateCommandBuffers = [](VkDevice, const VkCommandBufferAllocateInfo*, VkCommandBuffer* command_buffer) {
         *command_buffer = MakeHandle<VkCommandBuffer>();
         return VK_SUCCESS;
      };
      functions.BeginCommandBuffer = [](VkCommandBuffer, const VkCommandBufferBeginInfo*) { return VK_SUCCESS; };
      functions.EndCommandBuffer = [](VkCommandBuffer) { return VK_SUCCESS; };
      functions.CmdPipelineBarrier = [](VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags, uint32_t, const VkMemoryBarrier*, uint32_t,
                                        const VkBufferMemoryBarrier*, uint32_t, const VkImageMemoryBarrier*) {};
      functions.CmdClearColorImage = [](VkCommandBuffer, VkImage image, VkImageLayout, const VkClearColorValue*, uint32_t, const VkImageSubresourceRange*) {
         dead_clears += !IsAlive(image);
      };
      functions.CmdCopyBufferToImage = [](VkCommandBuffer, VkBuffer, VkImage image, VkImageLayout, uint32_t, const VkBufferImageCopy*) { uploaded.insert(uint64_t(image)); };
      functions.QueueSubmit = [](VkQueue, uint32_t, const VkSubmitInfo*, VkFence) { return VK_SUCCESS; };
      functions.UpdateDescriptorSets = [](VkDevice, uint32_t, const VkWriteDescriptorSet*, uint32_t, const VkCopyDescriptorSet*) {};
      return made;
   }();
   return dispatch;
}

// The submissions give the new images their contents, and keep them until a later one
void Present(uint32_t count)
{
   for (uint32_t i = 0; i < count; i++)
   {
      Database::Vulkan::OnSubmit(*GetDispatch(), VK_NULL_HANDLE, Database::Vulkan::Image());
      Database::ClearFrameTags(device);
   }
}

// What the tests need of the commands' tracking
VkCommandBuffer AddCommandBuffer()
{
   auto added = std::make_shared<Tracking::Vulkan::CommandBuffer>();
   added->handle = MakeHandle<VkCommandBuffer>();
   const VkCommandBuffer handle = added->handle;
   GetDispatch()->objects->command_buffers.Add(handle, std::move(added));
   return handle;
}

void Submit(VkCommandBuffer command_buffer, VkQueue queue = VK_NULL_HANDLE)
{
   Database::Vulkan::OnSubmit(*GetDispatch(), queue, {&command_buffer, 1});
}

auto GetTexture(uint64_t name, uint32_t size = 64)
{
   return Database::GetTexture(device, name, size, size, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT);
}
} // namespace

namespace Luma {
void Log::Write(Level, std::string_view) {}

DeviceData* Devices::Find(Device) { return nullptr; }

Tracking::Vulkan::CommandBuffer* Tracking::Vulkan::FindCommandBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   return dispatch.objects->command_buffers.Find(command_buffer).get();
}

uint64_t Shaders::GetFrame() { return frame; }

namespace Hooks {
Scope::Guard::Guard() {}

Scope::Guard::~Guard() {}

std::shared_ptr<Vulkan::DeviceDispatch> Vulkan::FindDevice(const void*) { return GetDispatch(); }

const Vulkan::DeviceDispatch* Vulkan::FindDeviceCached(const void*) { return GetDispatch().get(); }

uint32_t Vulkan::FindQueueFamily(VkQueue) { return 0; }

std::shared_ptr<Vulkan::InstanceDispatch> Vulkan::FindInstance(const void*)
{
   static const auto dispatch = [] {
      auto made = std::make_shared<InstanceDispatch>();
      made->get_physical_device_properties = [](VkPhysicalDevice, VkPhysicalDeviceProperties* properties) { properties->limits.maxBoundDescriptorSets = 32; };
      made->get_physical_device_queue_family_properties = [](VkPhysicalDevice, uint32_t* count, VkQueueFamilyProperties* families) {
         if (families)
            families->queueFlags = VK_QUEUE_GRAPHICS_BIT;
         *count = 1;
      };
      made->get_physical_device_memory_properties = [](VkPhysicalDevice, VkPhysicalDeviceMemoryProperties* properties) {
         properties->memoryTypeCount = properties->memoryHeapCount = 1;
         properties->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
         properties->memoryHeaps[0].size = 1 << 30;
      };
      return made;
   }();
   return dispatch;
}
} // namespace Hooks

namespace Resources {
const Pool::Options& Pool::GetOptions()
{
   static const Options options = {.idle_evict_frames = IDLE_FRAMES};
   return options;
}

namespace Textures {
uint64_t GetMipSize(DXGI_FORMAT, uint32_t width, uint32_t height, uint32_t, uint32_t) { return uint64_t(width) * height * 4; }
} // namespace Textures

const LumaCBuffers::Options& LumaCBuffers::GetOptions()
{
   static const Options options;
   return options;
}

void LumaCBuffers::WriteSettings(std::span<std::byte> destination, const Database::CustomData&, const Database::WriteTarget&) { std::ranges::fill(destination, std::byte(contents)); }

void LumaCBuffers::WriteData(std::span<std::byte> destination, const Database::CustomData&, const Database::WriteTarget&) { std::ranges::fill(destination, std::byte(contents)); }
} // namespace Resources
} // namespace Luma

namespace {
void TestProviders()
{
   using namespace Effects::SR;

   struct State
   {
      int released = 0;
   };

   constexpr auto INITIALIZE = [](State&, int*) { return true; };
   Providers::Set<Providers::Provider<Type::Dlss, State, INITIALIZE>, Providers::Provider<Type::LumaTaa, State, INITIALIZE>> set;
   const auto present = [&](Type selected, uint32_t count, uint32_t frames = IDLE_FRAMES) {
      bool released = false;
      for (uint32_t i = 0; i < count; i++)
         released |= Providers::ReleaseUnselected(set, selected, frames, [](auto& provider) { provider.state.released++; });
      return released;
   };
   const int& dlss = std::get<0>(set.providers).state.released;
   const int& taa = std::get<1>(set.providers).state.released;
   for (uint32_t i = 0; i < 10; i++)
      present(i % 2 ? Type::Dlss : Type::LumaTaa, IDLE_FRAMES - 1);
   Check(dlss == 0 && taa == 0, "providers: switched back and forth, neither is released");
   Check(present(Type::Dlss, 1) && taa == 1, "providers: the other one is, after the last switch's frames");
   Check(!present(Type::Dlss, 100) && taa == 1 && dlss == 0, "providers: once, and never the selected one, though nothing is drawn");
   present(Type::LumaTaa, 1);
   present(Type::Dlss, IDLE_FRAMES);
   Check(taa == 2, "providers: again after it was selected again");
   present(Type::None, IDLE_FRAMES);
   Check(dlss == 1 && taa == 2, "providers: the last one with none selected");
   present(Type::LumaTaa, 1);
   Check(!present(Type::None, 100, 0), "providers: never with 0 frames");
}

void TestDatabase()
{
   const auto count = [] { return Resources::Allocator::GetStats().textures; };
   const auto lists = [](std::string_view name) { return std::ranges::contains(Resources::Allocator::GetTextures(), name, &Resources::Allocator::TextureInfo::name); };
   Check(GetTexture("idle"_h)->created && GetTexture("kept"_h)->created && count() == 2 && lists("idle") && lists("kept"), "database: two textures, listed");
   Present(IDLE_FRAMES - 1);
   Check(count() == 2 && !GetTexture("idle"_h)->created, "database: used again in time, it's the same");
   Present(IDLE_FRAMES - 1);
   Check(count() == 2, "database: its frames start again");
   Present(1);
   Check(count() == 1 && !lists("idle") && lists("kept"), "database: released once nothing used it, unlike the one that didn't ask for it");
   Check(!Database::FindTexture(device, "idle"_h) && !Database::FindResource(device, "idle"_h), "database: there is none then");
   Check(GetTexture("idle"_h)->created && !GetTexture("idle"_h)->created, "database: back, its contents are said to be new");
   Check(!GetTexture("kept"_h)->created, "database: the other one's weren't");

   for (uint32_t i = 0; i < 5; i++)
   {
      Present(IDLE_FRAMES - 1);
      Database::FindTexture(device, "idle"_h);
      Present(IDLE_FRAMES - 1);
      Database::FindResource(device, "idle"_h);
   }
   Check(!GetTexture("idle"_h)->created, "database: found every few frames, it stays");

   std::optional<Database::Vulkan::Texture> held = GetTexture("idle"_h); // As a command buffer's
   const VkImage image = held->image;
   Present(10 * IDLE_FRAMES);
   Check(IsAlive(image) && count() == 2 && GetTexture("idle"_h)->image == image, "database: one that a command buffer keeps stays, and is the entry's");
   held.reset();
   Present(IDLE_FRAMES);
   Check(!IsAlive(image) && count() == 1, "database: until it doesn't");
}

// Command buffers of several threads keep what they get, while the frames go by and others change its size
void TestThreads()
{
   std::atomic<bool> stops = false;
   std::atomic<uint32_t> dead = 0, created = 0;
   std::vector<std::jthread> threads;
   for (uint32_t i = 0; i < 4; i++)
      threads.emplace_back([&, i] {
         std::vector<Database::Vulkan::Texture> kept;
         for (uint32_t j = 0; !stops; j++)
         {
            if (const auto texture = GetTexture("threads"_h, 64 + (i == 0 ? j / 64 % 2 : 0)))
            {
               created += texture->created;
               kept.push_back(*texture);
            }
            if (const auto found = Database::FindTexture(device, "threads"_h))
               kept.push_back(*found);
            for (const Database::Vulkan::Texture& texture : kept)
               dead += !IsAlive(texture.image);
            if (kept.size() > 8)
               kept.clear();
            if (j % 32 == 0)
               std::this_thread::sleep_for(std::chrono::microseconds(200)); // Idle for more than its frames
         }
      });
   Present(100'000);
   stops = true;
   threads.clear();
   Check(dead == 0 && dead_clears == 0 && created > 0, "database: no thread's command buffer lost an image it keeps");
   Present(IDLE_FRAMES);
   Check(Resources::Allocator::GetStats().textures == 1, "database: and all are released after them");
}

// A game that records a frame on one thread while another presents the one before it, as DXVK does
void TestTags()
{
   const auto find = [](uint64_t name) { return Database::Vulkan::FindSubmitted(device, name).image; };
   const auto is_tagged = [](uint64_t name) { return Database::FindResource(device, name).tagged; };
   const VkImage depth = GetTexture("depth"_h)->image;
   const VkImage other = GetTexture("other"_h)->image;
   const Database::Vulkan::Image other_image = *Database::FindTexture(device, "other"_h);
   const VkCommandBuffer first = AddCommandBuffer(), second = AddCommandBuffer(), secondary = AddCommandBuffer();
   const auto begin = [](VkCommandBuffer command_buffer) { Tracking::Vulkan::FindCommandBuffer(*GetDispatch(), command_buffer)->ReleaseKept(); };
   Database::TagResource(first, "depth"_h);
   Check(is_tagged("depth"_h) && !find("depth"_h), "tags: the frame's shaders read one at once, a present only once it's submitted");
   Submit(first);
   Check(is_tagged("depth"_h) && find("depth"_h) == depth, "tags: a submitted one is there at the present");
   Database::ClearFrameTags(device);
   Check(!is_tagged("depth"_h) && !find("depth"_h), "tags: and gone after it");

   begin(first);
   Database::TagResource(first, "depth"_h);
   Submit(first);
   Database::TagResource(second, "depth"_h, other_image); // The next frame's, before this one is presented
   Check(find("depth"_h) == depth, "tags: a present has its own frame's, not the one the next frame recorded since");
   Database::ClearFrameTags(device);
   Check(!find("depth"_h) && Database::FindResource(device, "depth"_h).image == other, "tags: the next frame's shaders still read theirs after it");
   Submit(second);
   Check(find("depth"_h) == other, "tags: the next frame's, recorded before the present, is there at its own");
   Database::ClearFrameTags(device);
   Check(!is_tagged("depth"_h) && !find("depth"_h), "tags: and gone after that");

   begin(first);
   begin(second);
   Database::TagResource(secondary, "depth"_h);
   Database::Vulkan::OnExecuteCommands(*GetDispatch(), first, {&secondary, 1});
   Database::ClearFrameTags(device);
   Submit(first);
   Check(find("depth"_h) == depth, "tags: a secondary command buffer's go with the primary one");
   Database::ClearFrameTags(device);
   Check(!is_tagged("depth"_h) && !find("depth"_h), "tags: and end with its frame");
   begin(secondary);

   Database::TagResource(second, "depth"_h);
   Database::ClearFrameTags(device);
   begin(second); // Never submitted
   Database::ClearFrameTags(device);
   Check(!is_tagged("depth"_h) && !find("depth"_h), "tags: one that never ran goes once its command buffer is recorded again");

   auto& images = GetDispatch()->objects->images;
   images.Add(other, std::make_shared<Tracking::Vulkan::Image>(Tracking::Vulkan::Image{.handle = other}));
   Database::Vulkan::Image game_image = other_image;
   game_image.object.reset();
   begin(first);
   Database::TagResource(first, "depth"_h, game_image);
   Submit(first);
   Check(find("depth"_h) == other, "tags: the game's own image is there at the present");
   images.Remove(other); // The game destroys it, and the present that would have ended its frame failed
   Check(!find("depth"_h), "tags: and not once the game destroyed it");
   Database::ClearFrameTags(device);
   begin(first); // As when the device goes
}

// Contents there was no memory for at first, so that the image was zero and used
void TestLateUploads()
{
   const VkQueue first = MakeHandle<VkQueue>(), second = MakeHandle<VkQueue>();
   const std::vector<std::byte> data(64 * 64 * 4);
   const auto get = [&](uint64_t name) { return *Database::GetTexture(device, name, {.width = 64, .height = 64, .format = VK_FORMAT_R8G8B8A8_UNORM, .data = data}); };
   const VkCommandBuffer empty = AddCommandBuffer();
   const auto run = [&](uint64_t name, bool on_both, VkQueue retries) {
      const VkCommandBuffer commands = AddCommandBuffer();
      const Database::Vulkan::Texture before = get(name);
      Database::Vulkan::Reference(commands, before.object);
      refuses_staging = true;
      Submit(commands, first);
      if (on_both)
      {
         Submit(commands, second);
      }
      refuses_staging = false;
      for (int i = 0; i < 2; i++)
      {
         frame++;
         Submit(empty, retries);
      }
      const Database::Vulkan::Texture after = get(name);
      Tracking::Vulkan::FindCommandBuffer(*GetDispatch(), commands)->ReleaseKept();
      Check(uploaded.contains(uint64_t(after.image)) && !after.created, "uploads: they are there once there's memory");
      return std::pair(before.image, after.image);
   };
   const auto alone = run("alone"_h, false, first);
   Check(alone.first == alone.second, "uploads: in the image that only their queue used");
   const auto shared = run("shared"_h, true, first);
   Check(shared.first != shared.second && !uploaded.contains(uint64_t(shared.first)), "uploads: in another one when a second queue can still read the first");
   const auto moved = run("moved"_h, false, second);
   Check(moved.first != moved.second && !uploaded.contains(uint64_t(moved.first)), "uploads: and when another queue uploads them than the one that used it");

   has_no_type = true;
   const auto buffer = Resources::Allocator::Vulkan::CreateDeviceBuffer(Database::Vulkan::GetOwner(*GetDispatch()), 256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   Check(!GetTexture("typeless"_h) && !buffer, "memory: none of a type the resource can't have");
   has_no_type = false;
}

void TestCBuffers()
{
   using namespace Resources::LumaCBuffers::Vulkan;
   constexpr uint32_t FRAMES = 16;
   const uint32_t before = buffers;
   auto made = DeviceSets::Create(*GetDispatch());
   if (!made)
      return Check(false, "cbuffers: made");
   DeviceSets& sets = **made;
   const auto next = [&] {
      frame++;
      contents++;
      return sets.Get();
   };
   const Set first = next();
   Check(sets.Get().handle == first.handle, "cbuffers: the same contents have the same block");
   contents++;
   Check(sets.Get().handle != first.handle && sets.Get().buffer == first.buffer, "cbuffers: others have another one");

   // Recorded once and submitted again and again
   const Set recorded = next();
   std::shared_ptr<const void> command_buffer = *recorded.in_use;
   const std::vector<std::byte> values(recorded.settings.begin(), recorded.settings.end());
   bool overwritten = false, early = false;
   std::vector<VkBuffer> last;
   for (uint32_t i = 0; i < 10 * FRAMES; i++)
   {
      const Set set = next();
      overwritten |= set.buffer == recorded.buffer;
      early |= std::ranges::contains(last | std::views::reverse | std::views::take(FRAMES - 1), set.buffer);
      last.push_back(set.buffer);
   }
   Check(!overwritten && std::ranges::equal(values, recorded.settings), "cbuffers: what a command buffer keeps is never written again");
   Check(!early, "cbuffers: the others aren't for a few frames");
   Check(buffers - before <= FRAMES + 2, "cbuffers: they're used again after that");
   const uint32_t most = buffers;
   command_buffer.reset();
   bool reused = false;
   for (uint32_t i = 0; i < 2 * FRAMES; i++)
      reused |= next().buffer == recorded.buffer;
   Check(reused && buffers == most, "cbuffers: once it's recorded again, its block is too");

   std::vector<std::shared_ptr<const void>> kept;
   for (uint32_t i = 0; i < 2 * FRAMES; i++)
      kept.push_back(*next().in_use);
   refuses_memory = true;
   const Set older = next(), other = next();
   refuses_memory = false;
   Check(older.buffer == other.buffer && older.handle != other.handle && older.settings[0] != other.settings[0], "cbuffers: without memory for more, the last ones' room is used");
   made->reset();
   Check(buffers == before, "cbuffers: all go with the device, though command buffers keep them");
}
} // namespace

int main()
{
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   TestProviders();
   Database::RegisterRuntimeTexture("idle", Invalidation::Idle);
   Database::RegisterRuntimeTexture("kept", Invalidation::SwapchainResize);
   Database::RegisterRuntimeTexture("threads", Invalidation::Idle);
   Database::RegisterRuntimeTexture("depth", Invalidation::None);
   Database::RegisterRuntimeTexture("other", Invalidation::None);
   for (const char* name : {"alone", "shared", "moved", "typeless"})
      Database::RegisterRuntimeTexture(name, Invalidation::None);
   Database::Vulkan::OnCreateDevice(device);
   TestDatabase();
   TestThreads();
   TestTags();
   TestLateUploads();
   Database::Vulkan::OnDestroyDevice(*GetDispatch());
   Check(images.empty() && Resources::Allocator::GetStats().textures == 0, "database: nothing is left after the device");
   TestCBuffers();
   std::printf("%d failures\n", failures);
   return failures;
}
