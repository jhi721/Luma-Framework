#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/ResourceDatabase.hpp"

// LumaSettings, LumaData, Luma's textures and the static samplers for the replaced shaders and Luma's own programs: a descriptor set of
// Luma's own (Bindings::VULKAN_SET), which only a pipeline layout made for it has. The game's sets, layouts and calls stay as they are. The
// sets here have the cbuffers only: one with textures is made for a command buffer (Database::Vulkan). Where the game uses descriptor
// buffers all of it is pushed. Descriptor heaps have no sets nor pushes: the cbuffers' bindings are mapped to addresses in the push data, the
// textures' and samplers' to indices there, of descriptors behind the game's (HeapTail::Vulkan).
namespace Luma {
namespace Resources {
namespace LumaCBuffers {
namespace Vulkan {
using Hooks::Vulkan::DeviceDispatch;

// How a pipeline takes Luma's set
enum class Model : uint8_t
{
   Sets,
   Buffers, // Pushed next to the game's descriptor buffers
   Heaps, // Mapped to the push data and to the game's heaps
};

struct Set
{
   VkDescriptorSet handle = VK_NULL_HANDLE;
   // What it reads, in mapped memory: valid for a few frames, or as long as `in_use` is kept. Empty for no set.
   std::span<const std::byte> settings;
   std::span<const std::byte> data;
   // Where they are, for a set with textures too, or to push
   VkBuffer buffer = VK_NULL_HANDLE;
   VkDeviceAddress address = 0; // The buffer's, for Heaps
   VkDeviceSize settings_offset = 0;
   VkDeviceSize data_offset = 0;
   // A copy of it keeps all of this from being written again, for a command buffer that uses it. Lives as long as the DeviceSets.
   const std::shared_ptr<const void>* in_use = nullptr;
};

struct TextureBinding
{
   uint32_t binding = 0; // From Bindings::VULKAN_FIRST_TEXTURE
   VkImageView view = VK_NULL_HANDLE;
   VkImageLayout layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
   // Heaps: what the view would be made with, in place of one. Without a chain: `usage` is for one that limits it.
   VkImageViewCreateInfo info = {};
   VkImageUsageFlags usage = 0;
};

// Heaps: where Luma's descriptors are, from the start of the bound heaps in their descriptors' alignments
struct HeapIndices
{
   uint32_t textures = 0;
   uint32_t samplers = 0;

   bool operator==(const HeapIndices&) const = default;
};

class DeviceSets
{
public:
   // Heaps: what Bind and BindIndices take of the push data
   static constexpr uint32_t PUSH_DATA_SIZE = 2 * sizeof(VkDeviceAddress) + sizeof(HeapIndices);

   // The error says why the device can't have them
   static std::expected<std::unique_ptr<DeviceSets>, std::string> Create(const DeviceDispatch& dispatch);
   // While the device lives
   ~DeviceSets();
   DeviceSets(const DeviceSets&) = delete;
   DeviceSets& operator=(const DeviceSets&) = delete;

   // The game's layout with Luma's set added: what the game binds and pushes with its own stays valid. The caller destroys it. For Sets and
   // Buffers, as the game's set layouts are.
   std::expected<VkPipelineLayout, std::string> CreateLayout(const VkPipelineLayoutCreateInfo& info, Model model) const;
   // The set layouts of that one. Its error says why there's none.
   std::expected<std::vector<VkDescriptorSetLayout>, std::string> GetSetLayouts(std::span<const VkDescriptorSetLayout> game, Model model) const;

   // Heaps: the bindings of Luma's set for a shader's mappings. Empty when the device has none.
   std::span<const VkDescriptorSetAndBindingMappingEXT> GetMappings() const { return mappings; }

   // Heaps: the PUSH_DATA_SIZE bytes from here on are Luma's while one of its pipelines is bound
   uint32_t GetPushDataOffset() const { return push_data_offset; }

   // Any thread: the set with the cbuffers' contents now
   Set Get();
   // `layout` is one of CreateLayout, none for Heaps. The cbuffers, and for Buffers the static samplers and `textures`.
   void Bind(VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, Model model, const Set& set,
      std::span<const TextureBinding> textures = {}) const;
   // Heaps, for the next call: Bind leaves them as they are
   void BindIndices(VkCommandBuffer command_buffer, const HeapIndices& indices) const;

   VkDescriptorSetLayout GetLayout() const { return set_layout; }

   VkDescriptorSetLayout GetEmptyLayout() const { return empty_layout; }

