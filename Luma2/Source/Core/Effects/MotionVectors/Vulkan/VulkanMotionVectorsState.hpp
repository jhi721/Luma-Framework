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
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Effects/MotionVectors/Vulkan/VulkanMotionVectors.hpp"
#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Resources/Vulkan/VulkanResourceAllocator.hpp"
#include "Shaders/ShaderCode.hpp"
#include "Shaders/ShaderMotionVectorsSpirv.hpp"
#include "Shaders/ShaderTypes.hpp"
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
inline constexpr VkFormat MASK_FORMAT = VK_FORMAT_R8G8_UNORM;

// ---- Pipelines (VulkanMotionVectorPipelines.cpp) ----

struct Layout
{
   VkPipelineLayout handle = VK_NULL_HANDLE; // Null for `error`
   std::string error;
   uint32_t set = 0; // Luma's, the game's come before
   bool dynamic = false; // Luma's set has dynamic offsets, as the device has room for more beside the game's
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

   struct Address
   {
      uint32_t push_offset = 0;
      VkDeviceSize size = 0; // 0 when it isn't known
   };

   std::vector<Buffer> buffers;
   std::vector<Address> addresses; // Of buffers, in the push constants
   std::vector<Shaders::Patching::SpirvMotionVectors::PushedFloats> pushed_floats;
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
   std::vector<VkDynamicState> dynamic; // Of the game's
   Owned owned;
};

// Which second draw a pipeline is for
struct VersionKey
{
   VkFormat depth = VK_FORMAT_UNDEFINED;
   PixelPatch patch = PixelPatch::MotionVectors; // Or Blended, or one of the masks
   bool previous_vertices = false;
   // EQUAL to the depth that the draw left. If it left none, the game's own test, with the game's pixel shader for what that discards. None for a mask
   // of a draw without a depth test.
   std::optional<VkCompareOp> compare = VK_COMPARE_OP_EQUAL;
   std::shared_ptr<const Shaders::CompiledShader> pixel; // Luma's version of the pixel shader to patch, null for the game's

   bool operator==(const VersionKey&) const = default;
};

struct Pipeline
{
   struct Version
   {
      VersionKey key;
      std::shared_ptr<const Velocity> velocity; // Null while a job makes it
   };

   std::shared_ptr<const PipelineCopy> copy;
   std::shared_ptr<const Layout> layout;
   uint32_t vertex_shader_hash = 0;
   uint32_t pixel_shader_hash = 0;
   std::string refusal; // Why its draws get no motion vectors
   bool writes_depth = false; // Its pixel shader does
   bool reads_draw_index = false; // Its vertex shader reads the number of the draw in a multi draw
   std::vector<VkVertexInputBindingDescription> bindings;
   std::vector<VkDeviceSize> extents; // Of a vertex or an instance in each, at most: attributes may reach past the stride
   uint32_t previous_binding = 0; // What is added to a binding for the previous vertices', 0 when it can't have them
   std::vector<VkDynamicState> dynamic; // Of the game's, those that shape its triangles: the second draw has them too
   bool dynamic_strides = false;
   std::mutex mutex;
   std::vector<Version> versions;
   std::array<Version, 2> last; // Of the last draw and the last mask prepared with it, under State::mutex. Only made ones.
   std::map<std::string_view, std::string> missing; // What Prepare told of its draws, by what isn't kept for the next frame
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
   uint32_t buffers = 0; // Of `copies`: one per Reads::buffers, then one per Reads::addresses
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
   uint32_t dynamic_uniform_buffers = 0;
   uint32_t dynamic_storage_buffers = 0;
   uint32_t vertex_bindings = 0;
   uint32_t vertex_attributes = 0;
   uint32_t varyings = 0; // Locations between a vertex and a pixel shader
};

struct Pass; // Of VulkanMotionVectors.cpp

struct State
{
   const Config* config = nullptr;
   VkDevice device = VK_NULL_HANDLE;
   std::shared_ptr<Owner> owner;
   std::shared_ptr<Vk::Objects> objects;
   Limits limits;
   bool has_addresses = false; // The device's shaders can read a buffer by its address
   std::array<VkDescriptorSetLayout, 2> set_layouts = {}; // By Layout::dynamic
   std::array<Owned, 2> owned_set_layouts;

   std::atomic<bool> active = false;
   std::atomic<uint32_t> presents = 0;
   std::atomic<bool> resubmitted = false; // The game submits a command buffer again and again

   // Shared while a job works with the device, which dies under the exclusive lock
   std::shared_mutex lifetime_mutex;
   bool destroyed = false;

   std::mutex shaders_mutex; // Never held with another lock
   std::unordered_map<uint32_t, Shaders::StoredCode> shaders; // The game's code by hash: vertex and pixel shaders
   std::unordered_set<uint32_t> depth_writers; // Pixel shaders
   std::unordered_set<uint32_t> draw_index_readers; // Vertex shaders
   std::map<std::pair<uint32_t, bool>, ShaderRecord> records; // By hash, and whether with previous vertices
   std::map<std::pair<uint32_t, PixelPatch>, std::string> pixel_records; // Pixel shaders, with why they were refused (else empty)
   std::map<std::string, uint32_t, std::less<>> refusals; // Passes and pipelines

   std::mutex passes_mutex; // Before the owner's
   std::map<std::tuple<VkFormat, VkFormat, bool>, std::pair<VkRenderPass, Owned>> render_passes; // By color and depth format, and whether they clear the target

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
   bool has_masks = false;
   bool masks_unmatched = false; // Config::mask_unmatched_blended
   bool markers_filled = false; // Config::fill_markers_before_blend ran since the target was cleared
   Resources::Database::Vulkan::Texture texture;
   Resources::Database::Vulkan::Texture device_depth;
   Resources::Database::Vulkan::Texture mask_draws;
#if DEVELOPMENT
   std::vector<TextureRecord> textures; // Their identity only: the images may be gone
#endif
   std::optional<std::array<float, 16>> camera, previous_camera;
   std::optional<std::array<float, 16>> next_camera; // Set before the frame opened
   std::optional<std::array<float, 3>> pre_view_translation, previous_pre_view_translation; // DrawConstants::pre_view_translation
   Matrix44D reprojection;
   FrameObjects<Object, KeyHash> scene_objects;
   Frame current, previous;
   VkDeviceSize history_size = 0; // The most a frame wanted
   std::shared_ptr<Pass> pass; // Empty between two passes: kept for its memory, which would be allocated again for thousands of draws
   uint32_t frame = 0;
   Stats stats, last_stats;
   uint64_t sequence = 0; // Of the passes, as recorded
   uint64_t submitted = 0; // The last one, as submitted
};

extern const Config* module_config;

// Counted for the dev tools, and logged the first time
void Refuse(State& state, std::string_view what, std::string_view reason);
// The same for a draw that gets motion vectors which lack something
void Tell(State& state, std::string_view reason);
// The version for a pass, made by a job when it's first asked for: null until then. One without a handle can't be made. It lasts as long as the pipeline.
const Velocity* FindVelocity(const std::shared_ptr<State>& state, const std::shared_ptr<Pipeline>& pipeline, const VersionKey& key);
// Luma's pass over the scene's depth, or without one (VK_FORMAT_UNDEFINED). Null if the driver refuses it.
VkRenderPass GetRenderPass(State& state, VkFormat color, VkFormat depth, bool clear);
} // namespace Vulkan
} // namespace MotionVectors
} // namespace Effects
} // namespace Luma
