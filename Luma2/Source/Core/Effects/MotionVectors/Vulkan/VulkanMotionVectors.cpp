#include "Effects/MotionVectors/Vulkan/VulkanMotionVectors.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <iterator>
#include <ranges>

#include "DeviceData/DeviceData.hpp"
#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsState.hpp"
#include "Log/Log.hpp"
#include "Resources/Vulkan/VulkanCommandArena.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Resources/Vulkan/VulkanScaling.hpp"
#include "Settings/Settings.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShaderMotionVectorsSpirv.hpp"
#include "Shaders/Vulkan/VulkanVariants.hpp"
#include "Tracking/Vulkan/VulkanPasses.hpp"
#include "Utils/Hash.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"
#if DEVELOPMENT
#include "Trace/DebugDraw.hpp"
#include "Trace/ResourceReadback.hpp"
#include "Trace/Vulkan/VulkanCapture.hpp"
#include "Trace/Vulkan/VulkanDebugDraw.hpp"
#include "Trace/Vulkan/VulkanReadback.hpp"
#include "Validation/Vulkan/VulkanValidation.hpp"
#endif

namespace Luma {
namespace Effects {
namespace MotionVectors {
namespace Vulkan {
namespace {
using Hooks::Vulkan::DeviceFunctions;
using Resources::Allocator::Vulkan::DeviceBuffer;
using Shaders::Patching::MotionVectorBindings;
using Shaders::Patching::MotionVectorParameters;

constexpr float MARKER = 65504.f; // MOTION_VECTOR_MARKER
constexpr VkDeviceSize MIN_HISTORY = 4 << 20, MAX_HISTORY = 64 << 20;
constexpr VkDeviceSize MAX_COPY = 4 << 20; // Of one buffer for a draw: a larger one is a scene's, not an object's
constexpr VkDeviceSize ALIGNMENT = 256; // The most a device can ask for
constexpr VkDeviceSize MERGED_GAP = 1024; // Between two copies from a buffer
constexpr uint32_t MAX_PRESENTS = 3; // A frame older than that is no last one: the game stopped drawing its scene meanwhile

constexpr std::string_view TEXTURE_NAME = "mv_motion_vectors";
constexpr uint64_t TEXTURE = Utils::Hash::Name(TEXTURE_NAME);
constexpr std::string_view DEVICE_DEPTH_NAME = "mv_device_depth";
constexpr std::string_view MASK_DRAWS_NAME = "mv_mask_draws", REACTIVE_NAME = "mv_reactive", TRANSPARENCY_NAME = "mv_transparency"; // As D3D11's
constexpr std::string_view PASS_NAME = "Motion vectors", MASK_PASS_NAME = "Reactive masks"; // For the trace, the readbacks and the debug draw

// Items of one of a recording's vectors
struct Range
{
   uint32_t first = 0;
   uint32_t count = 0;
};

struct SetUse
{
   std::shared_ptr<Vk::DescriptorSet> set; // Null for one Luma doesn't know
   VkDescriptorSet handle = VK_NULL_HANDLE;
   Range offsets;
   bool pushed = false;
};

// One of the game's with motion vectors or masks, run again once its pass ended
struct Draw
{
   Vk::Call call;
   bool has_vectors = false;
   bool blended = false; // Its motion vectors are blended by its alpha
   VkCompareOp compare = VK_COMPARE_OP_EQUAL; // VersionKey::compare of its motion vectors
   std::optional<VkCompareOp> mask_compare; // VersionKey::compare of its masks
   PixelPatch mask = PixelPatch::Count; // What it writes when it gets no motion vectors, Count for nothing
   PixelPatch unmatched_mask = PixelPatch::Count; // The same when they have the camera's motion only (Config::mask_unmatched_blended)
   std::shared_ptr<const Shaders::CompiledShader> pixel; // VersionKey::pixel
   uint32_t pipeline = 0; // Of the recording's vectors, as the others
   Range sets;
   Range pushes;
   Range dynamic;
   Range vertex_buffers;
   uint32_t indices = 0;
   uint32_t constants = 0; // With Config::find_constants
   VkViewport viewport = {};
   VkRect2D scissor = {};
};

static_assert(sizeof(Stats) % sizeof(uint32_t) == 0);
using Counts = std::array<uint32_t, sizeof(Stats) / sizeof(uint32_t)>;

void Add(Stats& stats, const Stats& more)
{
   Counts counts = std::bit_cast<Counts>(stats);
   const Counts added = std::bit_cast<Counts>(more);
   for (size_t i = 0; i < counts.size(); i++)
      counts[i] += added[i];
   stats = std::bit_cast<Stats>(counts);
}
} // namespace

const Config* module_config = nullptr;

// Of a command buffer. What the draws refer to is copied when it changed since the last one.
struct Recording
{
   VkCommandBufferUsageFlags usage = 0;
   uint64_t sequence = 0; // Of its last pass with motion vectors, 0 for none
   bool submitted = false;

   std::vector<Vk::VertexBuffer> bound_vertex_buffers;
   Vk::IndexBuffer bound_indices;
   bool vertex_buffers_changed = true, indices_changed = true;

   // The current pass
   ScenePass pass = ScenePass::None;
   bool has_masks = false;
   bool masks_unmatched = false;
   Math::float2 jitter;
   Stats stats;
   std::vector<Draw> draws;
   std::vector<std::shared_ptr<Pipeline>> pipelines;
   std::vector<SetUse> sets;
   std::vector<uint32_t> dynamic_offsets;
   std::vector<std::byte> pushes;
   std::vector<Vk::DynamicState> dynamic;
   std::vector<Vk::VertexBuffer> vertex_buffers;
   std::vector<Vk::IndexBuffer> indices;
   std::vector<DrawConstants> constants;
   const Vk::Pipeline* last_pipeline = nullptr;
   uint32_t last_set_order = UINT32_MAX;
   uint64_t last_dynamic_version = UINT64_MAX;

