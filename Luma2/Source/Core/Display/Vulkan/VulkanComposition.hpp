#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "Display/DisplayComposition.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Resources/Resources.hpp"
#include "Resources/Vulkan/VulkanResources.hpp"
#include "Shaders/ShaderTypes.hpp"

namespace Luma {
namespace Display {
namespace Composition {
namespace Vulkan {
using Hooks::Vulkan::DeviceDispatch;

struct Images
{
   std::span<const VkImage> sources; // The game's, one per target
   VkFormat source_format = VK_FORMAT_UNDEFINED;
   bool extended_usage = false; // The sources can have usages that their format hasn't
   std::span<const VkImage> targets; // The swapchain's
   VkFormat target_format = VK_FORMAT_UNDEFINED;
   VkImageLayout target_layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR; // Which they are presented in
   VkExtent2D extent = {}; // Of the targets
};

// Frame generation's image without the UI
struct Hudless
{
   Resources::Database::Vulkan::Image source; // Luma's copy of the game's image, in its size. Null: none is made.
   Resources::Database::Vulkan::Image composed; // Like the swapchain's image, in the same format. Null when it wasn't made.
};

// One per swapchain
class Renderer
{
public:
   static std::expected<std::unique_ptr<Renderer>, std::string> Create(const DeviceDispatch& dispatch, const Images& images);
   // While the device lives. Waits for its work.
   ~Renderer();
   Renderer(const Renderer&) = delete;
   Renderer& operator=(const Renderer&) = delete;

   // Presenting thread: the source is in the present layout before and after it, the target in Images::target_layout after it. The first one waits for the shaders
   // of a 32 bit game's first start; the target is black without them. Returns what the present waits for in place of `wait_semaphores`, null when nothing was submitted.
   VkSemaphore Compose(const DeviceDispatch& dispatch, VkQueue queue, uint32_t image_index, const Pass& pass, std::span<const VkSemaphore> wait_semaphores, Hudless& hudless);
   // In place of Compose, on any queue: a target that never got its layout can't be presented, so it gets it without contents. Returns as Compose does.
   VkSemaphore Prepare(const DeviceDispatch& dispatch, VkQueue queue, uint32_t image_index, std::span<const VkSemaphore> wait_semaphores);
   // Whether the GPU is done with all of its work, after at most that long
   bool WaitForWork(uint64_t timeout_ns);

private:
   // One composed image
   struct Output
   {
      VkFramebuffer framebuffer = VK_NULL_HANDLE;
      VkDescriptorSet views = VK_NULL_HANDLE;
      uint32_t index = 0; // Its part of Constants
#if DEVELOPMENT
      std::shared_ptr<const void> debug_draw; // The texture it shows
#endif
   };

   // What a swapchain image's composition uses until its fence
   struct Frame
   {
      VkImage source = VK_NULL_HANDLE;
      VkImage target = VK_NULL_HANDLE;
      bool has_layout = false; // The target, since the first submit that worked
      VkImageView source_view = VK_NULL_HANDLE;
      VkImageView target_view = VK_NULL_HANDLE;
      VkCommandPool command_pool = VK_NULL_HANDLE;
      VkCommandBuffer command_buffer = VK_NULL_HANDLE;
      VkFence fence = VK_NULL_HANDLE;
      bool in_flight = false; // Something signals the fence: nothing does after a submit that failed
      VkSemaphore composed = VK_NULL_HANDLE;
      Output shown;
      Output hudless; // Its framebuffer is made with its target, at the first one
      Resources::Database::Vulkan::Image hudless_source;
      Resources::Database::Vulkan::Image hudless_target;
   };

   // A constant buffer the shaders read, and its place in an output's part of the buffer
   struct CBuffer
   {
      uint32_t entry = 0; // Of Resources::Database
      uint32_t slot = 0;
      uint32_t offset = 0;

      friend bool operator==(const CBuffer&, const CBuffer&) = default;
   };

