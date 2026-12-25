#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Effects/MotionVectors/Vulkan/VulkanMotionVectors.hpp"
#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Resources/Vulkan/VulkanResourceAllocator.hpp"
#include "Shaders/Vulkan/VulkanPipelineCopy.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"

// Of the module's own sources
namespace Luma {
namespace Effects {
namespace MotionVectors {
namespace Vulkan {
namespace Vk = Tracking::Vulkan;
using Resources::Vulkan::Owned;
using Resources::Vulkan::Owner;
using Shaders::Variants::Vulkan::PipelineCopy;

inline constexpr VkFormat MOTION_VECTOR_FORMAT = VK_FORMAT_R16G16_SFLOAT;

// ---- Pipelines (VulkanMotionVectorPipelines.cpp) ----

struct Layout
{
   VkPipelineLayout handle = VK_NULL_HANDLE; // Null for `error`
   std::string error;
   uint32_t set = 0; // Luma's, the game's come before
   std::vector<std::shared_ptr<const Vk::SetLayout>> sets; // The game's
   std::vector<VkPushConstantRange> pushes; // Its ranges without overlaps: what one push can set
   Owned owned;
};

// What a patched vertex shader reads that changes from a frame to the next
struct Reads
{
   struct Buffer
   {
      uint32_t set = 0, binding = 0;
      bool storage = false;
      uint32_t previous_binding = 0; // Of Luma's set
      VkDeviceSize size = 0; // Of a uniform block, 0 when it isn't known
   };

   std::vector<Buffer> buffers;
   std::vector<uint32_t> sets; // With anything it reads
   bool push_constants = false;
   bool vertex_index = false;
   bool instance_index = false;
};

// A game's pipeline as the second draw needs it
struct Velocity
{
   VkPipeline handle = VK_NULL_HANDLE; // Null when it can't be made
   Reads reads;
   Owned owned;
};

struct Pipeline
{
   struct Version
   {
      VkFormat depth = VK_FORMAT_UNDEFINED;
      bool previous_vertices = false;
      std::shared_ptr<const Velocity> velocity; // Null while a job makes it
   };

   std::shared_ptr<const PipelineCopy> copy;
   std::shared_ptr<const Layout> layout;
   uint32_t vertex_shader_hash = 0;
   uint32_t pixel_shader_hash = 0;
   std::string refusal; // Why its draws get no motion vectors
   std::vector<VkVertexInputBindingDescription> bindings;
   std::vector<VkDeviceSize> extents; // Of a vertex or an instance in each, at most: attributes may reach past the stride
   uint32_t previous_binding = 0; // What is added to a binding for the previous vertices', 0 when it can't have them
   std::vector<VkDynamicState> dynamic; // Of the game's, those that shape its triangles: the second draw has them too
   bool dynamic_strides = false;
   std::mutex mutex;
   std::vector<Version> versions;
};

// ---- Frames ----

// In a Frame's buffer. No size: it wasn't copied.
struct CopiedRange
{
   VkDeviceSize offset = 0;
   VkDeviceSize size = 0;
};

// A draw as the next frame finds it. The indices are into its Frame.
struct Object
{
   ObjectTransform transform = {};
   uint32_t buffers = 0; // Of `copies`: one per Reads::buffers
   uint32_t buffer_count = 0;
   uint32_t vertices = 0; // Of `copies`: one per vertex binding, from the draw's first vertex or instance
   uint32_t vertex_count = 0;
   uint32_t pushes = 0;
   uint32_t push_size = 0;
   int32_t first_vertex = 0;
   int32_t first_instance = 0;
};

// What a frame's draws read, for the next one
struct Frame
{
   std::shared_ptr<const Resources::Allocator::Vulkan::DeviceBuffer> buffer;
   VkDeviceSize used = 0;
   VkDeviceSize wanted = 0; // By its copies, those without room too
   std::vector<CopiedRange> copies;
   std::vector<std::byte> pushes;
};

struct ShaderRecord
{
   std::string refusal;
   bool texel_buffers = false;
};

struct Limits
{
   uint32_t sets = 0;
   uint32_t vertex_bindings = 0;
   uint32_t vertex_attributes = 0;
};

struct State
{
   const Config* config = nullptr;
   VkDevice device = VK_NULL_HANDLE;
   std::shared_ptr<Owner> owner;
   std::shared_ptr<Vk::Objects> objects;
   Limits limits;
   VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
   Owned owned_set_layout;

   std::atomic<bool> active = false;
   std::atomic<uint32_t> presents = 0;
   std::atomic<bool> resubmitted = false; // The game submits a command buffer again and again

   // Shared while a job works with the device, which dies under the exclusive lock
   std::shared_mutex lifetime_mutex;
   bool destroyed = false;

   std::mutex shaders_mutex; // Never held with another lock
   std::unordered_map<uint32_t, std::vector<uint32_t>> vertex_shaders; // The game's code by hash
   std::unordered_set<uint32_t> depth_writers; // Pixel shaders
   std::map<std::pair<uint32_t, bool>, ShaderRecord> records; // By hash, and whether with previous vertices
   std::map<std::string, uint32_t, std::less<>> refusals; // Passes and pipelines

   std::mutex passes_mutex; // Before the owner's
   std::map<std::pair<VkFormat, bool>, std::pair<VkRenderPass, Owned>> render_passes; // By depth format, and whether they clear the target

   Hooks::Vulkan::Table<Pipeline> pipelines;

   // The scene, from here on. Held while a pass of it is recorded: before the locks above and the database's.
   std::mutex mutex;
   bool scene_open = false;
   bool drawn = false; // A pass wrote the target
   bool restarted = false; // RestartView ran: the next pass has the view's size
   uint32_t opened_present = 0;
   Math::uint2 size;
   Math::float2 jitter;
   bool has_marker = false;
   Resources::Database::Vulkan::Texture texture;
   std::optional<std::array<float, 16>> camera, previous_camera;
   std::optional<std::array<float, 16>> next_camera; // Set before the frame opened
   Matrix44D reprojection;
   FrameObjects<Object, KeyHash> scene_objects;
   Frame current, previous;
   VkDeviceSize history_size = 0; // The most a frame wanted
   uint32_t frame = 0;
   Stats stats, last_stats;
   uint64_t sequence = 0; // Of the passes, as recorded
   uint64_t submitted = 0; // The last one, as submitted
};

extern const Config* module_config;

// Counted for the dev tools, and logged the first time
void Refuse(State& state, std::string_view what, std::string_view reason);
// The version for a pass, made by a job when it's first asked for: null until then. One without a handle can't be made.
std::shared_ptr<const Velocity> FindVelocity(const std::shared_ptr<State>& state, const std::shared_ptr<Pipeline>& pipeline, VkFormat depth, bool previous_vertices);
// Luma's pass over the scene's depth. Null if the driver refuses it.
VkRenderPass GetRenderPass(State& state, VkFormat depth, bool clear);
} // namespace Vulkan
} // namespace MotionVectors
} // namespace Effects
} // namespace Luma