   void BeginPass()
   {
      pass = ScenePass::None;
      has_masks = masks_unmatched = false;
      jitter = {};
      stats = {};
      draws.clear();
      pipelines.clear();
      sets.clear();
      dynamic_offsets.clear();
      pushes.clear();
      dynamic.clear();
      vertex_buffers.clear();
      indices.clear();
      constants.clear();
      vertex_buffers_changed = indices_changed = true;
      last_pipeline = nullptr;
      last_set_order = UINT32_MAX;
      last_dynamic_version = UINT64_MAX;
   }
};

namespace {
Recording* GetRecording(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   Vk::CommandBuffer* found = dispatch.motion_vectors ? Vk::FindCommandBuffer(dispatch, command_buffer) : nullptr;
   return found ? found->state.motion_vectors.get() : nullptr;
}

// The draws have cameras Luma can read
bool HasCameras(const Config& config)
{
   return config.find_constants || config.frame_camera.kind != ConstantsSource::Kind::None;
}

const char* FindConfigError(const Config& config)
{
   if (!config.accept_scene)
      return "accept_scene is required";
   for (const ConstantsSource& source : {config.frame_camera, config.tie_break})
   {
      if (source.kind != ConstantsSource::Kind::None && source.offset % 4 != 0)
         return "a matrix isn't at a multiple of 4 bytes";
      if (source.kind == ConstantsSource::Kind::PushConstants && source.instance_stride != 0)
         return "push constants have no element per instance";
   }
   if (config.find_constants && (config.frame_camera.kind != ConstantsSource::Kind::None || config.tie_break.kind != ConstantsSource::Kind::None || config.find_transform))
      return "find_constants is in place of the other sources";
   if ((config.frame_camera_only || config.drawn_with_frame_camera) && !HasCameras(config))
      return "frame_camera_only and drawn_with_frame_camera need the draws' cameras";
   if (config.masks_only && !config.reactive_mask_used)
      return "masks_only needs reactive_mask_used";
   if (config.masks_only && (config.get_jitter || config.can_fill || config.fill_markers_before_blend || config.mask_unmatched_blended || HasCameras(config)))
      return "masks_only has no jitter, cameras or fill";
   return nullptr;
}

// ---- What a draw reads ----

struct Bytes
{
   std::shared_ptr<const Vk::Buffer> buffer; // Null when there is none
   VkDeviceSize offset = 0;
   VkDeviceSize size = 0;
};

Bytes FindBuffer(const State& state, const Recording& recording, const Draw& draw, uint32_t set, uint32_t binding)
{
   const SetUse* use = set < draw.sets.count ? &recording.sets[draw.sets.first + set] : nullptr;
   if (!use || !use->set)
      return {};
   std::optional<Vk::Descriptor> descriptor =
      Vk::FindDescriptor(*state.objects, *use->set, std::span(recording.dynamic_offsets).subspan(use->offsets.first, use->offsets.count), binding, 0);
   if (!descriptor)
      return {};
   Bytes found = {std::move(descriptor->buffer), descriptor->offset, descriptor->range};
   // A set may still name one the game destroyed
   if (!found.buffer || found.buffer->is_removed.load(std::memory_order_acquire) || found.offset >= found.buffer->size)
      return {};
   found.size = std::min(found.size, found.buffer->size - found.offset);
   return found;
}

template <size_t Count>
std::optional<std::array<float, Count>> ReadFloats(const State& state, const Recording& recording, const Draw& draw, const ConstantsSource& source)
{
   std::array<float, Count> values;
   if (source.kind == ConstantsSource::Kind::PushConstants)
   {
      if (draw.pushes.count < source.offset + sizeof(values))
         return std::nullopt;
      std::memcpy(values.data(), recording.pushes.data() + draw.pushes.first + source.offset, sizeof(values));
      return values;
   }
   // An indirect draw's first instance is the GPU's
   if (source.kind == ConstantsSource::Kind::None || (draw.call.indirect && source.instance_stride != 0))
      return std::nullopt;
   const Bytes bytes = FindBuffer(state, recording, draw, source.set, source.binding);
   const VkDeviceSize offset = source.offset + VkDeviceSize(source.instance_stride) * draw.call.first_instance;
   if (!bytes.buffer || offset + sizeof(values) > bytes.size)
      return std::nullopt;
   if (!Vk::CopyMapped(*bytes.buffer, bytes.offset + offset, std::as_writable_bytes(std::span(values))))
      return std::nullopt;
   return values;
}

// The buffer whose address is among the draw's push constants, and that address, which is 0 when the shader doesn't read it in this draw. Nothing when
// the game didn't push it.
std::optional<std::pair<Bytes, VkDeviceAddress>> FindAddress(const State& state, const Recording& recording, const Draw& draw, const Reads::Address& read)
{
   VkDeviceAddress address = 0;
   if (draw.pushes.count < read.push_offset + sizeof(address))
      return std::nullopt;
   std::memcpy(&address, recording.pushes.data() + draw.pushes.first + read.push_offset, sizeof(address));
   Vk::Descriptor found = state.objects->descriptors.FindBuffer(address);
   const VkDeviceSize size = read.size != 0 ? std::min(read.size, found.range) : found.range;
   return std::pair(Bytes{std::move(found.buffer), found.offset, size}, address);
}

DrawInfo GetInfo(VkCommandBuffer command_buffer, const Recording& recording, const Draw& draw)
{
   const Pipeline& pipeline = *recording.pipelines[draw.pipeline];
   return {.command_buffer = command_buffer,
      .vertex_shader_hash = pipeline.vertex_shader_hash,
      .pixel_shader_hash = pipeline.pixel_shader_hash,
      .vertex_or_index_count = draw.call.count,
      .instance_count = draw.call.instances,
      .first_instance = draw.call.first_instance,
      .push_constants = std::span(recording.pushes).subspan(draw.pushes.first, draw.pushes.count)};
}

std::optional<ObjectTransform> FindTransform(const State& state, VkCommandBuffer command_buffer, const Recording& recording, const Draw& draw)
{
   const Config& config = *state.config;
   if (config.find_constants)
   {
      std::optional<ObjectTransform> transform = recording.constants[draw.constants].transform;
      // The object's place in the world, not from the camera
      for (size_t i = 0; transform && state.pre_view_translation && i < 3; i++)
         (*transform)[i * 4 + 3] -= (*state.pre_view_translation)[i];
      return transform;
   }
   if (config.find_transform)
   {
      ObjectTransform transform = {};
      if (config.find_transform(GetInfo(command_buffer, recording, draw), &transform))
         return transform;
   }
   if (!config.tie_break_row_vectors)
      return ReadFloats<12>(state, recording, draw, config.tie_break);
   const std::optional<std::array<float, 16>> matrix = ReadFloats<16>(state, recording, draw, config.tie_break);
   return matrix ? std::optional(ReadRowVectorTransform(reinterpret_cast<const uint8_t*>(matrix->data()))) : std::nullopt;
}

// The CPU, a shader or the game's commands can write to the range from a frame to the next
bool CanChange(const Vk::Buffer& buffer, VkDeviceSize offset, VkDeviceSize size)
{
   return Vk::IsWrittenLately(buffer, offset, size) || (buffer.usage & (VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT)) != 0 || Vk::IsMapped(buffer);
}

// ---- The frame ----

Matrix44D ReadCamera(const State& state, const std::array<float, 16>& camera)
{
   Matrix44D matrix;
   std::ranges::copy(camera, matrix.m.begin());
   return state.config->camera_row_vectors ? matrix.GetTransposed() : matrix;
}

bool HasCameraMoved(const State& state)
{
   return state.camera && state.previous_camera &&
      (state.camera != state.previous_camera ||
         (state.pre_view_translation && state.previous_pre_view_translation && state.pre_view_translation != state.previous_pre_view_translation));
}

void UpdateReprojection(State& state)
{
   state.reprojection = {};
   if (!state.camera || !state.previous_camera)
      return;
   // The positions that this frame's camera takes have this frame's translation, last frame's camera wants its own
   Matrix44D translation;
   for (size_t i = 0; state.pre_view_translation && state.previous_pre_view_translation && i < 3; i++)
      translation.m[i * 4 + 3] = double((*state.previous_pre_view_translation)[i]) - double((*state.pre_view_translation)[i]);
   const Matrix44D reprojection = ReadCamera(state, *state.previous_camera) * translation * ReadCamera(state, *state.camera).GetInverted();
   if (std::ranges::all_of(reprojection.m, [](double value) { return std::isfinite(value); }))
      state.reprojection = reprojection;
}

void OpenView(State& state, Math::uint2 size)
{
   state.restarted = false;
   state.size = size;
   const DeviceData* device_data = Devices::Find(state.device);
   state.jitter = state.config->get_jitter && device_data ? state.config->get_jitter(*device_data, size) : Math::float2();
   state.has_marker = state.config->can_fill && device_data && state.config->can_fill(*device_data);
   if (!state.has_marker)
      state.device_depth = {};
   state.has_masks = state.config->reactive_mask_used && device_data && state.config->reactive_mask_used(*device_data);
   if (!state.has_masks)
      state.mask_draws = {};
   state.masks_unmatched = state.has_masks && state.config->mask_unmatched_blended && state.config->mask_unmatched_blended(*device_data);
}

void OpenFrame(State& state, Math::uint2 size)
{
   const uint32_t present = state.presents;
   // Of another size too: the first view may not be the frame's last one (RestartView), and the vectors are in UV
   const bool has_previous = state.drawn && present - state.opened_present <= MAX_PRESENTS;
   state.scene_objects.EndFrame(has_previous);
   std::swap(state.current, state.previous);
   if (!has_previous)
      state.previous = {.buffer = std::move(state.previous.buffer)};
   // The one before the last: the frames that read it are ahead of this one's copies on the queue
   state.history_size = std::max({state.history_size, state.current.wanted, state.previous.wanted});
   if (state.current.buffer && state.current.buffer->size < std::min(state.history_size, MAX_HISTORY))
      state.current.buffer.reset();
   state.current.used = 0;
   state.current.wanted = 0;
   state.current.copies.clear();
   state.current.pushes.clear();
   state.previous_camera = has_previous ? std::exchange(state.camera, std::nullopt) : std::nullopt;
   state.camera = std::exchange(state.next_camera, std::nullopt);
   state.previous_pre_view_translation = has_previous ? state.pre_view_translation : std::nullopt;
   state.pre_view_translation.reset();
   UpdateReprojection(state);
   state.last_stats = std::exchange(state.stats, {});
   state.scene_open = true;
   state.drawn = false;
   state.opened_present = present;
   state.frame++;
   OpenView(state, size);
}

// ---- Copies for the next frame ----

struct Copy
{
   VkBuffer buffer = VK_NULL_HANDLE;
   VkDeviceSize offset = 0;
   VkDeviceSize size = 0;
   uint32_t target = 0; // Of Frame::copies
};

// Gives the copies their places in the frame's buffer, those next to each other or over each other as one. `regions` is empty when there is nothing to copy.
void PlaceCopies(State& state, std::vector<Copy>& copies, std::vector<std::pair<VkBuffer, VkBufferCopy>>& regions, Stats& stats)
{
   if (copies.empty())
      return;
   Frame& frame = state.current;
   if (!frame.buffer)
   {
      const VkDeviceSize size = std::clamp(std::bit_ceil(uint64_t(state.history_size)), uint64_t(MIN_HISTORY), uint64_t(MAX_HISTORY));
      std::expected<DeviceBuffer, VkResult> made = Resources::Allocator::Vulkan::CreateDeviceBuffer(state.owner, size,
         VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
            (state.has_addresses ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0u));
      if (made)
         frame.buffer = std::make_shared<const DeviceBuffer>(std::move(*made));
      else
         Refuse(state, "frame", std::format("the buffer for last frame's data couldn't be created ({})", int32_t(made.error())));
   }
   std::ranges::sort(copies, {}, [](const Copy& copy) { return std::pair(Vk::ToId(copy.buffer), copy.offset); });
   for (size_t begin = 0, end = 0; begin < copies.size(); begin = end)
   {
      const VkDeviceSize first = copies[begin].offset;
      VkDeviceSize last = first;
      for (end = begin; end < copies.size() && copies[end].buffer == copies[begin].buffer && (end == begin || copies[end].offset <= last + MERGED_GAP); end++)
         last = std::max(last, copies[end].offset + copies[end].size);
      // At the same place of an alignment as in the game's buffer, so that every part of it has the one it was bound with
      const VkDeviceSize place = (frame.used + ALIGNMENT - 1) / ALIGNMENT * ALIGNMENT + first % ALIGNMENT;
      const VkDeviceSize size = last - first;
      frame.wanted += ALIGNMENT * 2 + size;
      if (!frame.buffer || place + size > frame.buffer->size)
      {
         stats.uncopied += uint32_t(end - begin);
         continue;
      }
      for (const Copy& copy : std::span(copies).subspan(begin, end - begin))
         frame.copies[copy.target] = {place + (copy.offset - first), copy.size};
      frame.used = place + size;
      stats.vertex_copies++;
      stats.vertex_stream_bytes += uint32_t(size);
      regions.push_back({copies[begin].buffer, {first, place, size}});
   }
}

// ---- The second draws ----

// The depth of the pass that ended
struct PassDepth
{
   const Vk::ImageView* view = nullptr; // Null without one (Config::masks_only)
   VkFormat format = VK_FORMAT_UNDEFINED;
   std::vector<VkImageMemoryBarrier> to_attachment, back;
};

// The error says why the motion vectors can't be drawn over it
std::expected<PassDepth, std::string> FindDepth(const Vk::CommandBuffer& command_buffer, bool masks_only)
{
   const Vk::CommandBuffer::State& state = command_buffer.state;
   const Vk::ImageView* view = state.targets.depth.view.get();
   if (masks_only && !view)
      return PassDepth();
   if (!view || !view->image || view->handle == VK_NULL_HANDLE)
      return std::unexpected("its depth isn't known");
   if (view->image->samples != VK_SAMPLE_COUNT_1_BIT)
      return std::unexpected("its depth is multisampled");
   if (view->image->usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT)
      return std::unexpected("its depth is gone after it");
   if (view->range.layerCount != 1 || view->image->type != VK_IMAGE_TYPE_2D)
      return std::unexpected("it draws to several layers");
   VkImageLayout layout = state.targets.depth.layout, stencil_layout = state.targets.stencil.view ? state.targets.stencil.layout : VK_IMAGE_LAYOUT_UNDEFINED;
   if (state.render_pass)
   {
      const Vk::RenderPass& render_pass = *state.render_pass;
      if (render_pass.subpasses.size() != 1)
         return std::unexpected("it has several subpasses");
      const std::optional<VkAttachmentReference>& reference = render_pass.subpasses.front().depth;
      if (!reference || reference->attachment >= render_pass.attachments.size())
         return std::unexpected("its depth isn't known");
      layout = stencil_layout = render_pass.attachments[reference->attachment].finalLayout;
   }
   constexpr VkImageLayout ATTACHMENT = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
   PassDepth depth = {.view = view, .format = view->format};
   VkImageSubresourceRange range = view->range;
   const auto move = [&](VkImageAspectFlags aspects, VkImageLayout from) {
      if (from == ATTACHMENT)
         return;
      range.aspectMask = aspects;
      depth.to_attachment.push_back(Vk::GetMoveBarrier(view->image->handle, range, from, ATTACHMENT));
      depth.back.push_back(Vk::GetMoveBarrier(view->image->handle, range, ATTACHMENT, from));
   };
   const VkImageAspectFlags aspects = Utils::Format::Vulkan::GetAspects(view->image->format), moved = Vk::GetMovedAspects(view->image->format, layout, VK_IMAGE_ASPECT_DEPTH_BIT);
   move(moved, layout);
   if (const VkImageAspectFlags rest = aspects & ~moved)
   {
      if (stencil_layout == VK_IMAGE_LAYOUT_UNDEFINED || state.render_pass)
         return std::unexpected("the layout of its stencil isn't known");
      move(rest, stencil_layout);
   }
   return depth;
}

struct SecondDraw
{
   const Draw* draw = nullptr;
   const Velocity* velocity = nullptr;
   MotionVectorParameters parameters;
   Range buffers; // Of the descriptors, one per Reads::buffers
   Range addresses; // Of the pass's, one per Reads::addresses
   std::span<const std::byte> previous_pushes;
   bool previous_vertices = false; // Has the version for them
   bool from_zero = false; // Its first vertex and instance go into the offsets of its vertex buffers
   Range vertices; // Of the previous vertex buffers, one per Pipeline::bindings
   VkDescriptorSet set = VK_NULL_HANDLE;
   std::array<uint32_t, MotionVectorBindings::DYNAMIC_COUNT> set_offsets = {}; // With Layout::dynamic
};

// A buffer as a descriptor set has it
struct SetBuffer
{
   uint32_t binding = 0;
   VkBuffer buffer = VK_NULL_HANDLE;
   VkDeviceSize offset = 0; // Without the bind's
   VkDeviceSize range = 0;

   bool operator==(const SetBuffer&) const = default;
};

// Only with Layout::dynamic
struct MadeSet
{
   VkDescriptorSet set = VK_NULL_HANDLE;
   Range buffers; // Of Pass::set_buffers
};

struct VertexBinding
{
   VkBuffer buffer = VK_NULL_HANDLE;
   VkDeviceSize offset = 0;
};

} // namespace

// What a pass's motion vectors are drawn with
struct Pass
{
   std::vector<SecondDraw> draws;
   std::vector<SecondDraw> masks;
   std::vector<VkDescriptorBufferInfo> buffers;
   std::vector<VkDeviceAddress> addresses;
   std::vector<VertexBinding> vertices;
   std::vector<Copy> copies;
   std::vector<std::pair<VkBuffer, VkBufferCopy>> regions;
   // AddSets's
   std::vector<SetBuffer> set_buffers;
   std::vector<MadeSet> sets;
   std::vector<std::byte> constants;
   // Of the draw that is prepared
   std::vector<Bytes> game_buffers;
   std::vector<VkDeviceAddress> game_addresses;
   std::vector<Bytes> game_vertices;
   std::vector<Vk::VertexBuffer> slots; // BindDraw's
   // The game's vertex and index buffers: a few, bound again and again
   std::array<std::pair<VkBuffer, std::shared_ptr<const Vk::Buffer>>, 64> found_buffers;

   // Null for one Luma doesn't know. Until the next one is looked for.
   const std::shared_ptr<const Vk::Buffer>& Find(const State& state, VkBuffer buffer)
   {
      auto& [handle, found] = found_buffers[Hooks::Vulkan::Table<Vk::Buffer>::Mix(Vk::ToId(buffer)) % found_buffers.size()];
      if (handle != buffer)
      {
         found = state.objects->buffers.Find(buffer);
         handle = buffer;
      }
      return found;
   }