   // What the shaders' constant buffers need: others after a reload that reads others
   struct Constants
   {
      std::vector<CBuffer> cbuffers;
      uint32_t output_size = 0; // Of an output's part
      VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
      VkPipelineLayout layout = VK_NULL_HANDLE; // The pipeline's
      VkDescriptorPool pool = VK_NULL_HANDLE;
      std::vector<VkDescriptorSet> sets; // By output
      VkBuffer buffer = VK_NULL_HANDLE;
      VkDeviceMemory memory = VK_NULL_HANDLE;
      std::byte* mapped = nullptr;
   };

   Renderer() = default;
   std::expected<void, std::string> Initialize(const DeviceDispatch& dispatch, const Images& images);
   static std::expected<std::vector<CBuffer>, std::string> FindCBuffers(std::span<const Shaders::CompiledShader* const> shaders);
   // Into `created`, which is to be destroyed after an error too
   std::expected<void, std::string> CreateConstants(const DeviceDispatch& dispatch, Constants& created) const;
   std::expected<void, std::string> CreateBuffer(const DeviceDispatch& dispatch, Constants& created) const;
   void Destroy(Constants& destroyed) const;
   std::expected<void, std::string> CreateFrame(Frame& frame, uint32_t index, const Images& images);
   std::expected<void, std::string> CreateOutput(Output& output, uint32_t index);
   VkResult CreateFramebuffer(VkRenderPass pass, VkImageView target, VkFramebuffer& framebuffer) const;
   // The frame isn't in flight
   bool UpdateHudlessTarget(const DeviceDispatch& dispatch, Frame& frame, VkQueue queue) const;
   void WriteView(const Output& output, VkImageView source) const;
   // Follows the published shaders. The last pipeline that worked stays while new ones don't.
   void UpdatePipeline(const DeviceDispatch& dispatch);
   std::expected<VkPipeline, std::string> CreatePipeline(VkPipelineLayout layout) const;
   // While the device lives and the GPU is done with them
   void DestroyCommandPool(const DeviceDispatch* dispatch, Frame& frame) const;
   bool Wait(Frame& frame, uint64_t timeout_ns) const;
   // The frame's command buffer for the queue, once its last submit is done
   bool Begin(const DeviceDispatch& dispatch, VkQueue queue, Frame& frame);
   // Ends it too. Returns as Compose does.
   VkSemaphore Submit(const DeviceDispatch& dispatch, VkQueue queue, Frame& frame, std::span<const VkSemaphore> wait_semaphores);
   // In the frame's command buffer. False when it can't be drawn, nothing is recorded then.
   bool Draw(const DeviceDispatch& dispatch, VkQueue queue, VkCommandBuffer command_buffer, VkRenderPass target_pass, Output& output, const Pass& pass) const;
#if DEVELOPMENT
   // After a pass that was drawn, with the images in their layouts now: the dev tools list, read and show it by its shader's name
   void RecordTrace(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const Output& output, const Resources::Database::Vulkan::Image& source,
      const Resources::Database::Vulkan::Image& target) const;
#endif

   VkDevice device = VK_NULL_HANDLE;
   Hooks::Vulkan::DeviceFunctions functions;
   VkExtent2D extent = {};
   VkFormat source_format = VK_FORMAT_UNDEFINED;
   VkFormat target_format = VK_FORMAT_UNDEFINED;
   VkImageLayout target_layout = VK_IMAGE_LAYOUT_UNDEFINED;
   VkRenderPass render_pass = VK_NULL_HANDLE;
   VkRenderPass hudless_pass = VK_NULL_HANDLE; // Compatible, leaves its target readable
   VkSampler sampler = VK_NULL_HANDLE;
   VkDescriptorSetLayout empty_layout = VK_NULL_HANDLE;
   VkDescriptorSetLayout views_layout = VK_NULL_HANDLE;
   VkDescriptorPool descriptor_pool = VK_NULL_HANDLE; // The views'
   Constants constants; // With the pipeline
   uint32_t queue_family = UINT32_MAX; // The command pools', from the first present
   std::vector<Frame> frames;
   VkPipeline pipeline = VK_NULL_HANDLE;
   bool waited = false; // For the first shaders
   // What the pipeline was last made (or refused) for
   std::shared_ptr<const Shaders::CompiledShader> vertex_shader;
   std::shared_ptr<const Shaders::CompiledShader> pixel_shader;
};
} // namespace Vulkan
} // namespace Composition
} // namespace Display
} // namespace Luma