   // The device can bind as many textures and samplers as the layout has
   bool HasTextures() const { return has_textures; }

   // Why the textures and static samplers can't be bound for the model, empty if they can
   std::string GetTextureError(Model model) const;

   // By Bindings::StaticSampler
   std::span<const VkSamplerCreateInfo> GetSamplerInfos() const { return sampler_infos; }

   // A new set of the layout: `cbuffers` says where the two are
   void Write(VkDescriptorSet set, const Set& cbuffers, std::span<const TextureBinding> textures) const;

private:
   // D3D's constant buffer alignment, which is also the most a Vulkan device can ask for
   static constexpr uint32_t ALIGNMENT = 256;
   static constexpr uint32_t DATA_OFFSET = (SETTINGS_SIZE + ALIGNMENT - 1) / ALIGNMENT * ALIGNMENT;
   static constexpr uint32_t BLOCK_SIZE = DATA_OFFSET + (DATA_SIZE + ALIGNMENT - 1) / ALIGNMENT * ALIGNMENT;
   // A page is written again after this many presents at least, and once no command buffer keeps it: a game may record one far ahead, or submit it
   // again and again. The presents are for what comes between Get and that, and for the command buffers that aren't followed.
   static constexpr uint32_t FRAMES = 16;
   static constexpr uint32_t BLOCKS_PER_FRAME = 32; // Different contents in a frame

   // The blocks of a frame
   struct Page
   {
      explicit Page(const DeviceSets& owner)
          : owner(owner)
      {
      }

      ~Page();
      Page(const Page&) = delete;
      Page& operator=(const Page&) = delete;

      const DeviceSets& owner;
      VkBuffer buffer = VK_NULL_HANDLE;
      VkDeviceMemory memory = VK_NULL_HANDLE;
      VkDescriptorPool pool = VK_NULL_HANDLE;
      std::byte* mapped = nullptr;
      VkDeviceAddress address = 0;
      std::array<VkDescriptorSet, BLOCKS_PER_FRAME> sets = {}; // One per block, never changed
      uint64_t frame = 0; // Its last
      std::shared_ptr<const void> in_use = std::make_shared<char>(); // Only counts: who keeps it can outlive the device
   };

   // The cbuffers of a set, to write into `target` or to push. Points into itself.
   struct Contents
   {
      std::array<VkDescriptorBufferInfo, 2> buffers = {};
      std::array<VkWriteDescriptorSet, 2> writes = {};

      Contents(const Set& cbuffers, VkDescriptorSet target);
      Contents(const Contents&) = delete;
      Contents& operator=(const Contents&) = delete;
   };

   DeviceSets() = default;
   std::expected<void, std::string> CreateSamplers(const DeviceDispatch& dispatch);
   std::expected<void, std::string> Initialize(const DeviceDispatch& dispatch);
   std::expected<Page*, std::string> AddPage();
   static Set ToSet(const Page& page, uint32_t index);

   VkDevice device = VK_NULL_HANDLE;
   Hooks::Vulkan::DeviceFunctions functions;
   Database::WriteTarget target;
   bool has_textures = false;
   std::array<VkSamplerCreateInfo, Bindings::D3D12_STATIC_SAMPLERS> sampler_infos = {}; // By Bindings::StaticSampler
   std::array<VkSampler, Bindings::D3D12_STATIC_SAMPLERS> samplers = {};
   VkDescriptorSetLayout empty_layout = VK_NULL_HANDLE; // Between the game's sets and Luma's
   VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
   // The same for layouts of descriptor buffers, null when the device can't push with them
   VkDescriptorSetLayout empty_buffer_layout = VK_NULL_HANDLE;
   VkDescriptorSetLayout push_layout = VK_NULL_HANDLE;
   uint32_t max_pushes = 0;
   bool pushes_textures = false; // `push_layout` has them and the samplers
   std::vector<VkDescriptorSetAndBindingMappingEXT> mappings;
   uint32_t push_data_offset = UINT32_MAX;
   VkPhysicalDeviceMemoryProperties memory_properties = {};
   bool has_heaps = false;

   std::mutex mutex; // Never held with another lock
   std::vector<std::unique_ptr<Page>> pages;
   Page* current = nullptr;
   uint32_t used = 0; // Blocks of `current`
   std::array<std::byte, BLOCK_SIZE> last = {}; // The last block's contents
};
} // namespace Vulkan
} // namespace LumaCBuffers
} // namespace Resources
} // namespace Luma