   void Clear()
   {
      const auto clear = [](auto&... all) { (all.clear(), ...); };
      found_buffers = {};
      clear(draws, masks, buffers, addresses, vertices, copies, regions, set_buffers, sets, constants, game_buffers, game_addresses, game_vertices, slots);
   }
};

namespace {
// The draw has the sets its second one binds, with the layouts of the pipeline's
bool HasSets(const Recording& recording, const Draw& draw, const Pipeline& pipeline, const Reads& reads)
{
   return std::ranges::all_of(reads.sets, [&](uint32_t set) {
      const SetUse* use = set < draw.sets.count ? &recording.sets[draw.sets.first + set] : nullptr;
      const Vk::SetLayout* wanted = set < pipeline.layout->sets.size() ? pipeline.layout->sets[set].get() : nullptr;
      return use && use->set && wanted && (use->set->layout.get() == wanted || use->set->layout->bindings == wanted->bindings);
   });
}

// Whether the draw reads a target of its own pass, whose layout is another one once the pass ended
bool ReadsTarget(const State& state, const Vk::CommandBuffer& command_buffer, const Recording& recording, const Draw& draw, std::span<const uint32_t> sets)
{
   const Vk::CommandBuffer::State& pass = command_buffer.state;
   const auto is_target = [&](const Vk::Image* image) {
      const auto is_of = [&](const Vk::Attachment& attachment) { return attachment.view && attachment.view->image.get() == image; };
      return is_of(pass.targets.depth) || is_of(pass.targets.stencil) || std::ranges::any_of(pass.targets.colors, is_of);
   };
   return std::ranges::any_of(sets, [&](uint32_t set) {
      Vk::DescriptorSet& bound = *recording.sets[draw.sets.first + set].set;
      std::scoped_lock lock(bound.mutex);
      return std::ranges::any_of(bound.GetBindings(*state.objects), [&](const auto& binding) {
         return std::ranges::any_of(binding.second, [&](const Vk::Descriptor& descriptor) { return descriptor.image && descriptor.image->image && is_target(descriptor.image->image.get()); });
      });
   });
}

// The draw with its masks. None while its pipeline is made, or when it can't be drawn again after its pass.
std::optional<SecondDraw> PrepareMask(State& state, const std::shared_ptr<State>& shared, const Vk::CommandBuffer& command_buffer, const Recording& recording, const Draw& draw, PixelPatch patch, VkFormat depth, Pass& pass, Stats& stats)
{
   const std::shared_ptr<Pipeline>& pipeline = recording.pipelines[draw.pipeline];
   const std::span vertex_buffers = std::span(recording.vertex_buffers).subspan(draw.vertex_buffers.first, draw.vertex_buffers.count);
   const bool has_vertices = std::ranges::all_of(pipeline->bindings, [&](const VkVertexInputBindingDescription& binding) {
      return binding.binding < vertex_buffers.size() && pass.Find(state, vertex_buffers[binding.binding].buffer);
   });
   const Velocity* const mask = has_vertices ? FindVelocity(shared, pipeline, {.depth = depth, .patch = patch, .compare = draw.mask_compare, .pixel = draw.pixel}) : nullptr;
   stats.rejected[size_t(Reject::Create)] += has_vertices && !mask;
   if (!mask || mask->handle == VK_NULL_HANDLE || !HasSets(recording, draw, *pipeline, mask->reads))
      return std::nullopt;
   if (ReadsTarget(state, command_buffer, recording, draw, mask->reads.sets))
   {
      Refuse(state, "reactive mask", "its draw reads a target of its own pass");
      return std::nullopt;
   }
   stats.reactive_draws++;
   return SecondDraw{.draw = &draw, .velocity = mask};
}

uint64_t Mix(uint64_t key, uint64_t value)
{
   return (key ^ value ^ (key >> 29)) * 0x9E3779B97F4A7C15ull;
}

VkDeviceSize GetStride(const Pipeline& pipeline, const VkVertexInputBindingDescription& binding, const Vk::VertexBuffer& bound)
{
   return pipeline.dynamic_strides && bound.stride ? *bound.stride : binding.stride;
}

// The first vertex of a draw, or its first instance
int64_t GetFirst(const Vk::Call& call, bool instances)
{
   if (instances)
      return call.first_instance;
   return call.indexed ? int64_t(call.base_vertex) : int64_t(call.first);
}

// The bytes of a vertex binding that the draw reads, from its first vertex or instance
Bytes FindVertices(const State& state, Pass& pass, const Draw& draw, const Vk::VertexBuffer& bound, bool instances, VkDeviceSize stride, VkDeviceSize extent)
{
   const std::shared_ptr<const Vk::Buffer>& buffer = pass.Find(state, bound.buffer);
   const int64_t first = GetFirst(draw.call, instances);
   if (!buffer || first < 0)
      return {};
   const VkDeviceSize offset = bound.offset + VkDeviceSize(first) * stride;
   VkDeviceSize end = buffer->size;
   if (bound.size && *bound.size != VK_WHOLE_SIZE)
      end = std::min(end, bound.offset + *bound.size);
   if (offset >= end)
      return {};
   VkDeviceSize size = end - offset;
   // The highest index isn't known: up to the end of the binding
   if (instances || !draw.call.indexed)
      size = std::min(size, VkDeviceSize((instances ? draw.call.instances : draw.call.count) - 1) * stride + extent);
   return {buffer, offset, size};
}

// Finds the draw's object in the last frame and keeps what the next one needs of it. None for a draw without motion vectors.
std::optional<SecondDraw> Prepare(State& state, const std::shared_ptr<State>& shared, const Vk::CommandBuffer& command_buffer, const Recording& recording, const Draw& draw, VkFormat depth, Pass& pass, Stats& stats)
{
   const Config& config = *state.config;
   const std::shared_ptr<Pipeline>& pipeline = recording.pipelines[draw.pipeline];
   const std::span vertex_buffers = std::span(recording.vertex_buffers).subspan(draw.vertex_buffers.first, draw.vertex_buffers.count);
   const auto reject = [&](Reject reason) {
      stats.rejected[size_t(reason)]++;
      return std::nullopt;
   };

   // Vertices that change from a frame to the next
   bool stable = !config.streamed_vertices, changing = false;
   for (const VkVertexInputBindingDescription& binding : pipeline->bindings)
   {
      const Vk::Buffer* const buffer = binding.binding < vertex_buffers.size() ? pass.Find(state, vertex_buffers[binding.binding].buffer).get() : nullptr;
      if (!buffer)
         return reject(Reject::Shaders); // The game bound none: the second draw would read nothing
      stable = stable && (draw.blended || !Vk::IsMapped(*buffer)); // As in D3D11: particles are rewritten each frame, and have no last one
      changing = changing || (config.previous_vertices && CanChange(*buffer, vertex_buffers[binding.binding].offset, VK_WHOLE_SIZE));
   }
   stats.cpu_vertex_draws += changing;
   const bool previous_vertices = changing && !draw.call.indirect && pipeline->previous_binding != 0 && (!draw.blended || config.streamed_vertices);
   const Velocity* const velocity = FindVelocity(shared, pipeline,
      {.depth = depth, .patch = draw.blended ? PixelPatch::Blended : PixelPatch::MotionVectors, .previous_vertices = previous_vertices, .compare = draw.compare, .pixel = draw.pixel});
   if (!velocity)
      return reject(Reject::Create);
   if (velocity->handle == VK_NULL_HANDLE)
      return reject(Reject::Shaders);
   const Reads& reads = velocity->reads;
   if (!HasSets(recording, draw, *pipeline, reads))
      return reject(Reject::Shaders);
   if ((draw.blended || draw.compare != VK_COMPARE_OP_EQUAL || pipeline->writes_depth) && ReadsTarget(state, command_buffer, recording, draw, reads.sets))
   {
      Refuse(state, "draw", "it reads a target of its own pass");
      return reject(Reject::Shaders);
   }
   const uint32_t first_descriptor = uint32_t(pass.buffers.size()), first_address = uint32_t(pass.addresses.size());
   std::vector<Bytes>& game_buffers = pass.game_buffers;
   game_buffers.clear();
   for (const Reads::Buffer& read : reads.buffers)
   {
      Bytes bytes = FindBuffer(state, recording, draw, read.set, read.binding);
      if (!bytes.buffer)
         return reject(Reject::Shaders);
      if (read.size != 0)
         bytes.size = std::min(bytes.size, read.size);
      game_buffers.push_back(std::move(bytes));
   }
   // A buffer Luma doesn't know stays this frame's in both runs
   std::vector<VkDeviceAddress>& game_addresses = pass.game_addresses;
   game_addresses.clear();
   for (const Reads::Address& read : reads.addresses)
   {
      std::optional<std::pair<Bytes, VkDeviceAddress>> found = FindAddress(state, recording, draw, read);
      if (!found)
         return reject(Reject::Shaders);
      game_buffers.push_back(std::move(found->first));
      game_addresses.push_back(found->second);
   }

   // Its camera
   const std::optional<std::array<float, 16>> camera = (config.find_constants ? recording.constants[draw.constants].camera : ReadFloats<16>(state, recording, draw, config.frame_camera));
   if (camera && !state.camera && (!config.accept_frame_camera || config.accept_frame_camera(*camera)))
   {
      state.camera = camera;
      UpdateReprojection(state);
   }

   // Its key
   uint64_t key = Mix(pipeline->vertex_shader_hash, pipeline->pixel_shader_hash);
   key = Mix(key, uint64_t(draw.call.count) << 32 | draw.call.instances);
   key = Mix(key, uint64_t(draw.call.indexed) << 1 | uint64_t(draw.call.indirect));
   if (stable)
   {
      for (const VkVertexInputBindingDescription& binding : pipeline->bindings)
         key = Mix(Mix(key, Vk::ToId(vertex_buffers[binding.binding].buffer)), vertex_buffers[binding.binding].offset);
      // The game may stream its indices alone, to another place each frame
      const Vk::Buffer* const indices = draw.call.indexed ? pass.Find(state, recording.indices[draw.indices].buffer).get() : nullptr;
      const bool streams_indices = indices && Vk::IsMapped(*indices);
      if (draw.call.indexed && !streams_indices)
         key = Mix(Mix(key, Vk::ToId(recording.indices[draw.indices].buffer)), recording.indices[draw.indices].offset);
      key = Mix(key, draw.call.indirect ? uint64_t(draw.call.offset) : uint64_t(streams_indices ? 0 : draw.call.first) << 32 | uint32_t(draw.call.base_vertex));
   }

   // Its last frame
   const std::optional<ObjectTransform> transform = FindTransform(state, command_buffer.handle, recording, draw);
   stats.untransformed += !transform;
   Object object = {.transform = transform.value_or(ObjectTransform()),
      .buffer_count = uint32_t(game_buffers.size()),
      .vertex_count = previous_vertices ? uint32_t(pipeline->bindings.size()) : 0,
      .first_vertex = draw.call.indexed ? draw.call.base_vertex : int32_t(draw.call.first),
      .first_instance = int32_t(draw.call.first_instance)};
   const Object* match = state.scene_objects.FindNearest(key, object.transform, [&](const Object& candidate) { return candidate.buffer_count == object.buffer_count; });
   const auto has_pushed_motion = [&] {
      // The camera may be in what isn't kept: only the reprojection has its motion then
      if (HasCameraMoved(state) && !(camera && config.frame_camera.kind == ConstantsSource::Kind::PushConstants))
         return false;
      const std::span last = std::span(state.previous.pushes).subspan(match->pushes, match->push_size);
      const std::span now = std::span(recording.pushes).subspan(draw.pushes.first, draw.pushes.count);
      return std::ranges::any_of(reads.pushed_floats, [&](const auto& floats) {
         return uint64_t(floats.offset) + floats.size <= std::min(last.size(), now.size()) && std::memcmp(last.data() + floats.offset, now.data() + floats.offset, floats.size) != 0;
      });
   };
   // With nothing of last frame it would stand still, whatever the camera does. Not a reason to take another object for it.
   if (match && !game_buffers.empty() && (!reads.push_constants || (!reads.addresses.empty() && !has_pushed_motion())) &&
      std::ranges::none_of(std::span(state.previous.copies).subspan(match->buffers, match->buffer_count), [](const CopiedRange& copy) { return copy.size != 0; }))
      match = nullptr;
   SecondDraw second = {.draw = &draw, .velocity = velocity, .previous_vertices = previous_vertices};
   MotionVectorParameters& parameters = second.parameters;
   parameters.scale = {0.5f * draw.viewport.width / float(state.size.x), 0.5f * draw.viewport.height / float(state.size.y)};
   bool is_drawn = true;
   if (match)
   {
      parameters.matched = 1;
      stats.matched++;
      stats.inexact_matches += match->transform != object.transform;
      stats.cpu_vertex_matched += changing;
      if (!draw.call.indirect)
      {
         parameters.vertex_delta = match->first_vertex - object.first_vertex;
         parameters.instance_delta = match->first_instance - object.first_instance;
      }
      second.previous_pushes = std::span(state.previous.pushes).subspan(match->pushes, match->push_size);
   }
   else
   {
      state.scene_objects.Previous().contains(key) ? stats.unmatched_candidates++ : stats.unmatched_new_key++;
      // Its camera moved it, as far as Luma knows
      const bool is_frame_camera = !HasCameras(config) ||
         (camera && state.camera && (config.drawn_with_frame_camera ? config.drawn_with_frame_camera(*camera, *state.camera) : camera == state.camera));
      Matrix44D reprojection;
      if (is_frame_camera)
      {
         reprojection = state.reprojection;
         stats.camera_only++;
      }
      else if (config.frame_camera_only)
         is_drawn = false;
      else
         stats.other_camera++;
      std::ranges::transform(reprojection.m, parameters.reprojection.begin(), [](double value) { return float(value); });
   }

   // Without a copy the second run reads this frame's data
   const auto tell_missing = [&](std::string_view what) {
      const std::string* reason = nullptr; // Into `missing`, whose strings never move
      {
         std::scoped_lock lock(pipeline->mutex);
         std::string& kept = pipeline->missing[what];
         if (kept.empty())
            kept = std::format("the draws of the vertex shader 0x{:08X} have {}, which isn't kept for the next frame: what moves in there is missing from their vectors", pipeline->vertex_shader_hash, what);
         reason = &kept;
      }
      Tell(state, *reason);
   };

   // Its buffers: last frame's, and this one's to keep
   object.buffers = uint32_t(state.current.copies.size());
   state.current.copies.resize(state.current.copies.size() + object.buffer_count + object.vertex_count);
   for (uint32_t i = 0; i < object.buffer_count; i++)
   {
      const Bytes& bytes = game_buffers[i];
      const CopiedRange last = match ? state.previous.copies[match->buffers + i] : CopiedRange();
      if (i >= reads.buffers.size())
         pass.addresses.push_back(last.size != 0 && state.previous.buffer->address != 0 ? state.previous.buffer->address + last.offset : game_addresses[i - reads.buffers.size()]);
      // As large as it was then: this frame's may be larger than what was copied
      else if (last.size != 0)
         pass.buffers.push_back({state.previous.buffer->handle, last.offset, last.size});
      else
         pass.buffers.push_back({bytes.buffer->handle, bytes.offset, bytes.size});
      if (bytes.buffer && bytes.buffer->readable && bytes.size <= MAX_COPY)
         pass.copies.push_back({bytes.buffer->handle, bytes.offset, bytes.size, object.buffers + i});
      else
      {
         stats.uncopied++;
         if (bytes.buffer)
            tell_missing(bytes.buffer->readable ? "more than 4 MB of a buffer" : "a buffer that can't be copied");
      }
   }
   second.buffers = {first_descriptor, uint32_t(reads.buffers.size())};
   second.addresses = {first_address, uint32_t(reads.addresses.size())};
   object.pushes = uint32_t(state.current.pushes.size());
   object.push_size = draw.pushes.count;
   const auto pushes = recording.pushes.begin() + draw.pushes.first;
   state.current.pushes.insert(state.current.pushes.end(), pushes, pushes + draw.pushes.count);

   // Its vertices
   if (previous_vertices)
   {
      object.vertices = object.buffers + object.buffer_count;
      const bool has_last = match && match->vertex_count == object.vertex_count;
      second.vertices = {uint32_t(pass.vertices.size()), object.vertex_count};
      std::vector<Bytes>& vertices = pass.game_vertices;
      vertices.clear();
      for (uint32_t i = 0; i < pipeline->bindings.size(); i++)
      {
         const VkVertexInputBindingDescription& binding = pipeline->bindings[i];
         const Vk::VertexBuffer& bound = vertex_buffers[binding.binding];
         vertices.push_back(FindVertices(state, pass, draw, bound, binding.inputRate == VK_VERTEX_INPUT_RATE_INSTANCE, GetStride(*pipeline, binding, bound), pipeline->extents[i]));
      }
      // For all of its bindings or for none
      second.from_zero = !reads.vertex_index && !reads.instance_index && std::ranges::all_of(vertices, [](const Bytes& bytes) { return bytes.buffer != nullptr; });
      bool reads_last = false;
      for (uint32_t i = 0; i < vertices.size(); i++)
      {
         const Bytes& bytes = vertices[i];
         const Vk::VertexBuffer& bound = vertex_buffers[pipeline->bindings[i].binding];
         // The offsets of the game's binding, or from the first vertex or instance
         VertexBinding previous = {bound.buffer, bound.offset};
         const VkDeviceSize start = bytes.buffer ? bytes.offset - bound.offset : 0;
         if (second.from_zero)
            previous.offset += start;
         if (bytes.size != 0 && CanChange(*bytes.buffer, bytes.offset, bytes.size))
         {
            const CopiedRange last = has_last ? state.previous.copies[match->vertices + i] : CopiedRange();
            if (last.size != 0 && (second.from_zero || last.offset >= start))
            {
               previous = {state.previous.buffer->handle, second.from_zero ? last.offset : last.offset - start};
               reads_last = true;
            }
            if (bytes.buffer->readable && bytes.size <= MAX_COPY)
               pass.copies.push_back({bytes.buffer->handle, bytes.offset, bytes.size, object.vertices + i});
            else
            {
               stats.vertex_copies_clipped++;
               tell_missing(bytes.buffer->readable ? "more than 4 MB of vertices" : "vertices that can't be copied");
            }
         }
         pass.vertices.push_back(previous);
      }
      stats.previous_vertices += reads_last;
   }
   state.scene_objects.Push(key, std::move(object), transform.has_value());
   if (!is_drawn)
      return reject(Reject::OtherCamera);
   stats.motion_vector_draws++;
   return second;
}

VkDescriptorType GetDescriptorType(uint32_t binding, bool dynamic)
{
   const bool has_offset = dynamic && binding < MotionVectorBindings::DYNAMIC_COUNT;
   if (binding == MotionVectorBindings::PUSH_CONSTANTS || binding >= MotionVectorBindings::STORAGE_BUFFERS)
      return has_offset ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
   return has_offset ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
}

static_assert(Resources::Vulkan::CommandArena::MAX_SET_DYNAMIC_UNIFORM_BUFFERS >= 1 + MotionVectorBindings::DYNAMIC_UNIFORM_BUFFERS && Resources::Vulkan::CommandArena::MAX_SET_DYNAMIC_STORAGE_BUFFERS >= 1);

// The set of the buffers that `pass.set_buffers` has from `first` on: one of the last ones, or a new one. Null without the memory for it.
VkDescriptorSet FindSet(const State& state, Resources::Vulkan::CommandArena& arena, Pass& pass, uint32_t first, bool dynamic)
{
   constexpr size_t MAX_COMPARED = 8;
   const std::span wanted = std::span(pass.set_buffers).subspan(first);
   for (const MadeSet& made : std::views::reverse(pass.sets) | std::views::take(MAX_COMPARED))
   {
      if (std::ranges::equal(std::span(pass.set_buffers).subspan(made.buffers.first, made.buffers.count), wanted))
      {
         pass.set_buffers.resize(first);
         return made.set;
      }
   }
   const VkDescriptorSet set = arena.AllocateSet(state.set_layouts[dynamic]);
   if (set == VK_NULL_HANDLE)
      return VK_NULL_HANDLE;
   constexpr size_t MAX_WRITES = 2 + MotionVectorBindings::MAX_BUFFERS * 2;
   std::array<VkDescriptorBufferInfo, MAX_WRITES> infos;
   std::array<VkWriteDescriptorSet, MAX_WRITES> writes;
   for (size_t i = 0; i < wanted.size(); i++)
   {
      const SetBuffer& buffer = wanted[i];
      infos[i] = {buffer.buffer, buffer.offset, buffer.range};
      writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = buffer.binding, .descriptorCount = 1, .descriptorType = GetDescriptorType(buffer.binding, dynamic), .pBufferInfo = &infos[i]};
   }
   state.owner->functions.UpdateDescriptorSets(state.device, uint32_t(wanted.size()), writes.data(), 0, nullptr);
   if (dynamic)
      pass.sets.push_back({set, {first, uint32_t(wanted.size())}});
   else // Its constants are elsewhere in each draw: no other one can have the set
      pass.set_buffers.resize(first);
   return set;
}

// The sets and the constants of the draws. False without the memory for them.
bool AddSets(const State& state, Resources::Vulkan::CommandArena& arena, const Recording& recording, Pass& pass)
{
   constexpr size_t PUSHES = 256;
   for (SecondDraw& second : pass.draws)
   {
      const Reads& reads = second.velocity->reads;
      const bool dynamic = recording.pipelines[second.draw->pipeline]->layout->dynamic;
      const size_t push_size = reads.push_constants ? std::max<size_t>(second.draw->pushes.count, PUSHES) : 0;
      const Resources::Vulkan::Constants constants = arena.AllocateConstants(PUSHES + push_size);
      if (!constants.data)
         return false;
      // Whole cache lines, once and in order: anything else is slow in the GPU's memory
      constexpr size_t CACHE_LINE = 64;
      std::vector<std::byte>& data = pass.constants;
      data.assign(reads.push_constants ? PUSHES + push_size : (sizeof(second.parameters) + CACHE_LINE - 1) / CACHE_LINE * CACHE_LINE, std::byte());
      const uint32_t first = uint32_t(pass.set_buffers.size());
      const auto add = [&](uint32_t binding, VkDescriptorBufferInfo buffer) {
         if (dynamic && binding < MotionVectorBindings::DYNAMIC_COUNT && buffer.offset <= UINT32_MAX)
            second.set_offsets[binding] = uint32_t(std::exchange(buffer.offset, 0));
         pass.set_buffers.push_back({binding, buffer.buffer, buffer.offset, buffer.range});
      };
      std::memcpy(data.data(), &second.parameters, sizeof(second.parameters));
      add(MotionVectorBindings::PARAMETERS, {constants.buffer, constants.offset, sizeof(second.parameters)});
      if (reads.push_constants)
      {
         // How many there are depends on the command buffer's earlier draws, not on the object: this frame's stay where last frame's end
         std::ranges::copy(std::span(recording.pushes).subspan(second.draw->pushes.first, second.draw->pushes.count), data.data() + PUSHES);
         std::ranges::copy(second.previous_pushes.first(std::min(second.previous_pushes.size(), push_size)), data.data() + PUSHES);
         for (uint32_t i = 0; i < second.addresses.count; i++)
            std::memcpy(data.data() + PUSHES + reads.addresses[i].push_offset, &pass.addresses[second.addresses.first + i], sizeof(VkDeviceAddress));
         add(MotionVectorBindings::PUSH_CONSTANTS, {constants.buffer, constants.offset + PUSHES, push_size});
      }
      std::memcpy(constants.data, data.data(), data.size());
      for (uint32_t i = 0; i < second.buffers.count; i++)
         add(reads.buffers[i].previous_binding, pass.buffers[second.buffers.first + i]);
      second.set = FindSet(state, arena, pass, first, dynamic);
      if (second.set == VK_NULL_HANDLE)
         return false;
   }
   return true;
}

// Slots next to each other together, but for those with a size and those without. Those the game never bound stay so.
void BindVertexBuffers(const DeviceFunctions& functions, VkCommandBuffer command_buffer, std::span<const Vk::VertexBuffer> slots, bool with_strides)
{
   constexpr size_t MAX_BOUND = 32; // At once
   std::array<VkBuffer, MAX_BOUND> buffers;
   std::array<VkDeviceSize, MAX_BOUND> offsets, sizes, strides;
   uint32_t count = 0;
   for (size_t i = 0; i < slots.size(); i++)
   {
      const Vk::VertexBuffer& slot = slots[i];
      if (slot.buffer == VK_NULL_HANDLE)
         continue;
      buffers[count] = slot.buffer;
      offsets[count] = slot.offset;
      sizes[count] = slot.size.value_or(VK_WHOLE_SIZE);
      strides[count] = slot.stride.value_or(0);
      count++;
      if (count < MAX_BOUND && i + 1 < slots.size() && slots[i + 1].buffer != VK_NULL_HANDLE && slots[i + 1].size.has_value() == slot.size.has_value())
         continue;
      const uint32_t first = uint32_t(i + 1 - count);
      const bool has_sizes = slot.size.has_value();
      if ((has_sizes || with_strides) && functions.CmdBindVertexBuffers2)
         functions.CmdBindVertexBuffers2(command_buffer, first, count, buffers.data(), offsets.data(), has_sizes ? sizes.data() : nullptr, with_strides ? strides.data() : nullptr);
      else
         functions.CmdBindVertexBuffers(command_buffer, first, count, buffers.data(), offsets.data());
      count = 0;
   }
}

void BindIndices(const DeviceFunctions& functions, VkCommandBuffer command_buffer, const Vk::IndexBuffer& indices)
{
   if (indices.buffer == VK_NULL_HANDLE)
      return;
   if (indices.size && functions.CmdBindIndexBuffer2)
      functions.CmdBindIndexBuffer2(command_buffer, indices.buffer, indices.offset, *indices.size, indices.type);
   else
      functions.CmdBindIndexBuffer(command_buffer, indices.buffer, indices.offset, indices.type);
}

void BindDraw(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const Recording& recording, Pass& pass, const SecondDraw& second, const SecondDraw* last)
{
   const DeviceFunctions& functions = dispatch.functions;
   constexpr VkPipelineBindPoint GRAPHICS = VK_PIPELINE_BIND_POINT_GRAPHICS;
   const Draw& draw = *second.draw;
   const Pipeline& pipeline = *recording.pipelines[draw.pipeline];
   const Draw* last_draw = last ? last->draw : nullptr;
   const bool new_pipeline = !last || last->velocity->handle != second.velocity->handle;
   const bool new_layout = !last || recording.pipelines[last_draw->pipeline]->layout != pipeline.layout;
   const auto changed = [&](Range Draw::* range) { return !last || (last_draw->*range).first != (draw.*range).first || (last_draw->*range).count != (draw.*range).count; };
   if (new_pipeline)
      functions.CmdBindPipeline(command_buffer, GRAPHICS, second.velocity->handle);
   if (new_pipeline || changed(&Draw::dynamic))
   {
      for (const Vk::DynamicState& state : std::span(recording.dynamic).subspan(draw.dynamic.first, draw.dynamic.count))
      {
         if (std::ranges::contains(second.velocity->dynamic, state.state))
            state.replay(functions, command_buffer);
      }
   }
   if (!last || std::memcmp(&last_draw->viewport, &draw.viewport, sizeof(VkViewport)) != 0)
      functions.CmdSetViewport(command_buffer, 0, 1, &draw.viewport);
   if (!last || std::memcmp(&last_draw->scissor, &draw.scissor, sizeof(VkRect2D)) != 0)
      functions.CmdSetScissor(command_buffer, 0, 1, &draw.scissor);
   if (new_pipeline || new_layout || changed(&Draw::sets))
   {
      for (const uint32_t index : second.velocity->reads.sets)
      {
         const SetUse& set = recording.sets[draw.sets.first + index];
         if (set.pushed)
            Vk::PushAgain(dispatch, command_buffer, GRAPHICS, pipeline.layout->handle, index, *set.set);
         else
            functions.CmdBindDescriptorSets(command_buffer, GRAPHICS, pipeline.layout->handle, index, 1, &set.handle, set.offsets.count, recording.dynamic_offsets.data() + set.offsets.first);
      }
   }
   if (second.set != VK_NULL_HANDLE)
      functions.CmdBindDescriptorSets(command_buffer, GRAPHICS, pipeline.layout->handle, pipeline.layout->set, 1, &second.set, pipeline.layout->dynamic ? uint32_t(second.set_offsets.size()) : 0, second.set_offsets.data());
   if (new_layout || changed(&Draw::pushes))
   {
      for (const VkPushConstantRange& range : pipeline.layout->pushes)
      {
         // What the game didn't push is undefined to it too
         if (range.offset >= draw.pushes.count)
            continue;
         const uint32_t size = std::min(range.size, draw.pushes.count - range.offset) / 4 * 4;
         if (size > 0)
            functions.CmdPushConstants(command_buffer, pipeline.layout->handle, range.stageFlags, range.offset, size, recording.pushes.data() + draw.pushes.first + range.offset);
      }
   }
   if (second.previous_vertices)
   {
      // Its own slots alone, and the previous ones after them
      const std::span bound = std::span(recording.vertex_buffers).subspan(draw.vertex_buffers.first, draw.vertex_buffers.count);
      std::vector<Vk::VertexBuffer>& slots = pass.slots;
      slots.assign(size_t(pipeline.previous_binding) * 2, {});
      for (uint32_t i = 0; i < pipeline.bindings.size(); i++)
      {
         const VkVertexInputBindingDescription& binding = pipeline.bindings[i];
         const Vk::VertexBuffer& game = bound[binding.binding];
         const VkDeviceSize stride = GetStride(pipeline, binding, game);
         Vk::VertexBuffer& current = slots[binding.binding];
         current = {.buffer = game.buffer, .offset = game.offset, .stride = stride};
         if (second.from_zero)
            current.offset += stride * VkDeviceSize(GetFirst(draw.call, binding.inputRate == VK_VERTEX_INPUT_RATE_INSTANCE));
         const VertexBinding& previous = pass.vertices[second.vertices.first + i];
         slots[binding.binding + pipeline.previous_binding] = {.buffer = previous.buffer, .offset = previous.offset, .stride = stride};
      }
      BindVertexBuffers(functions, command_buffer, slots, pipeline.dynamic_strides);
   }
   else if (new_pipeline || last->previous_vertices || changed(&Draw::vertex_buffers))
      BindVertexBuffers(functions, command_buffer, std::span(recording.vertex_buffers).subspan(draw.vertex_buffers.first, draw.vertex_buffers.count), pipeline.dynamic_strides);
   if (draw.call.indexed && (!last || last_draw->indices != draw.indices || !last_draw->call.indexed))
      BindIndices(functions, command_buffer, recording.indices[draw.indices]);
}

// The draw `index` of a multi draw
Vk::Call GetMultiDraw(const Vk::Call& call, uint32_t index)
{
   Vk::Call draw = {.indexed = call.indexed, .instances = call.instances, .first_instance = call.first_instance};
   const std::byte* const info = static_cast<const std::byte*>(call.multi_draws) + size_t(index) * call.stride;
   if (!call.indexed)
   {
      const auto& plain = *reinterpret_cast<const VkMultiDrawInfoEXT*>(info);
      draw.first = plain.firstVertex;
      draw.count = plain.vertexCount;
      return draw;
   }
   const auto& indexed = *reinterpret_cast<const VkMultiDrawIndexedInfoEXT*>(info);
   draw.first = indexed.firstIndex;
   draw.count = indexed.indexCount;
   draw.base_vertex = call.vertex_offset ? *call.vertex_offset : indexed.vertexOffset;
   return draw;
}

void RunDraw(const DeviceFunctions& functions, VkCommandBuffer command_buffer, const SecondDraw& second)
{
   const Vk::Call& call = second.draw->call;
   if (!call.indirect)
   {
      const uint32_t first_instance = second.from_zero ? 0 : call.first_instance;
      if (call.indexed)
         functions.CmdDrawIndexed(command_buffer, call.count, call.instances, call.first, second.from_zero ? 0 : call.base_vertex, first_instance);
      else
         functions.CmdDraw(command_buffer, call.count, call.instances, second.from_zero ? 0 : call.first, first_instance);
   }
   else if (call.count_buffer != VK_NULL_HANDLE)
      (call.indexed ? functions.CmdDrawIndexedIndirectCount : functions.CmdDrawIndirectCount)(
         command_buffer, call.buffer, call.offset, call.count_buffer, call.count_offset, call.draws, call.stride);
   else
      (call.indexed ? functions.CmdDrawIndexedIndirect : functions.CmdDrawIndirect)(command_buffer, call.buffer, call.offset, call.draws, call.stride);
}

// Whether the draws have their depth tested, and what else the motion vectors need of them
struct DepthUse
{
   bool tested = false;
   bool written = false;
   bool left = false; // The depth it draws is there after it
   bool stencil_tested = false;
   VkCompareOp compare = VK_COMPARE_OP_ALWAYS;
};

DepthUse GetDepthUse(const Vk::CommandBuffer::State& state)
{
   const Vk::Pipeline* pipeline = state.pipelines[VK_PIPELINE_BIND_POINT_GRAPHICS].get();
   if (!pipeline)
      return {};
   const auto get = [&](VkDynamicState dynamic, auto member) {
      return pipeline->dynamic.Has(dynamic) ? state.fixed.depth_stencil.*member : pipeline->state.depth_stencil.*member;
   };
   DepthUse use = {.tested = get(VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, &VkPipelineDepthStencilStateCreateInfo::depthTestEnable) == VK_TRUE,
      .stencil_tested = get(VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, &VkPipelineDepthStencilStateCreateInfo::stencilTestEnable) == VK_TRUE,
      .compare = get(VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, &VkPipelineDepthStencilStateCreateInfo::depthCompareOp)};
   use.written = use.tested && get(VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, &VkPipelineDepthStencilStateCreateInfo::depthWriteEnable) == VK_TRUE;
   use.left = use.written || (use.tested && use.compare == VK_COMPARE_OP_EQUAL);
   return use;
}

// The test of the masks, against the depth that the pass left. A draw that wrote its own there would fail the game's LESS or GREATER.
VkCompareOp GetMaskCompare(const DepthUse& depth)
{
   if (depth.written && depth.compare == VK_COMPARE_OP_LESS)
      return VK_COMPARE_OP_LESS_OR_EQUAL;
   if (depth.written && depth.compare == VK_COMPARE_OP_GREATER)
      return VK_COMPARE_OP_GREATER_OR_EQUAL;
   return depth.compare;
}

// What a draw does to the first color target with the bound state, by D3D11's rules (ClassifyBoundBlend)
struct BlendUse
{
   bool opaque = false; // Without a color target too, but not when it writes no color
   bool by_alpha = false;
   VkPipelineColorBlendAttachmentState state = {};
};

BlendUse GetBlendUse(const Vk::CommandBuffer::State& state)
{
   const Vk::Pipeline& pipeline = *state.pipelines[VK_PIPELINE_BIND_POINT_GRAPHICS];
   const auto get = [&](VkDynamicState dynamic) -> const VkPipelineColorBlendAttachmentState* {
      const auto& targets = pipeline.dynamic.Has(dynamic) ? state.blend.targets : pipeline.blend.targets;
      return targets.empty() ? nullptr : &targets[0];
   };
   const VkPipelineColorBlendAttachmentState* const enable = get(VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT);
   const VkPipelineColorBlendAttachmentState* const equation = get(VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT);
   const VkPipelineColorBlendAttachmentState* const write = get(VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT);
   if (!enable || !equation || !write || state.targets.colors.empty())
      return {.opaque = true};
   BlendUse use = {.state = *equation};
   use.state.blendEnable = enable->blendEnable;
   use.state.colorWriteMask = write->colorWriteMask;
   const bool add = use.state.colorBlendOp == VK_BLEND_OP_ADD;
   use.opaque = use.state.colorWriteMask != 0 && (!use.state.blendEnable || (add && use.state.srcColorBlendFactor == VK_BLEND_FACTOR_ONE && use.state.dstColorBlendFactor == VK_BLEND_FACTOR_ZERO));
   use.by_alpha = use.state.blendEnable && add && use.state.srcColorBlendFactor == VK_BLEND_FACTOR_SRC_ALPHA && use.state.dstColorBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
   return use;
}

// What a draw without motion vectors writes into the masks, Count for nothing
PixelPatch GetMask(const Config& config, const VkPipelineColorBlendAttachmentState& blend, const DepthUse& depth, uint32_t pixel_shader_hash)
{
   if (config.get_mask_patch)
   {
      const PixelPatch patch = config.get_mask_patch(blend, pixel_shader_hash, depth.written);
      const bool is_mask = patch != PixelPatch::MotionVectors && patch != PixelPatch::Blended && patch != PixelPatch::BlendedMask;
      return is_mask ? patch : PixelPatch::Count;
   }
   const VkBlendFactor source = blend.srcColorBlendFactor, destination = blend.dstColorBlendFactor;
   const bool add = blend.colorBlendOp == VK_BLEND_OP_ADD;
   if (!blend.blendEnable || (config.masks_only && (blend.colorWriteMask == 0 || !add)))
      return PixelPatch::Count;
   if (source == VK_BLEND_FACTOR_ONE)
   {
      if (config.masks_only && destination == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA)
         return PixelPatch::MaskPremultiplied;
      // UE3's additive light passes test the stencil (its light channels), its translucents don't
      return config.additive_one_mask && add && destination == VK_BLEND_FACTOR_ONE && !depth.stencil_tested ? PixelPatch::MaskAdditiveOne : PixelPatch::Count;
   }
   if (source != VK_BLEND_FACTOR_SRC_ALPHA || (config.unmasked_depth_writes && depth.written))
      return PixelPatch::Count;
   if (destination == VK_BLEND_FACTOR_ONE)
      return PixelPatch::MaskAdditive;
   return !config.masks_only || destination == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA ? PixelPatch::MaskAlpha : PixelPatch::Count;
}

// Luma's version of the draw's pixel shader to patch, null for the game's code: a bytecode patch, or the file of a shader that
// Config::patches_replacement accepts
std::shared_ptr<const Shaders::CompiledShader> FindReplacedPixel(State& state, const Shaders::Variants::Vulkan::Built* variant, uint32_t pixel_shader_hash)
{
   constexpr size_t PIXEL = size_t(ShaderStage::Pixel);
   if (!variant || !variant->compiled[PIXEL])
      return nullptr;
   const Config& config = *state.config;
   if (variant->sources[PIXEL] == Shaders::Variants::Source::File && !(config.patches_replacement && config.patches_replacement(pixel_shader_hash)))
      return nullptr;
   if (!variant->compiled[PIXEL]->luma_set && variant->compiled[PIXEL]->requests.empty())
      return variant->compiled[PIXEL];
   Tell(state, std::format("the pixel shader 0x{:08X} is replaced by one that reads Luma's cbuffers or textures: its draws take the alpha and the masks from the game's code", pixel_shader_hash));
   return nullptr;
}

PassTarget MakeTarget(const Vk::Attachment& attachment)
{
   if (!attachment.view || !attachment.view->image)
      return {};
   const Vk::Image& image = *attachment.view->image;
   const uint32_t mip = attachment.view->range.baseMipLevel;
   return {.image = image.handle,
      .format = image.game_format != VK_FORMAT_UNDEFINED ? image.game_format : attachment.view->format,
      .size = {std::max(image.extent.width >> mip, 1u), std::max(image.extent.height >> mip, 1u)},
      .samples = image.samples};
}
} // namespace

// ---- Init ----

bool AddEvents(const Config& config)
{
   if (const char* const error = module_config ? "added twice" : FindConfigError(config))
   {
      Log::Error("Motion vectors: {}", error);
      return false;
   }
   module_config = &config;
   if (!config.masks_only)
      Resources::Database::RegisterRuntimeTexture(TEXTURE_NAME, Resources::Database::Invalidation::None);
   if (config.can_fill)
      Resources::Database::RegisterRuntimeTexture(DEVICE_DEPTH_NAME, Resources::Database::Invalidation::None);
   for (const std::string_view name : {MASK_DRAWS_NAME, REACTIVE_NAME, TRANSPARENCY_NAME})
   {
      if (config.reactive_mask_used)
         Resources::Database::RegisterRuntimeTexture(name, Resources::Database::Invalidation::Idle);
   }
   return true;
}

bool IsConfigured()
{
   return module_config != nullptr;
}

void Reset()
{
   module_config = nullptr;
}

void OnCreateDevice(VkDevice device)
{
   const std::shared_ptr<DeviceDispatch> dispatch = IsConfigured() ? Hooks::Vulkan::FindDevice(device) : nullptr;
   if (!dispatch || !dispatch->objects || !dispatch->objects->restores || !dispatch->textures || !dispatch->creation.HasGraphics())
      return;
   auto state = std::make_shared<State>();
   state->config = module_config;
   state->device = device;
   state->owner = Resources::Database::Vulkan::GetOwner(*dispatch);
   state->objects = dispatch->objects;
   if (const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch->physical_device); instance && instance->get_physical_device_properties)
   {
      VkPhysicalDeviceProperties properties = {};
      instance->get_physical_device_properties(dispatch->physical_device, &properties);
      state->limits = {.sets = properties.limits.maxBoundDescriptorSets,
         .dynamic_uniform_buffers = properties.limits.maxDescriptorSetUniformBuffersDynamic,
         .dynamic_storage_buffers = properties.limits.maxDescriptorSetStorageBuffersDynamic,
         .vertex_bindings = properties.limits.maxVertexInputBindings,
         .vertex_attributes = properties.limits.maxVertexInputAttributes,
         .varyings = std::min(properties.limits.maxVertexOutputComponents, properties.limits.maxFragmentInputComponents) / 4};
   }
   state->has_addresses = dispatch->creation.Has(Hooks::Vulkan::UpscalerFeature::BufferDeviceAddress);
   Hooks::Scope::Guard scope;
   for (const bool dynamic : {false, true})
   {
      std::array<VkDescriptorSetLayoutBinding, MotionVectorBindings::COUNT> bindings;
      for (uint32_t i = 0; i < bindings.size(); i++)
         bindings[i] = {.binding = i, .descriptorType = GetDescriptorType(i, dynamic), .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_VERTEX_BIT};
      const VkDescriptorSetLayoutCreateInfo info = {
         .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = uint32_t(bindings.size()), .pBindings = bindings.data()};
      VkDescriptorSetLayout& layout = state->set_layouts[dynamic];
      if (const VkResult result = dispatch->functions.CreateDescriptorSetLayout(device, &info, nullptr, &layout); result != VK_SUCCESS)
      {
         Log::Error("Motion vectors: the device can't have them, vkCreateDescriptorSetLayout failed ({})", int32_t(result));
         return;
      }
      state->owned_set_layouts[dynamic] = Owned(state->owner, &DeviceFunctions::DestroyDescriptorSetLayout, layout);
   }
   dispatch->motion_vectors = std::move(state);
}

void OnDestroyDevice(const DeviceDispatch& dispatch)
{
   if (!dispatch.motion_vectors)
      return;
   State& state = *dispatch.motion_vectors;
   // After the job that works with it
   std::scoped_lock lifetime(state.lifetime_mutex);
   state.destroyed = true;
   state.active = false;
   state.pipelines.RemoveIf([](const Pipeline&) { return true; });
   std::scoped_lock lock(state.mutex, state.passes_mutex);
   state.render_passes.clear();
   state.texture = {};
   state.device_depth = {};
   state.mask_draws = {};
   state.scene_objects.Reset();
   state.current = {};
   state.previous = {};
   state.pass.reset();
   state.owned_set_layouts = {};
   // The threads' cached dispatch can outlive the device
   state.objects.reset();
   state.owner.reset();
}

State* GetState(VkDevice device)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   return dispatch ? dispatch->motion_vectors.get() : nullptr;
}

// ---- For the game ----

void EndFrame(State& state, bool active)
{
   active = active && Settings::IsEnabled();
   const uint32_t present = ++state.presents;
   std::scoped_lock lock(state.mutex);
   state.active = active;
   // Its end never came: the game left it, or its pass isn't there
   if (state.scene_open && (!active || present - state.opened_present > MAX_PRESENTS))
      state.scene_open = false;
}

bool IsActive(const State& state)
{
   return state.active;
}

namespace {
// What the passes of the scene made so far
Scene MakeScene(const State& state)
{
   Scene scene = {.texture = state.texture,
      .size = state.size,
      .jitter = state.jitter,
      .jitter_ndc = {2.f * state.jitter.x / float(state.size.x), 2.f * state.jitter.y / float(state.size.y)},
      .reprojection = state.reprojection,
      .camera = state.camera,
      .has_previous_camera = state.previous_camera.has_value(),
      .has_marker = state.has_marker,
      .device_depth = state.device_depth};
   if (!state.has_masks || !state.mask_draws)
      return scene;
   const auto get = [&](std::string_view name) {
      return Resources::Database::GetTexture(state.device, Utils::Hash::Name(name), state.size.x, state.size.y, VK_FORMAT_R8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT).value_or(Resources::Database::Vulkan::Texture());
   };
   const Resources::Database::Vulkan::Texture reactive = get(REACTIVE_NAME), transparency = get(TRANSPARENCY_NAME);
   // All of them or none
   if (reactive && transparency)
   {
      scene.mask_draws = state.mask_draws;
      scene.reactive = reactive;
      scene.transparency = transparency;
   }
   return scene;
}
} // namespace

std::optional<Scene> EndScene(State& state)
{
   std::scoped_lock lock(state.mutex);
   if (!std::exchange(state.scene_open, false) || !state.drawn)
      return std::nullopt;
   Scene scene = MakeScene(state);
#if DEVELOPMENT
   state.textures.clear();
   const std::pair<std::string_view, const Resources::Database::Vulkan::Texture&> textures[] = {{TEXTURE_NAME, state.texture}, {DEVICE_DEPTH_NAME, state.device_depth}, {MASK_DRAWS_NAME, state.mask_draws}, {REACTIVE_NAME, scene.reactive}, {TRANSPARENCY_NAME, scene.transparency}};
   for (const auto& [name, texture] : textures)
   {
      if (!texture)
         continue;
      TextureRecord& record = state.textures.emplace_back(TextureRecord{.name = std::string(name), .image = texture});
      record.image.object.reset();
   }
#endif
   return scene;
}

void SetFrameCamera(State& state, const std::array<float, 16>& view_projection)
{
   std::scoped_lock lock(state.mutex);
   if (!state.scene_open)
   {
      state.next_camera = view_projection;
      return;
   }
   state.camera = view_projection;
   UpdateReprojection(state);
}

void RestartView(State& state)
{
   std::scoped_lock lock(state.mutex);
   state.scene_objects.ClearCurrent();
   state.camera.reset();
   state.pre_view_translation.reset();
   state.reprojection = {};
   state.drawn = false;
   state.restarted = true;
   state.stats.view_restarts++;
}

void ReleaseSceneResources(State& state)
{
   std::scoped_lock lock(state.mutex);
   // What the GPU still reads is kept by its command buffers
   state.texture = {};
   state.device_depth = {};
   state.mask_draws = {};
#if DEVELOPMENT
   state.textures.clear();
#endif
   state.scene_objects.Reset();
   state.current = {};
   state.previous = {};
   state.pass.reset();
   state.history_size = 0;
   state.scene_open = state.drawn = false;
}

Stats GetLastStats(State& state)
{
   std::scoped_lock lock(state.mutex);
   return state.last_stats;
}

// ---- The game's command buffers ----

void OnBegin(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkCommandBufferUsageFlags usage)
{
   Vk::CommandBuffer* found = dispatch.motion_vectors ? Vk::FindCommandBuffer(dispatch, command_buffer) : nullptr;
   if (!found || found->secondary)
      return;
   std::shared_ptr<Recording>& recording = found->state.motion_vectors;
   if (!recording)
      recording = std::make_shared<Recording>();
   recording->BeginPass();
   recording->bound_vertex_buffers.clear();
   recording->bound_indices = {};
   recording->usage = usage;
   recording->sequence = 0;
   recording->submitted = false;
}

void OnBindVertexBuffers(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t first, std::span<const VkBuffer> buffers, const VkDeviceSize* offsets,
   const VkDeviceSize* sizes, const VkDeviceSize* strides)
{
   Recording* recording = GetRecording(dispatch, command_buffer);
   if (!recording)
      return;
   std::vector<Vk::VertexBuffer>& slots = recording->bound_vertex_buffers;
   if (slots.size() < first + buffers.size())
      slots.resize(first + buffers.size());
   for (size_t i = 0; i < buffers.size(); i++)
      slots[first + i] = {.buffer = buffers[i], .offset = offsets[i], .size = sizes ? std::optional(sizes[i]) : std::nullopt, .stride = strides ? std::optional(strides[i]) : slots[first + i].stride};
   recording->vertex_buffers_changed = true;
}

void OnBindIndexBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, std::optional<VkDeviceSize> size, VkIndexType type)
{
   Recording* recording = GetRecording(dispatch, command_buffer);
   if (!recording)
      return;
   recording->bound_indices = {buffer, offset, size, type};
   recording->indices_changed = true;
}

void OnBeginPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   if (!dispatch.motion_vectors)
      return;
   State& state = *dispatch.motion_vectors;
   Vk::CommandBuffer* found = Vk::FindCommandBuffer(dispatch, command_buffer);
   Recording* recording = found ? found->state.motion_vectors.get() : nullptr;
   if (!recording)
      return;
   recording->BeginPass();
   found->state.keeps_attachments = false;
   const bool masks_only = state.config->masks_only;
   const PassTarget depth = MakeTarget(found->state.targets.depth);
   if (!state.active || (depth.image == VK_NULL_HANDLE && !masks_only))
      return;
   std::vector<PassTarget> colors;
   for (const Vk::Attachment& color : found->state.targets.colors)
      colors.push_back(MakeTarget(color));
   const Math::uint2 size = depth.image == VK_NULL_HANDLE && !colors.empty() ? colors.front().size : depth.size;
   if (size.x == 0 || size.y == 0)
      return;
   const ScenePass pass = state.config->accept_scene({.command_buffer = command_buffer, .colors = colors, .depth = depth});
   if (pass == ScenePass::None)
      return;
   std::scoped_lock lock(state.mutex);
   if (!state.scene_open)
      OpenFrame(state, size);
   else if (state.restarted)
      OpenView(state, size);
   if (masks_only && !state.has_masks)
      return;
   // In the pass's own pixels
   recording->jitter = {state.jitter.x * (float(size.x) / float(state.size.x)), state.jitter.y * (float(size.y) / float(state.size.y))};
   recording->pass = pass == ScenePass::Unmasked ? ScenePass::MotionVectors : pass;
   recording->has_masks = state.has_masks && pass != ScenePass::Unmasked;
   recording->masks_unmatched = recording->has_masks && state.masks_unmatched;
   if (recording->pass == ScenePass::MotionVectors && size != state.size)
   {
      Refuse(state, "pass", "it hasn't the size of the scene's first pass");
      recording->stats.rejected[size_t(Reject::Size)]++;
      recording->pass = ScenePass::Jittered;
   }
   found->state.keeps_attachments = recording->pass == ScenePass::MotionVectors;
}

Math::float2 GetJitter(const Vk::CommandBuffer& command_buffer)
{
   Recording* recording = command_buffer.state.motion_vectors.get();
   if (!recording || recording->pass == ScenePass::None || recording->jitter == Math::float2() || !GetDepthUse(command_buffer.state).tested)
      return {};
   return recording->jitter;
}

void OnDraw(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const Vk::Call& call)
{
   const Vk::CommandBuffer* found = dispatch.motion_vectors ? Vk::FindCommandBuffer(dispatch, command_buffer) : nullptr;
   Recording* recording = found ? found->state.motion_vectors.get() : nullptr;
   if (!recording || recording->pass == ScenePass::None)
      return;
   State& state = *dispatch.motion_vectors;
   const Vk::CommandBuffer::State& bound = found->state;
   const Vk::Pipeline* game = bound.pipelines[VK_PIPELINE_BIND_POINT_GRAPHICS].get();
   const DepthUse depth = GetDepthUse(bound);
   recording->stats.jitter_draws += depth.tested && recording->jitter != Math::float2();
   if (recording->pass != ScenePass::MotionVectors)
      return;
   const auto reject = [&](Reject reason) { recording->stats.rejected[size_t(reason)]++; };
   if (!game || game->handle == VK_NULL_HANDLE)
   {
      Refuse(state, "draw", "the game binds shader objects instead of a pipeline");
      return reject(Reject::Shaders);
   }
   const Config& config = *state.config;
   if (!depth.tested && !config.masks_only)
      return reject(Reject::DepthTest);
   const Shaders::Database::Shader* const pixel_shader = game->shaders[size_t(ShaderStage::Pixel)];
   const uint32_t pixel_shader_hash = pixel_shader ? pixel_shader->hash : 0;
   const BlendUse blend = GetBlendUse(bound);
   const PixelPatch mask = recording->has_masks ? GetMask(config, blend.state, depth, pixel_shader_hash) : PixelPatch::Count;
   const bool is_excluded = blend.by_alpha && config.is_excluded_pixel_shader && config.is_excluded_pixel_shader(pixel_shader_hash);
   const bool has_vectors = !config.masks_only && (blend.opaque || blend.by_alpha) && !is_excluded;
   if (!has_vectors)
   {
      reject(Reject::Blend);
      if (mask == PixelPatch::Count)
         return;
   }
   // The pipeline is the last draw's most of the time
   if (recording->last_pipeline != game)
   {
      std::shared_ptr<Pipeline> pipeline = state.pipelines.Find(game->handle);
      if (!pipeline)
         return reject(Reject::Shaders);
      if (recording->pipelines.empty() || recording->pipelines.back() != pipeline)
      {
         if (!pipeline->refusal.empty())
            Refuse(state, "pipeline", pipeline->refusal);
         recording->pipelines.push_back(std::move(pipeline));
      }
      recording->last_pipeline = game;
   }
   const Shaders::Variants::Vulkan::Built* variant = bound.variants[VK_PIPELINE_BIND_POINT_GRAPHICS].get();
   if (variant && variant->compiled[size_t(ShaderStage::Vertex)])
   {
      Refuse(state, "pipeline", "its vertex shader is replaced");
      return reject(Reject::Shaders);
   }
   if (!recording->pipelines.back()->refusal.empty())
      return reject(Reject::Shaders);
   if (call.name[0] != '\0' || (call.indirect && call.buffer == VK_NULL_HANDLE))
   {
      Refuse(state, "draw", "its arguments are the GPU's in a way Luma doesn't follow (generated commands, byte counts, addresses)");
      return reject(Reject::Shaders);
   }
   if (call.multi_draws && call.draws > 1 && recording->pipelines.back()->reads_draw_index)
   {
      Refuse(state, "draw", "its vertex shader reads the number of the draw in a multi draw");
      return reject(Reject::Shaders);
   }
   const auto is_empty = [&](uint32_t index) { return GetMultiDraw(call, index).count == 0; };
   if (!call.indirect && (call.instances == 0 || (call.multi_draws ? std::ranges::all_of(std::views::iota(0u, call.draws), is_empty) : call.count == 0)))
      return;
   const VkPrimitiveTopology topology = game->dynamic.Has(VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY) ? bound.fixed.topology : game->state.topology;
   if (topology < VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST || topology > VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN)
      return reject(Reject::Shaders);
   const auto [viewports, scissors] = Resources::Scaling::Vulkan::GetBoundRects(bound);
   if (viewports.empty() || scissors.empty() || (config.accept_viewport && !config.accept_viewport(viewports.front(), state.size)))
      return reject(Reject::Size);

   // The first draw finds everything changed (BeginPass)
   Draw draw = recording->draws.empty() ? Draw() : recording->draws.back();
   draw.call = call;
   draw.has_vectors = has_vectors;
   draw.blended = blend.by_alpha;
   draw.compare = depth.left ? VK_COMPARE_OP_EQUAL : depth.compare;
   draw.mask_compare = depth.tested && bound.targets.depth.view ? std::optional(GetMaskCompare(depth)) : std::nullopt;
   draw.mask = mask;
   draw.unmatched_mask = recording->masks_unmatched && blend.by_alpha && !(config.unmasked_depth_writes && depth.written) ? PixelPatch::MaskAlpha : PixelPatch::Count;
   const bool reads_pixel = draw.blended || !depth.left || mask != PixelPatch::Count || recording->pipelines.back()->writes_depth;
   draw.pixel = reads_pixel ? FindReplacedPixel(state, variant, pixel_shader_hash) : nullptr;
   draw.pipeline = uint32_t(recording->pipelines.size() - 1);
   draw.viewport = viewports.front();
   draw.scissor = scissors.front();
   if (recording->last_set_order != bound.set_order)
   {
      const std::vector<Vk::BoundSet>& sets = bound.sets[VK_PIPELINE_BIND_POINT_GRAPHICS];
      draw.sets = {uint32_t(recording->sets.size()), uint32_t(sets.size())};
      for (const Vk::BoundSet& set : sets)
      {
         recording->sets.push_back({.set = set.set, .handle = set.handle, .offsets = {uint32_t(recording->dynamic_offsets.size()), uint32_t(set.dynamic_offsets.size())}, .pushed = set.pushed});
         recording->dynamic_offsets.insert(recording->dynamic_offsets.end(), set.dynamic_offsets.begin(), set.dynamic_offsets.end());
      }
      recording->last_set_order = bound.set_order;
   }
   if (draw.pushes.count != bound.push_constants.size() ||
      (draw.pushes.count > 0 && std::memcmp(recording->pushes.data() + draw.pushes.first, bound.push_constants.data(), draw.pushes.count) != 0))
   {
      draw.pushes = {uint32_t(recording->pushes.size()), uint32_t(bound.push_constants.size())};
      recording->pushes.insert(recording->pushes.end(), bound.push_constants.begin(), bound.push_constants.end());
   }
   if (recording->last_dynamic_version != bound.dynamic_version)
   {
      draw.dynamic = {uint32_t(recording->dynamic.size()), uint32_t(bound.dynamic.size())};
      recording->dynamic.insert(recording->dynamic.end(), bound.dynamic.begin(), bound.dynamic.end());
      recording->last_dynamic_version = bound.dynamic_version;
   }
   if (std::exchange(recording->vertex_buffers_changed, false))
   {
      draw.vertex_buffers = {uint32_t(recording->vertex_buffers.size()), uint32_t(recording->bound_vertex_buffers.size())};
      recording->vertex_buffers.insert(recording->vertex_buffers.end(), recording->bound_vertex_buffers.begin(), recording->bound_vertex_buffers.end());
   }
   if (std::exchange(recording->indices_changed, false))
   {
      draw.indices = uint32_t(recording->indices.size());
      recording->indices.push_back(recording->bound_indices);
   }
   if (state.config->find_constants && draw.has_vectors)
   {
      draw.constants = uint32_t(recording->constants.size());
      recording->constants.push_back(state.config->find_constants(GetInfo(command_buffer, *recording, draw)));
   }
   if (!call.multi_draws)
      return recording->draws.push_back(std::move(draw));
   // Each one by itself: which draws the app puts in one can change with every frame, and each has a last frame of its own
   for (uint32_t i = 0; i < call.draws; i++)
   {
      draw.call = GetMultiDraw(call, i);
      if (draw.call.count > 0)
         recording->draws.push_back(draw);
   }
}

namespace {
// Why the pass that ended gets no motion vectors, empty if it can
std::string GetPassRefusal(const State& state, const Vk::CommandBuffer& command_buffer, const Recording& recording)
{
   const Vk::CommandBuffer::State& pass = command_buffer.state;
   if (pass.render_pass ? pass.contents != VK_SUBPASS_CONTENTS_INLINE : pass.rendering && (pass.rendering->info.flags & VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT))
      return "its draws are on secondary command buffers";
   if (recording.usage & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT)
      return "its command buffer can be submitted several times at once";
   if (state.resubmitted && !(recording.usage & VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT))
      return "its command buffer is recorded once and submitted again and again";
   if (std::string error = Vk::GetPassError(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS); !error.empty())
      return error;
   return Vk::GetRestoreError(*state.objects, command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS);
}

void DrawMotionVectors(const DeviceDispatch& dispatch, Vk::CommandBuffer& command_buffer, Recording& recording)
{
   const std::shared_ptr<State>& shared = dispatch.motion_vectors;
   State& state = *shared;
   const auto refuse = [&](std::string_view reason) { Refuse(state, "pass", reason); };
   if (const std::string refusal = GetPassRefusal(state, command_buffer, recording); !refusal.empty())
      return refuse(refusal);
   const bool masks_only = state.config->masks_only;
   const std::expected<PassDepth, std::string> depth = FindDepth(command_buffer, masks_only);
   if (!depth)
      return refuse(depth.error());
   Resources::Vulkan::CommandArena* arena = Resources::Database::Vulkan::GetArena(dispatch, command_buffer);
   if (!arena || !state.scene_open)
      return;

   if (!state.pre_view_translation && !recording.constants.empty())
   {
      // The one that goes with the frame's camera, which the first draws may not have
      std::optional<std::array<float, 16>> camera = state.camera;
      for (const DrawConstants& constants : recording.constants)
      {
         if (!camera && constants.camera && (!state.config->accept_frame_camera || state.config->accept_frame_camera(*constants.camera)))
            camera = constants.camera;
         if (camera && constants.camera == camera && constants.pre_view_translation)
         {
            state.pre_view_translation = constants.pre_view_translation;
            UpdateReprojection(state);
            break;
         }
      }
   }
   if (!state.pass)
      state.pass = std::make_shared<Pass>();
   Pass& pass = *state.pass;
   for (const Draw& draw : recording.draws)
   {
      PixelPatch mask = draw.mask;
      if (std::optional<SecondDraw> second = draw.has_vectors ? Prepare(state, shared, command_buffer, recording, draw, depth->format, pass, recording.stats) : std::nullopt)
      {
         // As in D3D11, a draw that has motion vectors needs no mask. The camera's motion alone isn't an unmatched particle's.
         mask = second->parameters.matched != 0 ? PixelPatch::Count : draw.unmatched_mask;
         pass.draws.push_back(std::move(*second));
      }
      if (std::optional<SecondDraw> second = mask != PixelPatch::Count ? PrepareMask(state, shared, command_buffer, recording, draw, mask, depth->format, pass, recording.stats) : std::nullopt)
         pass.masks.push_back(std::move(*second));
   }
   if (pass.draws.empty() && pass.masks.empty() && pass.copies.empty() && state.drawn)
      return;
   if (!AddSets(state, *arena, recording, pass))
      return refuse("there is no memory for its descriptors");
   if (!state.drawn || !(masks_only ? state.mask_draws : state.texture))
   {
      if (!masks_only)
      {
         constexpr VkImageUsageFlags USAGE = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
         const std::optional<Resources::Database::Vulkan::Texture> texture = Resources::Database::GetTexture(state.device, TEXTURE, state.size.x, state.size.y, MOTION_VECTOR_FORMAT, USAGE);
         if (!texture)
            return refuse("the target couldn't be created");
         state.texture = *texture;
      }
      if (state.has_marker)
      {
         // Without it the fill can't run
         state.device_depth = Resources::Database::GetTexture(state.device, Utils::Hash::Name(DEVICE_DEPTH_NAME), state.size.x, state.size.y, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT).value_or(Resources::Database::Vulkan::Texture());
         state.has_marker = bool(state.device_depth);
      }
      if (state.has_masks)
         state.mask_draws = Resources::Database::GetTexture(state.device, Utils::Hash::Name(MASK_DRAWS_NAME), state.size.x, state.size.y, MASK_FORMAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT).value_or(Resources::Database::Vulkan::Texture());
   }
   const bool clear = !std::exchange(state.drawn, true);
   if (clear)
      state.markers_filled = false;
   const auto create_target = [&](const Resources::Database::Vulkan::Texture& texture, VkFormat format) {
      const VkRenderPass render_pass = GetRenderPass(state, format, depth->format, clear);
      const VkImageView views[] = {texture.view, depth->view ? depth->view->handle : VK_NULL_HANDLE};
      const VkFramebuffer framebuffer = render_pass != VK_NULL_HANDLE ? arena->CreateFramebuffer({.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                                                           .renderPass = render_pass,
                                                                           .attachmentCount = depth->view ? 2u : 1u,
                                                                           .pAttachments = views,
                                                                           .width = state.size.x,
                                                                           .height = state.size.y,
                                                                           .layers = 1})
                                                                      : VK_NULL_HANDLE;
      return std::pair(render_pass, framebuffer);
   };
   std::pair<VkRenderPass, VkFramebuffer> vectors_target, masks_target;
   if (!masks_only)
      vectors_target = create_target(state.texture, MOTION_VECTOR_FORMAT);
   if (state.mask_draws && (clear || !pass.masks.empty()))
      masks_target = create_target(state.mask_draws, MASK_FORMAT);
   if (state.has_masks && (!state.mask_draws || ((clear || !pass.masks.empty()) && masks_target.second == VK_NULL_HANDLE)))
   {
      refuse("the target of its masks couldn't be created");
      state.has_masks = false; // For the frame
      state.mask_draws = {};
      pass.masks.clear();
   }
   if (vectors_target.second == VK_NULL_HANDLE && !(masks_only && state.has_masks))
   {
      state.drawn = !clear;
      if (!masks_only) // The one of the masks was told already
         refuse("the driver refused its framebuffer");
      return;
   }
   // Only now that they are recorded for certain: the next frame reads what has a place
   PlaceCopies(state, pass.copies, pass.regions, recording.stats);

   // What the GPU uses until it's done with the command buffer
   const VkCommandBuffer handle = command_buffer.handle;
   std::vector<std::shared_ptr<const void>>& kept = command_buffer.kept;
   if (state.texture)
      kept.push_back(state.texture.object);
   if (state.texture && dispatch.follows_fg_inputs)
      command_buffer.Use(state.texture.object.get());
   if (state.mask_draws)
      kept.push_back(state.mask_draws.object);
   kept.push_back(state.current.buffer);
   kept.push_back(state.previous.buffer);
   kept.append_range(recording.pipelines); // With their layouts and versions

   const DeviceFunctions& functions = dispatch.functions;
   Hooks::Scope::Guard scope;
   Vk::Synchronize(dispatch, handle, depth->to_attachment);
   std::vector<VkBufferCopy> regions;
   for (size_t i = 0; i < pass.regions.size(); i++)
   {
      regions.push_back(pass.regions[i].second);
      if (i + 1 < pass.regions.size() && pass.regions[i + 1].first == pass.regions[i].first)
         continue;
      functions.CmdCopyBuffer(handle, pass.regions[i].first, state.current.buffer->handle, uint32_t(regions.size()), regions.data());
      regions.clear();
   }
   const auto draw_again = [&](const std::pair<VkRenderPass, VkFramebuffer>& target, bool clear, float cleared, std::span<const SecondDraw> draws) {
      const VkClearValue clear_value = {.color = {.float32 = {cleared, cleared, 0.f, 0.f}}};
      const VkRenderPassBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
         .renderPass = target.first,
         .framebuffer = target.second,
         .renderArea = {{0, 0}, {state.size.x, state.size.y}},
         .clearValueCount = clear ? 1u : 0u,
         .pClearValues = clear ? &clear_value : nullptr};
      functions.CmdBeginRenderPass(handle, &begin, VK_SUBPASS_CONTENTS_INLINE);
      const SecondDraw* last = nullptr;
      for (const SecondDraw& second : draws)
      {
         BindDraw(dispatch, handle, recording, pass, second, last);
         RunDraw(functions, handle, second);
         last = &second;
      }
      functions.CmdEndRenderPass(handle);
   };
   std::span<const SecondDraw> draws = pass.draws;
   bool clear_vectors = clear;
   if (state.has_marker && !state.markers_filled && state.config->fill_markers_before_blend)
   {
      const auto first = std::ranges::find_if(draws, [](const SecondDraw& second) { return second.draw->blended; });
      DeviceData* const device_data = first != draws.end() ? Devices::Find(state.device) : nullptr;
      const VkRenderPass load = device_data ? GetRenderPass(state, MOTION_VECTOR_FORMAT, depth->format, false) : VK_NULL_HANDLE;
      if (load != VK_NULL_HANDLE)
      {
         state.markers_filled = true;
         draw_again(vectors_target, clear, MARKER, {draws.begin(), first});
         Vk::Synchronize(dispatch, handle, depth->back);
         Vk::RunAfterPass(command_buffer, [&] { state.config->fill_markers_before_blend(handle, *device_data, MakeScene(state)); });
         Vk::Synchronize(dispatch, handle, depth->to_attachment);
         vectors_target.first = load;
         draws = {first, draws.end()};
         clear_vectors = false;
      }
   }
   if (!masks_only)
      draw_again(vectors_target, clear_vectors, state.has_marker ? MARKER : 0.f, draws);
   if (masks_target.second != VK_NULL_HANDLE)
   {
      if (!masks_only)
         Vk::Synchronize(dispatch, handle); // The end of a pass writes its depth, changed or not
      draw_again(masks_target, clear, 0.f, pass.masks);
   }
   Vk::Synchronize(dispatch, handle, depth->back);
   if (!pass.draws.empty() || !pass.masks.empty())
   {
      command_buffer.state.clobbered[VK_PIPELINE_BIND_POINT_GRAPHICS] = true;
      // The vertex buffers with dynamic strides are Tracking's to bind again
      BindVertexBuffers(functions, handle, recording.bound_vertex_buffers, false);
      BindIndices(functions, handle, recording.bound_indices);
   }
   recording.sequence = ++state.sequence;
#if DEVELOPMENT
   const auto record = [&](std::string_view name, const Resources::Database::Vulkan::Texture& texture, std::string_view role) {
      Validation::Vulkan::RecordPass(handle, name); // For the report of a lost device
      Trace::Vulkan::RecordLumaPass(dispatch, handle,
         {.name = name,
            .views = {{.image = texture, .role = role}},
            .viewport = {.width = float(state.size.x), .height = float(state.size.y), .maxDepth = 1.f},
            .scissor = {{0, 0}, {state.size.x, state.size.y}},
            .blend = {.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT}});
      if (!Trace::Readback::IsArmed() && !Trace::DebugDraw::IsActive())
         return;
      const Resources::Database::Vulkan::Image target = texture;
      const Trace::Readback::Vulkan::PassView view = {Trace::Readback::ViewKind::RenderTarget, 0, &target};
      Trace::Readback::Vulkan::ReadAfterPass(dispatch, command_buffer, name, {&view, 1});
      if (Trace::DebugDraw::IsActive())
         Trace::DebugDraw::Vulkan::CaptureLumaPass(dispatch, command_buffer, name, {&view, 1});
   };
   if (!masks_only)
      record(PASS_NAME, state.texture, "Motion Vectors");
   if (masks_target.second != VK_NULL_HANDLE)
      record(MASK_PASS_NAME, state.mask_draws, "Reactive Masks");
#endif
}
} // namespace

void OnEndPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   Vk::CommandBuffer* found = dispatch.motion_vectors ? Vk::FindCommandBuffer(dispatch, command_buffer) : nullptr;
   Recording* recording = found ? found->state.motion_vectors.get() : nullptr;
   if (!recording || recording->pass == ScenePass::None)
      return;
   State& state = *dispatch.motion_vectors;
   {
      std::scoped_lock lock(state.mutex);
      if (recording->pass == ScenePass::MotionVectors)
      {
         DrawMotionVectors(dispatch, *found, *recording);
         if (state.pass)
            state.pass->Clear();
      }
      Add(state.stats, recording->stats);
   }
   recording->BeginPass();
}

void OnSubmit(const DeviceDispatch& dispatch, std::span<const VkCommandBuffer> command_buffers)
{
   if (!dispatch.motion_vectors)
      return;
   State& state = *dispatch.motion_vectors;
   for (const VkCommandBuffer command_buffer : command_buffers)
   {
      const std::shared_ptr<Vk::CommandBuffer> found = dispatch.objects->command_buffers.Find(command_buffer);
      Recording* recording = found ? found->state.motion_vectors.get() : nullptr;
      if (!recording || recording->sequence == 0)
         continue;
      if (std::exchange(recording->submitted, true) && !state.resubmitted.exchange(true))
         Log::Warning("Motion vectors: the game submits a command buffer again, its next ones without the one time flag get none");
      std::scoped_lock lock(state.mutex);
      if (recording->sequence < state.submitted)
         Refuse(state, "frame", "the game submits its passes in another order than it records them: their last frame may be another one");
      state.submitted = std::max(state.submitted, recording->sequence);
   }
}

#if DEVELOPMENT
std::vector<Snapshot> GetSnapshots()
{
   std::vector<Snapshot> snapshots;
   for (const std::shared_ptr<DeviceDispatch>& dispatch : IsConfigured() ? Hooks::Vulkan::GetDevices() : std::vector<std::shared_ptr<DeviceDispatch>>())
   {
      if (!dispatch->motion_vectors)
         continue;
      State& state = *dispatch->motion_vectors;
      Snapshot& snapshot = snapshots.emplace_back(Snapshot{.masks_only = state.config->masks_only, .active = state.active});
      {
         std::scoped_lock lock(state.mutex);
         snapshot.frame = state.frame;
         snapshot.textures = state.textures;
         snapshot.last_stats = state.last_stats;
         snapshot.history_bytes = state.previous.used;
      }
      std::scoped_lock lock(state.shaders_mutex);
      for (const auto& [shader, record] : state.records)
      {
         std::string patch = shader.second ? "motion vectors, previous vertices" : "motion vectors";
         if (record.texel_buffers)
            patch += ", texel buffers as this frame's";
         snapshot.shaders.push_back({.hash = shader.first, .patched = record.refusal.empty(), .patch = std::move(patch), .refusal = record.refusal});
      }
      for (const auto& [shader, refusal] : state.pixel_records)
         snapshot.shaders.push_back({.hash = shader.first, .stage = ShaderStage::Pixel, .patched = refusal.empty(), .patch = GetName(shader.second), .refusal = refusal});
      for (const auto& [reason, count] : state.refusals)
         snapshot.refusals.push_back({reason, count});
   }
   return snapshots;
}
#endif
} // namespace Vulkan
} // namespace MotionVectors
} // namespace Effects
} // namespace Luma
