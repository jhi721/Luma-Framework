#include "Effects/MotionVectors/D3D11/D3D11MotionVectors.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>

#include "DeviceData/DeviceData.hpp"
#include "Draw/D3D11/D3D11Draw.hpp"
#include "Game/GameRegistry.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Settings/Settings.hpp"
#include "Shaders/Shaders.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Shaders/ShaderTypes.hpp"
#include "Shaders/ShaderVariants.hpp"

namespace Luma {
namespace Effects {
namespace MotionVectors {
namespace D3D11 {
namespace {
// A camera matrix' 4 rows
constexpr UINT CAMERA_SIZE = 4 * 16;
static_assert(sizeof(ObjectTransform) == 3 * 16);
// The previous vertices' copy limit per draw: an indexed draw's last vertex isn't known, it copies to its buffer's end
constexpr UINT PREVIOUS_VERTICES_MAX_BYTES = 256 * 1024;
constexpr UINT MIN_VERTEX_STREAM_SIZE = 2 << 20;
constexpr UINT MAX_VERTEX_STREAM_SIZE = 64 << 20;
constexpr uint32_t MAX_RESOURCE_SLOTS = 16;
constexpr uint32_t REACTIVE_IDLE_FRAMES = 600;
constexpr uint32_t TIEBREAK_COUNT_FRAMES = 30;

// Set once, by AddEvents under Init
const Config* module_config = nullptr;
Game::Events game_events;
Game::D3D11::Events game_d3d11_events;

// The devices with a state. A fixed list, so the bind and map events find theirs without a lock: games have one, launchers and
// overlays may add one or two.
struct Slot
{
   std::atomic<ID3D11Device*> device = nullptr;
   std::atomic<ID3D11DeviceContext*> context = nullptr;
   std::unique_ptr<State> state;
};

std::array<Slot, 4> slots;
std::mutex slots_mutex; // Attaching and removing

using RenderTargets = std::array<ComPtr<ID3D11RenderTargetView>, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT>;

struct Targets
{
   RenderTargets rtvs;
   ComPtr<ID3D11DepthStencilView> dsv;
};

uint64_t ToHandle(const void* object)
{
   return uint64_t(reinterpret_cast<uintptr_t>(object));
}

uint64_t CombineHash(uint64_t key, uint64_t value)
{
   return key ^ (value + 0x9E3779B97F4A7C15ull + (key << 12) + (key >> 4));
}

bool HasTwoMatrices(CameraType type)
{
   return type == CameraType::ViewAndProjection || type == CameraType::WorldViewAndProjection;
}

// The bytes of the constants a camera needs
size_t GetCameraEnd(const Camera& camera)
{
   return (std::max)(camera.row + camera.camera_rows, HasTwoMatrices(camera.type) ? camera.projection_row + 4 : 0) * size_t(16);
}

// Null for a config the state machine can run
const char* FindConfigError(const Config& config)
{
   if (config.masks_only)
      return config.reactive_slot >= 1 && config.reactive_slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT ? nullptr : "the reactive slot isn't past the game's targets";
   const Camera& frame = config.frame_camera;
   if (config.layout.previous_slots.size() != 1 || config.layout.previous_slots[0].first != config.layout.object_slot)
      return "previous_slots isn't object_slot's pair";
   if (config.GetReactiveSlot() <= config.layout.target_slot || config.GetReactiveSlot() >= D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)
      return "the reactive slot isn't between the motion vector target and the last one";
   if (config.game_target_count < 1 || config.game_target_count > config.layout.target_slot)
      return "game_target_count overlaps the motion vector target";
   if (!config.accept_scene_color)
      return "accept_scene_color isn't set";
   if (frame.type != CameraType::ViewProjection && frame.type != CameraType::ViewAndProjection)
      return "the frame camera isn't a view projection";
   if (frame.row_vectors && frame.type != CameraType::ViewProjection)
      return "a row vector frame camera must be a ViewProjection";
   if (config.previous_resources && config.layout.resource_slots > MAX_RESOURCE_SLOTS)
      return "previous_resources has too many resource slots";
   if (config.palette_slot != UINT32_MAX && (!config.previous_resources || config.palette_slot >= config.layout.resource_slots))
      return "palette_slot isn't one of previous_resources' slots";
   for (const Camera& camera : config.cameras)
   {
      if (camera.type != CameraType::ViewProjection && ((camera.row_vectors && camera.type != CameraType::WorldViewProjection) || camera.camera_rows != 4))
         return "row vectors or camera_rows on a camera kind without them";
   }
   if (config.pre_view_translation_row != Patch::Layout::NO_ROW && (frame.type != CameraType::ViewProjection || !frame.row_vectors))
      return "pre_view_translation_row needs a row vector ViewProjection frame camera";
   // A translated world's tie-break is matched in its own world space, not the world solve's
   if (config.streamed_vertices && (frame.type != CameraType::ViewProjection || frame.camera_rows != 4 || config.pre_view_translation_row != Patch::Layout::NO_ROW))
      return "streamed_vertices needs a 4x4 ViewProjection frame camera and no PreViewTranslation";
   return nullptr;
}

// ---- Matrices ----

Matrix44D ReadMatrix(const std::vector<uint8_t>& constants, UINT offset)
{
   std::array<float, 16> values;
   std::memcpy(values.data(), constants.data() + offset, sizeof(values));
   Matrix44D matrix;
   std::ranges::copy(values, matrix.m.begin());
   return matrix;
}

void WriteMatrix(std::vector<uint8_t>& constants, UINT offset, const Matrix44D& matrix)
{
   std::array<float, 16> values;
   std::ranges::transform(matrix.m, values.begin(), [](double value) { return float(value); });
   std::memcpy(constants.data() + offset, values.data(), sizeof(values));
}

// A view matrix' 4th row isn't read from the constants: affine
Matrix44D ReadAffineMatrix(const std::vector<uint8_t>& constants, UINT offset)
{
   Matrix44D matrix;
   std::array<float, 12> values;
   std::memcpy(values.data(), constants.data() + offset, sizeof(values));
   std::ranges::copy(values, matrix.m.begin());
   return matrix;
}

// The frame camera's clip space transform: its product, or the projection of its view
Matrix44D ReadFrameViewProjection(const Camera& camera, const std::vector<uint8_t>& constants)
{
   if (camera.type == CameraType::ViewAndProjection)
      return ReadMatrix(constants, camera.projection_row * 16) * ReadAffineMatrix(constants, camera.row * 16);
   const Matrix44D matrix = ReadMatrix(constants, camera.row * 16);
   return camera.row_vectors ? matrix.GetTransposed() : matrix;
}

// Previous clip space from the current: previous * inverse(current), in double (absolute world translation). A translated world's
// (`pre_view_translation_row`) is previous * translation(previous PreViewTranslation - current) * inverse(current).
void UpdateReprojection(State& state)
{
   state.reprojection = {};
   if (!state.camera || !state.previous_camera)
      return;
   const Camera& camera = state.config->frame_camera;
   Matrix44D translation;
   translation.m[3] = state.pre_view_translation_delta[0];
   translation.m[7] = state.pre_view_translation_delta[1];
   translation.m[11] = state.pre_view_translation_delta[2];
   state.reprojection = ReadFrameViewProjection(camera, *state.previous_camera) * translation * ReadFrameViewProjection(camera, *state.camera).GetInverted();
}

// ---- Upkeep on the immediate context's thread ----

// The resources destroyed since, from any thread: before the constants are looked up, a new buffer may have an old one's address
void ForgetDestroyed(State& state)
{
   if (!state.destroyed_pending.load(std::memory_order_acquire))
      return;
   std::scoped_lock lock(state.destroyed_mutex);
   for (const uint64_t handle : state.destroyed)
      state.constants.Unregister(handle);
   state.destroyed.clear();
   state.destroyed_pending.store(false, std::memory_order_release);
}

// After a present, which may be another thread's (dgVoodoo)
void Trim(State& state)
{
   if (!state.trim_pending.load(std::memory_order_relaxed) || !state.trim_pending.exchange(false))
      return;
   // Turned off since the last draw: the game's next draws are left alone
   if (!state.active)
      RestoreGameBindings(state);
   state.constants.TrimPool(state.active);
   const bool masks_off = state.config->masks_only && !state.active;
   if (masks_off)
      state.scene_color.Reset();
   if (state.reactive_target && (masks_off || state.frame - state.reactive_frame > REACTIVE_IDLE_FRAMES))
      ReleaseReactiveMasks(state);
}

// The API set the context's state back to the defaults
void ForgetBindings(State& state)
{
   state.bound_states = {};
   state.bound_previous_upload = nullptr;
   state.bound_vertex_stream_srv = nullptr;
   state.game_jitter_slot = {};
   state.game_previous_slot = {};
}

// The previous vertices: a CPU write to a vertex buffer this frame
void RecordVertexWrite(State& state, ID3D11Resource* resource)
{
   if (!state.track_vertex_writes)
      return;
   D3D11_RESOURCE_DIMENSION dimension;
   resource->GetType(&dimension);
   if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER)
      return;
   D3D11_BUFFER_DESC desc;
   static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
   if ((desc.BindFlags & D3D11_BIND_VERTEX_BUFFER) == 0)
      return;
   state.vertex_writes.insert_or_assign(resource, state.frame);
   state.stats.vertex_writes++;
}

// ---- Events ----

void OnInitDevice(DeviceData& device_data)
{
   if (ID3D11Device* const* device = std::get_if<ID3D11Device*>(&device_data.device))
   {
      std::scoped_lock lock(slots_mutex);
      const auto slot = std::ranges::find_if(slots, [](const Slot& candidate) { return !candidate.state; });
      if (slot == slots.end())
      {
         Log::Warning("Motion vectors: too many devices, this one gets none");
      }
      else
      {
         ComPtr<ID3D11DeviceContext> context;
         (*device)->GetImmediateContext(&context);
         slot->state = std::make_unique<State>();
         slot->state->config = module_config;
         slot->state->device = *device;
         slot->state->context = context.Get();
         slot->device.store(*device, std::memory_order_release);
         slot->context.store(context.Get(), std::memory_order_release);
      }
   }
   Game::Registry::Call(game_events.on_init_device, device_data);
}

void OnDestroyDevice(DeviceData& device_data)
{
   Game::Registry::Call(game_events.on_destroy_device, device_data);
   ID3D11Device* const* const device = std::get_if<ID3D11Device*>(&device_data.device);
   if (!device)
      return;
   std::unique_ptr<State> state; // Destroyed outside the lock: its buffers' destruction reports events
   std::scoped_lock lock(slots_mutex);
   for (Slot& slot : slots)
   {
      if (slot.device.load() != *device)
         continue;
      slot.device.store(nullptr);
      slot.context.store(nullptr);
      state = std::move(slot.state);
   }
}

void OnCreateShader(ID3D11Device* device, ShaderStage stage, uint32_t hash, std::span<const uint8_t> bytecode, ID3D11DeviceChild* shader)
{
   if (State* const state = GetState(device); state && (stage == ShaderStage::Pixel || (stage == ShaderStage::Vertex && !state->config->masks_only)))
   {
      const Shaders::Database::Shader* const record = Shaders::Database::Find(hash);
      if (!record || record->bytecode.empty())
      {
         const std::unique_lock lock(state->mutex);
         state->bytecode.try_emplace(hash, bytecode.begin(), bytecode.end());
      }
   }
   Game::Registry::Call(game_d3d11_events.on_create_shader, device, stage, hash, bytecode, shader);
}

void OnCreateBlendState(ID3D11Device* device, D3D11_BLEND_DESC1& desc)
{
   Game::Registry::Call(game_d3d11_events.on_create_blend_state, device, desc);
   AddTargetsToBlendState(desc, {.target_slot = module_config->masks_only ? UINT32_MAX : module_config->layout.target_slot, .reactive_slot = module_config->GetReactiveSlot(), .repair_per_target_blend = module_config->repair_per_target_blend, .blend_alpha_blended_target = true});
}

void OnResourceDestroyed(ID3D11Device* device, const ID3D11Resource* resource)
{
   if (State* const state = GetState(device); state && state->constants.MayBeRegistered(ToHandle(resource)))
   {
      std::scoped_lock lock(state->destroyed_mutex);
      state->destroyed.push_back(ToHandle(resource));
      state->destroyed_pending.store(true, std::memory_order_release);
   }
   Game::Registry::Call(game_d3d11_events.on_resource_destroyed, device, resource);
}

// The binds are followed while inactive too, so the first motion vector frame finds them
void OnBindConstantBuffers(ID3D11DeviceContext* context, ShaderStage stage, UINT start, UINT count, ID3D11Buffer** buffers, UINT* first_constant, UINT* num_constants)
{
   // First: it may edit the buffers
   Game::Registry::Call(game_d3d11_events.on_bind_constant_buffers, context, stage, start, count, buffers, first_constant, num_constants);
   if (stage != ShaderStage::Vertex)
      return;
   State* const state = GetState(context);
   if (!state)
      return;
   const auto covers = [&](uint32_t slot) { return slot >= start && slot - start < count; };
   const Patch::Layout& layout = state->config->layout;
   const auto record = [&](uint32_t slot, GameConstantBuffer& bound) {
      const uint32_t i = slot - start;
      bound.buffer = buffers ? buffers[i] : nullptr;
      bound.range.reset();
      if (first_constant && num_constants)
         bound.range = {first_constant[i], num_constants[i]};
   };
   if (covers(layout.jitter_slot))
   {
      state->bound_states.jitter_bound = false;
      record(layout.jitter_slot, state->game_jitter_slot);
   }
   if (covers(layout.previous_slots[0].second))
   {
      state->bound_states.previous_bound = false;
      record(layout.previous_slots[0].second, state->game_previous_slot);
   }
   if (covers(layout.object_slot))
      state->bound_states.object_buffer = buffers ? buffers[layout.object_slot - start] : nullptr;
}

void OnBindBlendState(ID3D11DeviceContext* context, ID3D11BlendState* blend_state, const FLOAT blend_factor[4], UINT sample_mask)
{
   if (State* const state = GetState(context))
      state->bound_states.blend_state = blend_state;
   Game::Registry::Call(game_d3d11_events.on_bind_blend_state, context, blend_state, blend_factor, sample_mask);
}

void OnBindDepthStencilState(ID3D11DeviceContext* context, ID3D11DepthStencilState* depth_stencil_state, UINT stencil_ref)
{
   if (State* const state = GetState(context))
      state->bound_states.depth_stencil_state = depth_stencil_state;
   Game::Registry::Call(game_d3d11_events.on_bind_depth_stencil_state, context, depth_stencil_state, stencil_ref);
}

void OnBindVertexBuffers(ID3D11DeviceContext* context, UINT start, UINT count, ID3D11Buffer* const* buffers, const UINT* strides, const UINT* offsets)
{
   if (State* const state = GetState(context); state && start == 0 && count != 0)
   {
      state->bound_states.vertex_buffer = buffers ? buffers[0] : nullptr;
      state->bound_states.vertex_stride = strides ? strides[0] : 0;
      state->bound_states.vertex_offset = offsets ? offsets[0] : 0;
   }
   Game::Registry::Call(game_d3d11_events.on_bind_vertex_buffers, context, start, count, buffers, strides, offsets);
}

void OnBindIndexBuffer(ID3D11DeviceContext* context, ID3D11Buffer* buffer, DXGI_FORMAT format, UINT offset)
{
   if (State* const state = GetState(context))
   {
      state->bound_states.index_buffer = buffer;
      state->bound_states.index_offset = offset;
   }
   Game::Registry::Call(game_d3d11_events.on_bind_index_buffer, context, buffer, format, offset);
}

// The POSITION of the previous vertices
void OnInitInputLayout(ID3D11Device* device, std::span<const D3D11_INPUT_ELEMENT_DESC> elements, ID3D11InputLayout* layout)
{
   if (State* const state = GetState(device))
   {
      const auto position = std::ranges::find_if(elements, [&](const D3D11_INPUT_ELEMENT_DESC& element) {
         // An appended element's offset is known for its slot's first one only
         const bool known_offset = element.AlignedByteOffset != D3D11_APPEND_ALIGNED_ELEMENT || std::none_of(elements.data(), &element, [&](const D3D11_INPUT_ELEMENT_DESC& before) { return before.InputSlot == element.InputSlot; });
         return element.SemanticName && _stricmp(element.SemanticName, "POSITION") == 0 && element.SemanticIndex == 0 && element.InputSlotClass == D3D11_INPUT_PER_VERTEX_DATA && known_offset &&
            (element.Format == DXGI_FORMAT_R32G32B32_FLOAT || element.Format == DXGI_FORMAT_R32G32B32A32_FLOAT);
      });
      const std::unique_lock lock(state->mutex);
      // A destroyed layout's address comes back for a new one (UE3 creates layouts every frame)
      if (position == elements.end())
         state->input_positions.erase(layout);
      else
         state->input_positions.insert_or_assign(layout, InputPosition{.slot = position->InputSlot, .offset = position->AlignedByteOffset != D3D11_APPEND_ALIGNED_ELEMENT ? position->AlignedByteOffset : 0, .components = position->Format == DXGI_FORMAT_R32G32B32_FLOAT ? 3u : 4u});
   }
   Game::Registry::Call(game_d3d11_events.on_init_input_layout, device, elements, layout);
}

void OnInputLayoutDestroyed(ID3D11Device* device, const ID3D11InputLayout* layout)
{
   if (State* const state = GetState(device))
   {
      const std::unique_lock lock(state->mutex);
      state->input_positions.erase(layout);
   }
   Game::Registry::Call(game_d3d11_events.on_input_layout_destroyed, device, layout);
}

// Luma was turned off, maybe between two scene draws: no draw event runs until it's on again, and the frame's scene is over
void OnDrawWhileOff(ID3D11DeviceContext* context)
{
   if (State* const state = GetState(context))
   {
      RestoreGameBindings(*state);
      if (std::exchange(state->scene_open, false))
         state->scene_done = true;
      // No other event comes while off to release the masks
      if (state->config->masks_only)
         Trim(*state);
   }
   Game::Registry::Call(game_d3d11_events.on_draw_while_off, context);
}

void OnClearState(ID3D11DeviceContext* context)
{
   if (State* const state = GetState(context))
      ForgetBindings(*state);
   Game::Registry::Call(game_d3d11_events.on_clear_state, context);
}

bool OnExecuteCommandList(ID3D11DeviceContext* context, ID3D11CommandList* command_list, BOOL restore)
{
   if (Game::Registry::Call(game_d3d11_events.on_execute_command_list, context, command_list, restore))
      return true;
   if (State* const state = GetState(context); state && !restore)
      ForgetBindings(*state);
   return false;
}

// A tracked buffer mapped for a whole rewrite, remembered until its Unmap
void OnMap(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE& mapped)
{
   if (State* const state = GetState(context))
   {
      Trim(*state);
      ForgetDestroyed(*state);
      if (state->active && mapped.pData)
      {
         // A waiting copy's source discarded: its bytes are gone, so the stream isn't read next frame
         if (type == D3D11_MAP_WRITE_DISCARD && std::ranges::contains(state->vertex_copy_sources, resource))
         {
            state->stats.vertex_source_discards++;
            const size_t lost = std::erase_if(state->pending_vertex_copies, [&](const State::PendingVertexCopy& copy) { return copy.source.Get() == resource; });
            state->vertex_copies_lost |= lost != 0;
            state->stats.vertex_runs_lost += uint32_t(lost);
         }
         const ObjectConstants::Entry* const registered = state->constants.OnMap(ToHandle(resource), type, mapped);
         if (!registered && type != D3D11_MAP_READ)
            RecordVertexWrite(*state, resource);
         if (registered && !registered->mapped)
            state->stats.other_maps++;
      }
   }
   Game::Registry::Call(game_d3d11_events.on_map, context, resource, subresource, type, flags, mapped);
}

// A redirected Map writes its data to the buffer. Not gated on `active`: dgVoodoo presents from another thread, which can turn it off
// between the two. After the game's callback, which may edit what it mapped; a skipped Unmap still has to reach the buffer.
bool OnUnmap(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource)
{
   const bool skip = Game::Registry::Call(game_d3d11_events.on_unmap, context, resource, subresource);
   if (State* const state = GetState(context); state && state->constants.OnUnmap(ToHandle(resource)))
      state->stats.maps++;
   return skip;
}

bool OnUpdateSubresource(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, const D3D11_BOX* box, const void* data, UINT row_pitch, UINT depth_pitch,
   UINT copy_flags)
{
   if (Game::Registry::Call(game_d3d11_events.on_update_subresource, context, resource, subresource, box, data, row_pitch, depth_pitch, copy_flags))
      return true;
   State* const state = GetState(context);
   if (!state || !state->active || !data)
      return false;
   ForgetDestroyed(*state);
   if (const ObjectConstants::Entry* const entry = state->constants.Find(ToHandle(resource)))
   {
      const uint64_t offset = box ? box->left : 0;
      const uint64_t size = box ? (box->right > box->left ? box->right - box->left : 0) : entry->size;
      if (size != 0 && state->constants.OnUpdate(ToHandle(resource), data, offset, size))
         state->stats.updates++;
   }
   else
   {
      RecordVertexWrite(*state, resource);
   }
   return false;
}

// ---- Patched shaders ----

struct ShaderCode
{
   PatchSource source;
   bool from_file = false;
   std::span<const uint8_t> bytecode;
};

// The code a shader is patched from: its bytecode patch's (or for the pixel shaders the game says, its replacement file's), else the
// game's. Empty for a shader Luma didn't see created.
ShaderCode FindCode(State& state, uint32_t hash, bool vertex)
{
   ShaderCode code;
   if (const std::shared_ptr<Shaders::Store> store = Shaders::GetStore(state.device); store && Shaders::Variants::IsLoaded())
   {
      if (!vertex && state.config->patches_replacement && state.config->patches_replacement(hash))
      {
         code.source = Shaders::Variants::GetCompiledShader(*store, hash, Shaders::Variants::Source::File);
         code.from_file = code.source != nullptr;
      }
      if (!code.source)
         code.source = Shaders::Variants::GetCompiledShader(*store, hash, Shaders::Variants::Source::Patch);
   }
   if (code.source)
   {
      code.bytecode = code.source->bytecode;
      return code;
   }
   if (const Shaders::Database::Shader* const record = Shaders::Database::Find(hash); record && !record->bytecode.empty())
   {
      code.bytecode = record->bytecode;
      return code;
   }
   const std::shared_lock lock(state.mutex);
   if (const auto it = state.bytecode.find(hash); it != state.bytecode.end())
      code.bytecode = it->second;
   return code;
}

const char* GetName(PixelPatch patch)
{
   switch (patch)
   {
   case PixelPatch::MotionVectors: return "motion vectors";
   case PixelPatch::MaskAlpha: return "mask (alpha blended)";
   case PixelPatch::MaskAdditive: return "mask (additive)";
   case PixelPatch::MaskAdditiveOne: return "mask (ONE / ONE)";
   case PixelPatch::MaskPremultiplied: return "mask (premultiplied)";
   case PixelPatch::Blended: return "blended motion vectors";
   case PixelPatch::BlendedMask: return "blended motion vectors and mask";
   case PixelPatch::Game0: return "game patch 0";
   case PixelPatch::Game1: return "game patch 1";
   case PixelPatch::Game2: return "game patch 2";
   case PixelPatch::Game3: return "game patch 3";
   case PixelPatch::Count: break;
   }
   return "?";
}

// Every build logs the unexpected failures (bug reports). The expected refusals are a screen space vertex shader and a pixel shader
// without a clip offered to the coverage patch. Development also logs every patched shader. A patched shader's note (the coverage's
// "inward only") is in `error` too.
void LogPatch(std::string_view patch, uint32_t hash, bool patched, const std::string& error)
{
   const bool expected = error.starts_with("screen space") || error.starts_with("no clip");
   if (patched || expected)
      Log::Verbose("Motion vectors: {} 0x{:08X} {}{}{}", patch, hash, patched ? "patched" : "refused", error.empty() ? "" : ": ", error);
   else
      Log::Warning("Motion vectors: {} 0x{:08X} refused: {}", patch, hash, error);
}

std::vector<uint8_t> PatchPixel(const Config& config, PixelPatch patch, std::span<const uint8_t> code, std::string* error)
{
   const uint32_t reactive_slot = config.GetReactiveSlot();
   // The mask patches only read the slot the game's targets are below and the registers its inputs are below (past SM5's 32)
   const Patch::Layout masks_only_layout = {.object_slot = 0, .current_position_register = 32, .previous_position_register = 32, .target_slot = reactive_slot};
   const auto patch_reactive = [&](uint32_t slot, Patch::ReactiveMode mode) {
      return Patch::PatchPixelShaderReactive(code.data(), code.size(), config.masks_only ? masks_only_layout : config.layout, slot, mode, error, config.mask_targets_only);
   };
   switch (patch)
   {
   case PixelPatch::MotionVectors: return Patch::PatchPixelShader(code.data(), code.size(), config.layout, error, config.targets_only);
   case PixelPatch::MaskAlpha: return patch_reactive(reactive_slot, Patch::ReactiveMode::Alpha);
   case PixelPatch::MaskAdditive: return patch_reactive(reactive_slot, Patch::ReactiveMode::Additive);
   case PixelPatch::MaskAdditiveOne: return patch_reactive(reactive_slot, Patch::ReactiveMode::AdditiveOne);
   case PixelPatch::MaskPremultiplied: return patch_reactive(reactive_slot, Patch::ReactiveMode::Premultiplied);
   case PixelPatch::Blended: return patch_reactive(UINT32_MAX, Patch::ReactiveMode::AlphaMotionVectors);
   case PixelPatch::BlendedMask: return patch_reactive(reactive_slot, Patch::ReactiveMode::AlphaMotionVectors);
   default: break;
   }
   if (config.patch_pixel_shader)
      return config.patch_pixel_shader(patch, code.data(), code.size(), error);
   *error = "no game patch";
   return {};
}

// The cameras and the tie-break transform a vertex shader reads
void FindMatrices(const Config& config, std::span<const uint8_t> code, PatchedVertexShader& record)
{
   const uint32_t object_slot = config.layout.object_slot;
   const auto reads = [&](uint32_t row, bool relative_base = false) { return Dxbc::ReadsConstantRow(code.data(), code.size(), object_slot, row, relative_base); };
   const auto reads_matrix = [&](uint32_t row, uint32_t rows) {
      for (uint32_t i = 0; i < rows; i++)
      {
         if (!reads(row + i))
            return false;
      }
      return true;
   };
   // What SV_Position depends on, computed for the first kind that asks for it
   std::optional<Dxbc::PositionConstantDependencies> position;
   const auto feeds_position = [&](uint32_t row, uint32_t rows) {
      if (!position)
      {
         position.emplace();
         if (!Dxbc::GetPositionConstantDependencies(code.data(), code.size(), object_slot, &*position))
            position->rows.reset();
      }
      for (uint32_t i = 0; i < rows; i++)
      {
         if (row + i >= Dxbc::PositionConstantDependencies::MAX_ROWS || !position->rows.test(row + i))
            return false;
      }
      return true;
   };
   const auto take_camera = [&](const Camera& camera, bool frame_camera) {
      record.has_camera = true;
      record.camera_type = camera.type;
      record.camera_row_vectors = camera.row_vectors;
      record.camera_offset = camera.row * 16;
      record.projection_offset = HasTwoMatrices(camera.type) ? camera.projection_row * 16 : 0;
      record.camera_size = camera.camera_rows * 16;
      record.camera_end = (std::max)(record.camera_offset, record.projection_offset) + record.camera_size;
      record.frame_camera = frame_camera;
   };
   const auto take_tie_break = [&](const TieBreakRow& tie_break) {
      record.translation_offset = tie_break.row * 16;
      record.row_vector_transform = tie_break.row_vectors;
   };
   // The game's own rows for this shader, else the first kinds in its order the shader reads
   Camera found_camera;
   TieBreakRow found_tie_break;
   if (config.find_shader_matrices && config.find_shader_matrices(code.data(), code.size(), &found_camera, &found_tie_break))
   {
      const Camera& frame = config.frame_camera;
      const bool same_kind = found_camera.type == CameraType::ViewProjection && frame.type == CameraType::ViewProjection && found_camera.row_vectors == frame.row_vectors && found_camera.camera_rows == frame.camera_rows;
      if (found_camera.row != 0)
         take_camera(found_camera, found_camera == frame || same_kind);
      take_tie_break(found_tie_break);
   }
   else
   {
      for (const Camera& camera : config.cameras)
      {
         const bool two_matrices = HasTwoMatrices(camera.type);
         if (!reads_matrix(camera.row, camera.rows_read) || (two_matrices && !reads_matrix(camera.projection_row, camera.rows_read)))
            continue;
         if (camera.position_rows && (!feeds_position(camera.row, camera.rows_read) || (two_matrices && !feeds_position(camera.projection_row, camera.rows_read)) || (camera.also_position_row != UINT32_MAX && !feeds_position(camera.also_position_row, 1))))
            continue;
         take_camera(camera, camera == config.frame_camera);
         break;
      }
      // The first row the shader reads (a bone palette's first bone indexed relatively, a world matrix)
      for (const TieBreakRow& tie_break : config.tie_break_rows)
      {
         if (!reads(tie_break.row, tie_break.relative))
            continue;
         take_tie_break(tie_break);
         break;
      }
   }
   record.reads_pre_view_translation = config.pre_view_translation_row != Patch::Layout::NO_ROW && record.frame_camera && reads(config.pre_view_translation_row);
}

// A record that's current: its source is still the shader's. Marks it so, for the next publication of variants.
template <typename Record>
bool IsCurrent(State& state, Record& record, uint32_t hash, bool vertex, uint64_t generation)
{
   if (record.generation == generation)
      return true;
   if (FindCode(state, hash, vertex).source != record.source)
      return false;
   record.generation = generation;
   return true;
}

// The maps' nodes are never erased, and only the draws' thread changes them: a reference stays valid
const PatchedVertexShader& GetPatchedVertexShader(State& state, uint32_t hash, const Patch::PreviousVertices* previous_vertices = nullptr)
{
   uint64_t key = hash;
   // A previous vertices variant by its vertex layout (the low bit set)
   if (previous_vertices)
      key |= (1ull | uint64_t(previous_vertices->stride) << 1 | uint64_t(previous_vertices->offset) << 13 | uint64_t(previous_vertices->components == 4) << 25 | uint64_t(previous_vertices->per_draw_base) << 26) << 32;
   const uint64_t generation = Shaders::Variants::GetAnyGeneration();
   if (const auto it = state.vertex_shaders.find(key); it != state.vertex_shaders.end() && IsCurrent(state, it->second, hash, true, generation))
      return it->second;
   const Config& config = *state.config;
   const ShaderCode code = FindCode(state, hash, true);
   PatchedVertexShader record = {.source = code.source, .generation = generation};
   std::string error;
   if (code.bytecode.empty())
   {
      error = "no bytecode";
   }
   else if (const std::vector<uint8_t> patched = Patch::PatchVertexShader(code.bytecode.data(), code.bytecode.size(), config.layout, &error, &record.reads_resources, previous_vertices); !patched.empty())
   {
      record.read_size = Dxbc::ConstantBufferBytes(code.bytecode.data(), code.bytecode.size(), config.layout.object_slot);
      FindMatrices(config, code.bytecode, record);
      if (const HRESULT result = state.device->CreateVertexShader(patched.data(), patched.size(), nullptr, &record.shader); FAILED(result))
         error = std::format("create 0x{:08X}", uint32_t(result));
   }
   LogPatch(previous_vertices ? "VS (previous vertices)" : "VS", hash, record.shader != nullptr, error);
   record.refusal = std::move(error);
   const std::unique_lock lock(state.mutex);
   return state.vertex_shaders.insert_or_assign(key, std::move(record)).first->second;
}

const PatchedPixelShader& GetPatchedPixelRecord(State& state, uint32_t hash, PixelPatch patch)
{
   auto& shaders = state.pixel_shaders[size_t(patch)];
   const uint64_t generation = Shaders::Variants::GetAnyGeneration();
   if (const auto it = shaders.find(hash); it != shaders.end() && IsCurrent(state, it->second, hash, false, generation))
      return it->second;
   const ShaderCode code = FindCode(state, hash, false);
   PatchedPixelShader record = {.source = code.source, .generation = generation, .from_file = code.from_file};
   std::string error;
   if (code.bytecode.empty())
   {
      error = "no bytecode";
   }
   else if (const std::vector<uint8_t> patched = PatchPixel(*state.config, patch, code.bytecode, &error); !patched.empty())
   {
      if (const HRESULT result = state.device->CreatePixelShader(patched.data(), patched.size(), nullptr, &record.shader); FAILED(result))
         error = std::format("create 0x{:08X}", uint32_t(result));
   }
   LogPatch(GetName(patch), hash, record.shader != nullptr, error);
   record.refusal = std::move(error);
   const std::unique_lock lock(state.mutex);
   return shaders.insert_or_assign(hash, std::move(record)).first->second;
}

// The last draws' shaders are looked up again when any shader variant changed: theirs may be patched from another source now
void RefreshLookups(State& state)
{
   const uint64_t generation = Shaders::Variants::GetAnyGeneration();
   if (generation == state.lookup_generation)
      return;
   state.lookup_generation = generation;
   state.last_vertex_shader = nullptr;
   state.last_pixel_shader = nullptr;
   state.last_blended_pixel_shader = nullptr;
}

// The bound vertex shader's patched version, looked up again only when the game's shader changes
const PatchedVertexShader& GetLastVertexShader(State& state, uint32_t hash)
{
   if (hash != state.last_vertex_shader_hash || !state.last_vertex_shader)
   {
      state.last_vertex_shader = &GetPatchedVertexShader(state, hash);
      state.last_vertex_shader_hash = hash;
   }
   return *state.last_vertex_shader;
}

// Likewise: nearly every material draw of some games blends, so the blended ones have their own
const PatchedPixelShader& GetLastPixelShader(State& state, uint32_t hash, bool blended)
{
   uint32_t& last_hash = blended ? state.last_blended_pixel_shader_hash : state.last_pixel_shader_hash;
   const PatchedPixelShader*& last = blended ? state.last_blended_pixel_shader : state.last_pixel_shader;
   if (hash != last_hash || !last)
   {
      last = &GetPatchedPixelRecord(state, hash, blended ? PixelPatch::Blended : PixelPatch::MotionVectors);
      last_hash = hash;
   }
   return *last;
}

// ---- Draws ----

// Classifies the bound blend state (cached in `blend_state`): `blend_opaque` for the motion vectors (additive lights, decals and
// translucents keep the motion vectors of what's behind them, and so do colorless draws: the occlusion query bounding boxes), and
// `reactive_blend`
void ClassifyBoundBlend(State& state)
{
   ID3D11BlendState* const blend_state = state.bound_states.blend_state;
   if (blend_state == state.blend_state.Get())
      return;
   D3D11_BLEND_DESC desc = CD3D11_BLEND_DESC(D3D11_DEFAULT);
   if (blend_state)
      blend_state->GetDesc(&desc);
   const D3D11_RENDER_TARGET_BLEND_DESC& rt0 = desc.RenderTarget[0];
   const bool add = rt0.BlendOp == D3D11_BLEND_OP_ADD;
   state.blend_opaque = rt0.RenderTargetWriteMask != 0 && (!rt0.BlendEnable || (rt0.SrcBlend == D3D11_BLEND_ONE && rt0.DestBlend == D3D11_BLEND_ZERO && add));
   if (!rt0.BlendEnable || rt0.SrcBlend != D3D11_BLEND_SRC_ALPHA)
      state.reactive_blend = ReactiveBlend::None;
   else
      state.reactive_blend = rt0.DestBlend == D3D11_BLEND_ONE ? ReactiveBlend::Additive : ReactiveBlend::Alpha;
   // Exactly the states whose motion vector target AddTargetsToBlendState blends (`blend_alpha_blended_target`)
   state.alpha_blended = rt0.BlendEnable && rt0.SrcBlend == D3D11_BLEND_SRC_ALPHA && rt0.DestBlend == D3D11_BLEND_INV_SRC_ALPHA && add;
   state.additive_one = rt0.BlendEnable && rt0.SrcBlend == D3D11_BLEND_ONE && rt0.DestBlend == D3D11_BLEND_ONE && add;
   state.blend_desc = rt0;
   state.blend_state = blend_state;
}

// Config::masks_only: the mask of the draws with a blend state. None for opaque ones, ONE / ONE lights and those writing no color.
PixelPatch GetBlendMaskPatch(ID3D11BlendState* blend_state)
{
   if (!blend_state)
      return PixelPatch::Count;
   D3D11_BLEND_DESC desc;
   blend_state->GetDesc(&desc);
   const D3D11_RENDER_TARGET_BLEND_DESC& rt0 = desc.RenderTarget[0];
   if (rt0.RenderTargetWriteMask == 0 || !rt0.BlendEnable || rt0.BlendOp != D3D11_BLEND_OP_ADD)
      return PixelPatch::Count;
   if (rt0.SrcBlend == D3D11_BLEND_SRC_ALPHA && rt0.DestBlend == D3D11_BLEND_INV_SRC_ALPHA)
      return PixelPatch::MaskAlpha;
   if (rt0.SrcBlend == D3D11_BLEND_SRC_ALPHA && rt0.DestBlend == D3D11_BLEND_ONE)
      return PixelPatch::MaskAdditive;
   if (rt0.SrcBlend == D3D11_BLEND_ONE && rt0.DestBlend == D3D11_BLEND_INV_SRC_ALPHA)
      return PixelPatch::MaskPremultiplied;
   return PixelPatch::Count;
}

void ResetBlendClass(State& state)
{
   state.mask_patch = PixelPatch::Count;
   state.blend_state.Reset();
   state.blend_desc = CD3D11_BLEND_DESC(D3D11_DEFAULT).RenderTarget[0];
   state.blend_opaque = true;
   state.alpha_blended = false;
   state.reactive_blend = ReactiveBlend::None;
   state.additive_one = false;
}

Targets GetTargets(const State& state)
{
   std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> views = {};
   Targets targets;
   state.context->OMGetRenderTargets(UINT(views.size()), views.data(), &targets.dsv);
   for (size_t slot = 0; slot < views.size(); slot++)
      targets.rtvs[slot].Attach(views[slot]);
   return targets;
}

// The bound targets with another motion vector and mask target (null: none)
void SetTargets(State& state, Targets& targets, ID3D11RenderTargetView* motion_vectors, ID3D11RenderTargetView* mask)
{
   targets.rtvs[state.config->layout.target_slot] = motion_vectors;
   targets.rtvs[state.config->GetReactiveSlot()] = mask;
   std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> views;
   std::ranges::transform(targets.rtvs, views.begin(), [](const ComPtr<ID3D11RenderTargetView>& view) { return view.Get(); });
   state.context->OMSetRenderTargets(UINT(views.size()), views.data(), targets.dsv.Get());
}

void RestoreConstantBuffer(const State& state, uint32_t slot, const GameConstantBuffer& game)
{
   ID3D11Buffer* const buffer = game.buffer.Get();
   ComPtr<ID3D11DeviceContext1> context1;
   if (game.range && SUCCEEDED(state.context->QueryInterface(IID_PPV_ARGS(&context1))))
      context1->VSSetConstantBuffers1(slot, 1, &buffer, game.range->data(), game.range->data() + 1);
   else
      state.context->VSSetConstantBuffers(slot, 1, &buffer);
}

// An alpha blending state blends the motion vector target by the alpha written there: a draw that doesn't write it must not have it
// bound
void UnbindBlendedTarget(State& state, Targets& targets)
{
   const uint32_t target_slot = state.config->layout.target_slot;
   if (!targets.rtvs[target_slot] || targets.rtvs[target_slot] != state.rtv)
      return;
   ClassifyBoundBlend(state);
   if (state.alpha_blended)
      SetTargets(state, targets, nullptr, targets.rtvs[state.config->GetReactiveSlot()].Get());
}

// The jitter buffer, bound once per scene (no game shader reads its slot; a game bind over it resets `jitter_bound`)
void BindJitter(State& state)
{
   if (std::exchange(state.bound_states.jitter_bound, true))
      return;
   state.context->VSSetConstantBuffers(state.config->layout.jitter_slot, 1, state.jitter_buffer.GetAddressOf());
}

// What the next frame keeps of a draw's constants: only the bytes its vertex shader reads (at least its camera and tie-break
// transform), copied from the buffer's latest upload. A draw reading all of it (skinned) shares the entry's one copy. Null if the
// upload doesn't hold the camera yet.
ConstantsCopy SnapshotConstants(State& state, ObjectConstants::Entry& entry, const PatchedVertexShader& vertex_shader)
{
   if (entry.latest.size() < vertex_shader.camera_end)
      return nullptr;
   const size_t transform_size = vertex_shader.row_vector_transform ? size_t(CAMERA_SIZE) : sizeof(ObjectTransform);
   const size_t transform_end = vertex_shader.translation_offset != 0 ? vertex_shader.translation_offset + transform_size : 0;
   // A world view shader's world is rebuilt with the frame camera's view, from the same constants
   const size_t view_end = vertex_shader.camera_type == CameraType::WorldViewAndProjection ? GetCameraEnd(state.config->frame_camera) : 0;
   ConstantsCopy copy = state.constants.Snapshot(entry, vertex_shader.read_size, (std::max)({size_t(vertex_shader.camera_end), transform_end, view_end}));
   // A buffer smaller than the shader's declared one
   return copy && copy->size() < transform_end ? nullptr : copy;
}

// A scene draw's constant buffer, tracked from its first draw, and its entry (null without an upload holding the draw's camera). The
// frame's camera and the reprojection are taken here, at the first scene draw of the `frame_camera` kind: the prepass and the base
// passes share the camera, and the prepass' draws reach here only once they are jittered (after the upscaler's first frame, which
// needs this camera for its fill).
ObjectConstants::Entry* ReadSceneDrawConstants(State& state, const PatchedVertexShader& vertex_shader)
{
   if (!state.bound_states.object_buffer)
      return nullptr;
   ForgetDestroyed(state);
   ObjectConstants::Entry& entry = state.constants.Register(state.bound_states.object_buffer);
   // An upload from before the hooks paused is stale (the draw stays uncopied until the next one)
   if (const auto* const latest = state.constants.Latest(entry); !latest || latest->size() < vertex_shader.camera_end)
      return nullptr;
   // A world view and projection shader takes it too when the frame camera is a view and projection: its draw holds the view in its
   // constants as well, and the statics' prepass draws may come before the first skinned one
   const Camera& frame_camera = state.config->frame_camera;
   const bool world_view_takes_it = frame_camera.type == CameraType::ViewAndProjection && vertex_shader.camera_type == CameraType::WorldViewAndProjection && vertex_shader.projection_offset == frame_camera.projection_row * 16;
   if (state.camera || (!vertex_shader.frame_camera && !world_view_takes_it))
      return &entry;
   ConstantsCopy camera = SnapshotConstants(state, entry, vertex_shader);
   // A `find_shader_matrices` camera at another row: a copy with its rows at the frame camera's, which every reader of `camera` expects.
   // It allocates on the draw path, at most once a frame.
   const UINT frame_offset = frame_camera.row * 16;
   if (camera && frame_camera.type == CameraType::ViewProjection && vertex_shader.camera_offset != frame_offset)
   {
      auto moved = std::make_shared<std::vector<uint8_t>>((std::max)(camera->size(), size_t(frame_offset + vertex_shader.camera_size)));
      std::ranges::copy(*camera, moved->begin());
      std::memcpy(moved->data() + frame_offset, camera->data() + vertex_shader.camera_offset, vertex_shader.camera_size);
      camera = std::move(moved);
   }
   SetFrameCamera(state, std::move(camera));
   return &entry;
}

// The bound draw writes depth and the game keeps such blended draws out of the reactive mask
bool IsDepthWritingBlendUnmasked(State& state)
{
   return state.config->unmasked_depth_writes && state.bound_states.DepthWritten();
}

bool RefuseDraw(State& state, Reject reason)
{
   state.stats.rejected[size_t(reason)]++;
   return false;
}

// After any of them was created or released: names them, and lists them for GetSnapshots
void RecordTextures([[maybe_unused]] State& state)
{
#if DEVELOPMENT
   const std::pair<std::string_view, ID3D11Texture2D*> textures[] = {
      {"mv_motion_vectors", state.texture.Get()},
      {"mv_device_depth", state.device_depth.Get()},
      {"mv_mask_draws", state.reactive_target.Get()},
      {"mv_reactive", state.reactive.Get()},
      {"mv_transparency", state.transparency.Get()},
      {"mv_reactive_previous", state.reactive_previous.Get()},
   };
   std::vector<TextureRecord> records;
   for (const auto& [name, texture] : textures)
   {
      if (!texture)
         continue;
      texture->SetPrivateData(WKPDID_D3DDebugObjectName, UINT(name.size()), name.data());
      D3D11_TEXTURE2D_DESC desc;
      texture->GetDesc(&desc);
      records.push_back({.name = std::string(name), .resource = texture, .size = {desc.Width, desc.Height}, .format = desc.Format});
   }
   const std::unique_lock lock(state.mutex);
   state.texture_records = std::move(records);
#endif
}

bool CreateMotionVectorTargets(State& state, uint2 size)
{
   ReleaseMotionVectorTargets(state);
   // R16G16_FLOAT: FSR keeps 16 bits internally; the error is under 0.1% of the motion (BL GOTY)
   constexpr DXGI_FORMAT FORMAT = DXGI_FORMAT_R16G16_FLOAT;
   // The fill reads the target back through its UAV
   D3D11_FEATURE_DATA_FORMAT_SUPPORT2 support = {FORMAT};
   const bool typed_uav_load = SUCCEEDED(state.device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &support, sizeof(support))) && (support.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0;
   const CD3D11_TEXTURE2D_DESC desc(FORMAT, size.x, size.y, 1, 1, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | (typed_uav_load ? D3D11_BIND_UNORDERED_ACCESS : 0u));
   if (FAILED(state.device->CreateTexture2D(&desc, nullptr, &state.texture)) || FAILED(state.device->CreateRenderTargetView(state.texture.Get(), nullptr, &state.rtv)))
   {
      state.texture.Reset();
      return false;
   }
   if (typed_uav_load)
      state.device->CreateUnorderedAccessView(state.texture.Get(), nullptr, &state.uav);
   state.device->CreateShaderResourceView(state.texture.Get(), nullptr, &state.srv);
   const CD3D11_TEXTURE2D_DESC depth_desc(DXGI_FORMAT_R32_FLOAT, size.x, size.y, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
   if (SUCCEEDED(state.device->CreateTexture2D(&depth_desc, nullptr, &state.device_depth)))
      state.device->CreateUnorderedAccessView(state.device_depth.Get(), nullptr, &state.device_depth_uav);
   RecordTextures(state);
   state.frame_ended = true;
   return true;
}

// The scene's color and depth: checked, and the motion vector target built for them. Refused ones are remembered until the next scene.
bool AcceptTargets(State& state, const Targets& targets)
{
   const Config& config = *state.config;
   ID3D11RenderTargetView* const rtv = targets.rtvs[0].Get();
   ID3D11DepthStencilView* const dsv = targets.dsv.Get();
   const bool known_color = rtv == state.scene_rtv.Get() || (config.second_scene_color && rtv == state.second_scene_rtv.Get());
   if (known_color && dsv == state.accepted_dsv)
      return true;
   if (rtv == state.refused_rtv && dsv == state.refused_dsv)
      return RefuseDraw(state, state.refused_reason);
   const auto refuse = [&](Reject reason) {
      state.refused_rtv = rtv;
      state.refused_dsv = dsv;
      state.refused_reason = reason;
      return RefuseDraw(state, reason);
   };
   ComPtr<ID3D11Resource> depth;
   dsv->GetResource(&depth);
   ComPtr<ID3D11Resource> color;
   rtv->GetResource(&color);
   const bool second = state.scene_color && color != state.scene_color;
   if (depth != state.depth || !color)
      return refuse(Reject::OtherDepthColor);
   if (second && (!config.second_scene_color || (!config.latest_second_scene_color && state.second_scene_color && color != state.second_scene_color)))
      return refuse(Reject::OtherDepthColor);
   D3D11_RENDER_TARGET_VIEW_DESC view_desc;
   rtv->GetDesc(&view_desc);
   D3D11_TEXTURE2D_DESC color_desc = {};
   if (ComPtr<ID3D11Texture2D> color_texture; SUCCEEDED(color.As(&color_texture)))
      color_texture->GetDesc(&color_desc);
   if (!config.accept_scene_color(view_desc, color_desc))
      return refuse(Reject::Format);
   const uint2 size = {color_desc.Width, color_desc.Height};
   if (size != state.scene_size)
      return refuse(Reject::Size);
   D3D11_TEXTURE2D_DESC desc = {};
   if (state.texture)
      state.texture->GetDesc(&desc);
   if ((desc.Width != size.x || desc.Height != size.y) && !CreateMotionVectorTargets(state, size))
      return refuse(Reject::Create);
   if (second)
   {
      state.second_scene_color = color;
      state.second_scene_rtv = rtv;
   }
   else
   {
      state.scene_color = color;
      state.scene_rtv = rtv;
   }
   state.accepted_dsv = dsv;
   return true;
}

void CreateReactiveTarget(State& state, uint2 size)
{
   const CD3D11_TEXTURE2D_DESC desc(DXGI_FORMAT_R8G8_UNORM, size.x, size.y, 1, 1, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
   if (SUCCEEDED(state.device->CreateTexture2D(&desc, nullptr, &state.reactive_target)) && SUCCEEDED(state.device->CreateRenderTargetView(state.reactive_target.Get(), nullptr, &state.reactive_target_rtv)))
      state.device->CreateShaderResourceView(state.reactive_target.Get(), nullptr, &state.reactive_target_srv);
   RecordTextures(state);
}

void ClearReactiveTarget(State& state)
{
   constexpr FLOAT ZERO[4] = {};
   if (state.reactive_target_rtv)
      state.context->ClearRenderTargetView(state.reactive_target_rtv.Get(), ZERO);
}

// The frame's first motion vector draw: the targets it and the next ones write, from their clear values
void StartFrame(State& state, const DeviceData& device_data)
{
   const Config& config = *state.config;
   state.markers_filled = false;
   state.fill_pending = state.uav && state.device_depth_uav && config.can_fill && config.can_fill(device_data);
   // The fill's marker: the largest float16 (a larger clear value is stored as it in R16G16_FLOAT)
   const FLOAT clear_value = state.fill_pending ? 65504.f : 0.f;
   const FLOAT clear[4] = {clear_value, clear_value, 0.f, 0.f};
   state.context->ClearRenderTargetView(state.rtv.Get(), clear);
   if (config.reactive_mask_used && config.reactive_mask_used(device_data))
   {
      state.reactive_frame = state.frame;
      if (!state.reactive_target)
         CreateReactiveTarget(state, state.scene_size);
   }
   ClearReactiveTarget(state);
}

struct DrawArguments
{
   bool indexed = false;
   uint32_t index_count = 0;
   uint32_t first_index = 0;
   int32_t base_vertex = 0;
   uint32_t vertex_count = 0; // 0 for the indexed and indirect draws
   uint32_t first_vertex = 0;
};

DrawArguments GetArguments(const Game::D3D11::DrawCall& draw)
{
   using Function = Hooks::D3D11::Function;
   DrawArguments arguments;
   arguments.indexed = draw.function == Function::DrawIndexed || draw.function == Function::DrawIndexedInstanced || draw.function == Function::DrawIndexedInstancedIndirect;
   if (arguments.indexed)
   {
      arguments.index_count = draw.vertex_or_index_count;
      arguments.first_index = draw.start_vertex_or_index;
      arguments.base_vertex = draw.base_vertex;
   }
   else
   {
      arguments.vertex_count = draw.vertex_or_index_count;
      arguments.first_vertex = draw.start_vertex_or_index;
   }
   return arguments;
}

struct ShaderHashes
{
   uint32_t vertex = 0;
   uint32_t pixel = 0;
};

// The draw key: same mesh, same shaders, no instance count
uint64_t GetDrawKey(const State& state, ShaderHashes hashes, const DrawArguments& arguments, bool cpu_vertices)
{
   uint64_t key = 0;
   const auto combine = [&](std::initializer_list<uint64_t> values) {
      for (const uint64_t value : values)
         key = CombineHash(key, value);
   };
   combine({hashes.vertex, hashes.pixel, arguments.index_count, arguments.vertex_count});
   if (state.config->streamed_vertices)
      return key;
   const BoundStates& bound = state.bound_states;
   combine({cpu_vertices ? 0 : ToHandle(bound.vertex_buffer), bound.vertex_offset, ToHandle(bound.index_buffer), bound.index_offset, arguments.first_index, uint32_t(arguments.base_vertex), arguments.first_vertex});
   return key;
}

// A world view projection tie-break is the product, which moves with the camera: replaced by its world part (product = world x frame
// camera, row vectors; the world's last column is 0, 0, 0, 1), so a camera-only change leaves it equal and the exact matches (draw
// order, exact index) hit while the camera moves. Snapped, translation to 1 world unit and the axes to 1/64: the game's float products
// leave up to 0.016 units in the translation and 2e-6 in the axes (simulated, camera and objects up to 5e4 units from the origin), far
// under the grids, which still tell apart rotations a degree apart; a value on a grid edge (under 1 % of objects per camera move there)
// only falls back to the nearest scan.
void SolveWorldPart(State& state, const PatchedVertexShader& vertex_shader, const ConstantsCopy& constants, ObjectTransform& transform)
{
   if (!state.world_solve || state.world_solve->camera != state.camera || vertex_shader.camera_type != CameraType::WorldViewProjection || vertex_shader.translation_offset != vertex_shader.camera_offset)
      return;
   if (state.solved_constants == constants && state.solved_vertex_shader == &vertex_shader)
   {
      transform = state.solved_transform;
      return;
   }
   const State::WorldSolve& solve = *state.world_solve;
   Matrix44D product = ReadMatrix(*constants, vertex_shader.camera_offset);
   if (!vertex_shader.camera_row_vectors)
      product = product.GetTransposed();
   for (size_t row = 0; row < 4; row++)
   {
      const double homogeneous = row == 3 ? 1.0 : 0.0;
      const double steps_per_unit = row == 3 ? 1.0 : 64.0;
      std::array<double, 3> axes_part;
      for (size_t k = 0; k < 3; k++)
         axes_part[k] = product.m[row * 4 + State::WorldSolve::CLIP_COLUMNS[k]] - homogeneous * solve.translation[k];
      for (size_t column = 0; column < 3; column++)
      {
         double world = 0.0;
         for (size_t k = 0; k < 3; k++)
            world += axes_part[k] * solve.inverse_axes.m[k * 4 + column];
         // The tie-break's layout: a row vector matrix' rows, else the transpose's first three rows
         transform[vertex_shader.row_vector_transform ? row * 3 + column : column * 4 + row] = float(std::round(world * steps_per_unit) / steps_per_unit);
      }
   }
   state.solved_constants = constants;
   state.solved_vertex_shader = &vertex_shader;
   state.solved_transform = transform;
}

// The tie-break between the objects sharing a key (props, characters), from the draw's constants. None for the effects without a world
// matrix: their draws keep their own constants with last frame's camera (static).
std::optional<ObjectTransform> ReadTransform(State& state, const PatchedVertexShader& vertex_shader, const ConstantsCopy& constants)
{
   ObjectTransform transform = {};
   if (vertex_shader.row_vector_transform)
   {
      transform = ReadRowVectorTransform(constants->data() + vertex_shader.translation_offset);
   }
   else if (vertex_shader.translation_offset != 0)
   {
      std::memcpy(transform.data(), constants->data() + vertex_shader.translation_offset, sizeof(transform));
   }
   else
   {
      // A world view shader's object (the statics, which still move: platforms, doors) has no world matrix row: its world is
      // inverse(view) * world view, the view from the frame camera's rows of the same draw
      const Camera& frame_camera = state.config->frame_camera;
      if (frame_camera.type != CameraType::ViewAndProjection || vertex_shader.camera_type != CameraType::WorldViewAndProjection || constants->size() < GetCameraEnd(frame_camera))
         return std::nullopt;
      const Matrix44D world = ReadAffineMatrix(*constants, frame_camera.row * 16).GetInverted() * ReadAffineMatrix(*constants, vertex_shader.camera_offset);
      std::ranges::transform(world.m.begin(), world.m.begin() + transform.size(), transform.begin(), [](double value) { return float(value); });
   }
   if (state.config->streamed_vertices)
      SolveWorldPart(state, vertex_shader, constants, transform);
   return transform;
}

// Drawn with the frame's camera (a world view projection shader's can't be told without the game)
bool IsDrawnWithFrameCamera(const State& state, const PatchedVertexShader& vertex_shader, const std::vector<uint8_t>& constants)
{
   if (!state.camera)
      return false;
   const Camera& frame_camera = state.config->frame_camera;
   const auto same_rows = [&](UINT offset) { return std::memcmp(constants.data() + offset, state.camera->data() + offset, CAMERA_SIZE) == 0; };
   switch (vertex_shader.camera_type)
   {
   case CameraType::ViewProjection:
      // The frame camera's rows are at its own row in `camera` (see ReadSceneDrawConstants), at the shader's own in its constants
      if (!vertex_shader.frame_camera)
         return false;
      if (state.config->drawn_with_frame_camera)
         return state.config->drawn_with_frame_camera(constants, vertex_shader, *state.camera);
      return std::memcmp(constants.data() + vertex_shader.camera_offset, state.camera->data() + frame_camera.row * 16, vertex_shader.camera_size) == 0;
   case CameraType::WorldViewProjection:
      return !state.config->drawn_with_frame_camera || state.config->drawn_with_frame_camera(constants, vertex_shader, *state.camera);
   case CameraType::ViewAndProjection:
      return vertex_shader.frame_camera && same_rows(vertex_shader.camera_offset) && same_rows(vertex_shader.projection_offset);
   case CameraType::WorldViewAndProjection:
      // Its world view is rebuilt from the frame camera's view: the frame camera has one, and the projection is its
      return frame_camera.type == CameraType::ViewAndProjection && vertex_shader.projection_offset == frame_camera.projection_row * 16 && same_rows(vertex_shader.projection_offset);
   }
   return false;
}

// The frame's PreViewTranslation, from the first frame camera draw reading it, and the tie-break of a translated world's draw. It moves
// with the camera: matched in world space (the exact paths need equal transforms), minus the frame's PreViewTranslation (until a draw
// reads it, last frame's moved by last frame's change), snapped to a quarter unit: "float(world + PVT) - PVT" keeps a rounding of up to
// an ulp of the PVT, which differs between frames. A transform that isn't a world matrix (UE3 decals' "DecalMatrix") gets a meaningless
// but harmless offset.
void ApplyPreViewTranslation(State& state, const PatchedVertexShader& vertex_shader, const std::vector<uint8_t>& constants, ObjectTransform& transform)
{
   const size_t offset = size_t(state.config->pre_view_translation_row) * 16;
   if (vertex_shader.reads_pre_view_translation && !state.pre_view_translation && constants.size() >= offset + 3 * sizeof(float))
   {
      std::array<float, 3> translation;
      std::memcpy(translation.data(), constants.data() + offset, sizeof(translation));
      state.pre_view_translation = translation;
      if (state.previous_pre_view_translation)
      {
         for (size_t i = 0; i < translation.size(); i++)
            state.pre_view_translation_delta[i] = double((*state.previous_pre_view_translation)[i]) - translation[i];
         UpdateReprojection(state);
      }
   }
   if (!vertex_shader.row_vector_transform || (!state.pre_view_translation && !state.previous_pre_view_translation))
      return;
   for (size_t i = 0; i < 3; i++)
   {
      const double translation = state.pre_view_translation ? double((*state.pre_view_translation)[i]) : double((*state.previous_pre_view_translation)[i]) - state.pre_view_translation_delta[i];
      transform[9 + i] = float(std::round((double(transform[9 + i]) - translation) * 4.0) * 0.25);
   }
}

// A draw's own constants with last frame's camera (camera motion only). A view projection takes the previous one; a world view
// projection (a static object's) previous * inverse(current) * itself; a view and a projection take the previous ones; a world view
// takes previous view * inverse(current view) * itself, and the previous projection.
const std::vector<uint8_t>& MakeCameraOnlyConstants(State& state, const PatchedVertexShader& vertex_shader, const std::vector<uint8_t>& constants)
{
   const Camera& frame_camera = state.config->frame_camera;
   std::vector<uint8_t>& result = state.camera_only_copy;
   result.assign(constants.begin(), constants.end());
   const auto take_previous = [&](UINT offset) { std::memcpy(result.data() + offset, state.previous_camera->data() + offset, CAMERA_SIZE); };
   switch (vertex_shader.camera_type)
   {
   case CameraType::ViewProjection:
      std::memcpy(result.data() + vertex_shader.camera_offset, state.previous_camera->data() + frame_camera.row * 16, vertex_shader.camera_size);
      if (state.config->pre_view_translation_row != Patch::Layout::NO_ROW)
      {
         // Its vertices are in this frame's translated world (world matrices, instanced view translations and the PreViewTranslation row
         // as drawn): previous clip = (translated + previous PVT - PVT) * previous view projection, so the translation row gains the
         // delta times the first three rows
         Matrix44D view_projection = ReadMatrix(result, vertex_shader.camera_offset);
         for (size_t column = 0; column < 4; column++)
         {
            for (size_t row = 0; row < 3; row++)
               view_projection.m[12 + column] += state.pre_view_translation_delta[row] * view_projection.m[row * 4 + column];
         }
         WriteMatrix(result, vertex_shader.camera_offset, view_projection);
      }
      break;
   case CameraType::WorldViewProjection:
   {
      // Row vectors: clip = position * matrix, so the previous clip is clip * transpose(reprojection)
      const Matrix44D matrix = ReadMatrix(constants, vertex_shader.camera_offset);
      WriteMatrix(result, vertex_shader.camera_offset, vertex_shader.camera_row_vectors ? matrix * state.reprojection.GetTransposed() : state.reprojection * matrix);
      break;
   }
   case CameraType::ViewAndProjection:
      take_previous(vertex_shader.camera_offset);
      take_previous(vertex_shader.projection_offset);
      break;
   case CameraType::WorldViewAndProjection:
   {
      const Matrix44D current_view = ReadAffineMatrix(*state.camera, frame_camera.row * 16);
      const Matrix44D previous_view = ReadAffineMatrix(*state.previous_camera, frame_camera.row * 16);
      WriteMatrix(result, vertex_shader.camera_offset, previous_view * current_view.GetInverted() * ReadAffineMatrix(constants, vertex_shader.camera_offset));
      take_previous(vertex_shader.projection_offset);
      break;
   }
   }
   return result;
}

// What a motion vector draw binds past the game's, as its constants and last frame's objects give it
struct PreviousDraw
{
   // The previous frame's constants. None (no CPU copy yet, another camera): the current ones (zero motion).
   const std::vector<uint8_t>* upload = nullptr;
   const std::vector<uint8_t>* palette = nullptr; // The matched object's, none: the current one
   bool object_matched = false;
   // The variant reading the previous vertices, their view, and this draw's vertices copied after it for the next frame
   const PatchedVertexShader* vertex_shader = nullptr;
   ID3D11ShaderResourceView* vertices_srv = nullptr;
   ComPtr<ID3D11Buffer> vertex_copy_source;
   ID3D11Buffer* vertex_copy_destination = nullptr;
   D3D11_BOX vertex_copy_box = {};
   // Config::streamed_vertices: where last frame's stream holds the previous vertices instead (bytes, UINT32_MAX: none)
   UINT stream_base = UINT32_MAX;
};

// What a draw's vertex shader reads, for its second run (Config::previous_resources)
struct VertexResources
{
   std::array<ComPtr<ID3D11ShaderResourceView>, MAX_RESOURCE_SLOTS> views;
   bool any = false;
   ConstantsCopy palette; // Null without one, or until its first upload after the draw it's tracked from
};

VertexResources GetVertexResources(State& state, const PatchedVertexShader& vertex_shader)
{
   const Config& config = *state.config;
   VertexResources resources;
   if (!config.previous_resources || !vertex_shader.reads_resources)
      return resources;
   std::array<ID3D11ShaderResourceView*, MAX_RESOURCE_SLOTS> views = {};
   state.context->VSGetShaderResources(0, config.layout.resource_slots, views.data());
   for (size_t slot = 0; slot < views.size(); slot++)
   {
      resources.views[slot].Attach(views[slot]);
      resources.any |= views[slot] != nullptr;
   }
   if (config.palette_slot == UINT32_MAX || !views[config.palette_slot])
      return resources;
   ComPtr<ID3D11Resource> resource;
   ComPtr<ID3D11Buffer> palette;
   views[config.palette_slot]->GetResource(&resource);
   if (SUCCEEDED(resource.As(&palette)))
   {
      ForgetDestroyed(state);
      resources.palette = state.constants.Snapshot(state.constants.Register(palette.Get()));
   }
   return resources;
}

// The previous palette in the module's buffer, viewed as the game's view views its own. Null if that failed.
ID3D11ShaderResourceView* WritePreviousPalette(State& state, const std::vector<uint8_t>& palette, ID3D11ShaderResourceView* game_view)
{
   D3D11_BUFFER_DESC desc = {};
   if (state.previous_palette)
      state.previous_palette->GetDesc(&desc);
   if (desc.ByteWidth != palette.size() || state.palette_game_view.Get() != game_view)
   {
      state.previous_palette_srv.Reset();
      state.palette_game_view.Reset();
      ComPtr<ID3D11Resource> game_resource;
      ComPtr<ID3D11Buffer> game_buffer;
      game_view->GetResource(&game_resource);
      if (FAILED(game_resource.As(&game_buffer)))
         return nullptr;
      game_buffer->GetDesc(&desc);
      desc = {UINT(palette.size()), D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE, desc.MiscFlags & (D3D11_RESOURCE_MISC_BUFFER_STRUCTURED | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS), desc.StructureByteStride};
      D3D11_SHADER_RESOURCE_VIEW_DESC view_desc;
      game_view->GetDesc(&view_desc);
      if (FAILED(state.device->CreateBuffer(&desc, nullptr, &state.previous_palette)) || FAILED(state.device->CreateShaderResourceView(state.previous_palette.Get(), &view_desc, &state.previous_palette_srv)))
      {
         state.previous_palette.Reset();
         return nullptr;
      }
      state.palette_game_view = game_view;
   }
   D3D11_MAPPED_SUBRESOURCE mapped;
   if (FAILED(state.context->Map(state.previous_palette.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
      return nullptr;
   std::memcpy(mapped.pData, palette.data(), palette.size());
   state.context->Unmap(state.previous_palette.Get(), 0);
   return state.previous_palette_srv.Get();
}

bool CreateRawBuffer(ID3D11Device* device, UINT size, ComPtr<ID3D11Buffer>& buffer, ComPtr<ID3D11ShaderResourceView>& srv)
{
   const CD3D11_BUFFER_DESC desc(size, D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS);
   const CD3D11_SHADER_RESOURCE_VIEW_DESC srv_desc(D3D11_SRV_DIMENSION_BUFFEREX, DXGI_FORMAT_R32_TYPELESS, 0, size / 4, 0, 0, D3D11_BUFFEREX_SRV_FLAG_RAW); // Flags: the 7th argument
   if (SUCCEEDED(device->CreateBuffer(&desc, nullptr, &buffer)) && SUCCEEDED(device->CreateShaderResourceView(buffer.Get(), &srv_desc, &srv)))
      return true;
   buffer.Reset();
   srv.Reset();
   return false;
}

InputPosition FindInputPosition(State& state)
{
   ComPtr<ID3D11InputLayout> input_layout;
   state.context->IAGetInputLayout(&input_layout);
   const std::shared_lock lock(state.mutex);
   const auto it = state.input_positions.find(input_layout.Get());
   if (it != state.input_positions.end())
      return it->second;
   state.stats.no_input_position++;
   return {};
}

// A streamed game's draw: reads its previous vertices from last frame's stream, and appends its own to this frame's. A CPU skinned
// model is drawn whole with one matrix (RE4): each strip reads last frame's vertices of the strip at its place in the matched run.
// Candidates: transformed, off the identity world (the stage's world space strips never change), alpha blended too (nearly every RE4
// material blends). Non-indexed draws only: an indexed draw's last vertex isn't known.
void StreamPreviousVertices(State& state, ShaderHashes hashes, const DrawArguments& arguments, const PatchedVertexShader& vertex_shader, uint64_t key, const SceneObject* match, SceneObject& object, PreviousDraw& previous)
{
   constexpr ObjectTransform ROW_VECTOR_IDENTITY = {1.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f};
   constexpr ObjectTransform TRANSPOSED_IDENTITY = {1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f};
   const BoundStates& bound = state.bound_states;
   if (arguments.indexed || arguments.vertex_count == 0 || !bound.vertex_buffer || bound.vertex_stride == 0 || object.transform == (vertex_shader.row_vector_transform ? ROW_VECTOR_IDENTITY : TRANSPOSED_IDENTITY))
      return;
   const InputPosition position = FindInputPosition(state);
   if (position.components == 0 || position.slot != 0) // In vertex buffer 0, the tracked one
      return;
   state.stats.cpu_vertex_draws++;
   state.stats.cpu_vertex_matched += match != nullptr;
   if (!state.vertex_streams[0].buffer && state.vertex_stream_size != 0)
   {
      if (!std::ranges::all_of(state.vertex_streams, [&](State::VertexStream& stream) { return CreateRawBuffer(state.device, state.vertex_stream_size, stream.buffer, stream.srv); }))
      {
         state.vertex_streams = {};
         state.vertex_stream_size = 0; // Tried again at the next frame (see BeginFrame)
      }
      state.previous_vertex_stream_valid = false;
   }
   if (match)
   {
      const SceneObject* const partner = state.previous_vertex_stream_valid ? state.objects.SameRunPlace(key, match, state.objects.NextRunPlace(key, object.transform)) : nullptr;
      if (partner && partner->vertices_offset != UINT32_MAX && partner->vertices_stride == bound.vertex_stride)
      {
         const Patch::PreviousVertices vertices = {.slot = state.config->previous_vertices_slot, .stride = bound.vertex_stride, .offset = position.offset, .components = position.components, .per_draw_base = true};
         if (const PatchedVertexShader& variant = GetPatchedVertexShader(state, hashes.vertex, &vertices); variant.shader)
         {
            previous.vertex_shader = &variant;
            previous.stream_base = partner->vertices_offset;
            // Left bound: no game shader reads the slot, and only this frame's stream is copied into
            if (ID3D11ShaderResourceView* const stream = state.vertex_streams[state.vertex_stream_index ^ 1].srv.Get(); stream != state.bound_vertex_stream_srv)
            {
               state.context->VSSetShaderResources(state.config->previous_vertices_slot, 1, &stream);
               state.bound_vertex_stream_srv = stream;
            }
            state.stats.previous_vertices++;
         }
      }
      else
      {
         state.stats.run_place_misses++;
      }
   }
   // Every candidate appends (next frame's match reads it), at a 4 byte aligned offset (a raw view's address)
   const UINT size = arguments.vertex_count * bound.vertex_stride;
   const UINT source_start = bound.vertex_offset + arguments.first_vertex * bound.vertex_stride;
   const UINT destination = (state.vertex_stream_used + 3u) & ~3u;
   state.vertex_stream_used = destination + size;
   state.stats.vertex_stream_bytes = state.vertex_stream_used;
   if (!state.vertex_streams[0].buffer || state.vertex_stream_used > state.vertex_stream_size)
   {
      state.stats.vertex_stream_full++;
      return;
   }
   auto& copies = state.pending_vertex_copies;
   if (!copies.empty() && copies.back().source.Get() == bound.vertex_buffer && copies.back().box.right == source_start && copies.back().destination + (copies.back().box.right - copies.back().box.left) == destination)
   {
      copies.back().box.right += size;
   }
   else
   {
      copies.push_back({.source = bound.vertex_buffer, .box = {source_start, 0, 0, source_start + size, 1, 1}, .destination = destination});
      if (!std::ranges::contains(state.vertex_copy_sources, bound.vertex_buffer))
         state.vertex_copy_sources.push_back(bound.vertex_buffer);
   }
   object.vertices_offset = destination;
   object.vertices_stride = bound.vertex_stride;
}

// The previous vertices of a draw from a vertex buffer the CPU wrote (Mirror's Edge's paper scraps blown around): reads the copy of last
// frame's vertices its matched object made, then copies its own over it after the draw
void CopyPreviousVertices(State& state, ShaderHashes hashes, const DrawArguments& arguments, const SceneObject* match, SceneObject& object, PreviousDraw& previous)
{
   state.stats.cpu_vertex_draws++;
   state.stats.cpu_vertex_matched += match != nullptr;
   // Only for a draw that was there last frame too: a ring buffer's draws (another offset every frame) never match, nor would their
   // copies
   if (!match)
      return;
   const InputPosition position = FindInputPosition(state);
   if (position.components == 0)
      return;
   UINT stride = 0;
   UINT buffer_offset = 0;
   ComPtr<ID3D11Buffer> source;
   state.context->IAGetVertexBuffers(position.slot, 1, &source, &stride, &buffer_offset);
   // The positions in the written buffer (the one the key left out)
   if (source.Get() != state.bound_states.vertex_buffer || stride == 0)
      return;
   D3D11_BUFFER_DESC source_desc;
   source->GetDesc(&source_desc);
   // SV_VertexID leaves out the base vertex (and a non indexed draw's first vertex): the copy starts there
   const int64_t first_vertex = arguments.indexed ? int64_t(arguments.base_vertex) : int64_t(arguments.first_vertex);
   const uint64_t start = uint64_t(buffer_offset) + uint64_t((std::max)(first_vertex, int64_t(0))) * stride;
   if (first_vertex < 0 || start >= source_desc.ByteWidth)
      return;
   uint64_t size = source_desc.ByteWidth - start;
   if (!arguments.indexed && arguments.vertex_count != 0)
      size = (std::min)(size, uint64_t(arguments.vertex_count) * stride);
   state.stats.vertex_copies_clipped += size > PREVIOUS_VERTICES_MAX_BYTES;
   // Whole 32 bit words (a raw view's elements)
   const UINT copy_size = UINT((std::min)(size, uint64_t(PREVIOUS_VERTICES_MAX_BYTES))) & ~3u;
   if (copy_size == 0)
      return;
   // Last frame's copy, taken over when it's of the same size (the same draw)
   D3D11_BUFFER_DESC desc = {};
   if (match->vertices)
      match->vertices->GetDesc(&desc);
   if (desc.ByteWidth == copy_size)
   {
      object.vertices = std::move(match->vertices);
      object.vertices_srv = std::move(match->vertices_srv);
      const Patch::PreviousVertices vertices = {.slot = state.config->previous_vertices_slot, .stride = stride, .offset = position.offset, .components = position.components};
      if (const PatchedVertexShader& variant = GetPatchedVertexShader(state, hashes.vertex, &vertices); variant.shader)
      {
         previous.vertex_shader = &variant;
         previous.vertices_srv = object.vertices_srv.Get();
         state.stats.previous_vertices++;
      }
   }
   else if (!CreateRawBuffer(state.device, copy_size, object.vertices, object.vertices_srv))
   {
      return;
   }
   previous.vertex_copy_source = std::move(source);
   previous.vertex_copy_destination = object.vertices.Get();
   previous.vertex_copy_box = {UINT(start), 0, 0, UINT(start) + copy_size, 1, 1};
}

// The same object's constants from last frame, else this draw's with last frame's camera, and the draw kept for the next frame
void FindPreviousDraw(State& state, ShaderHashes hashes, const DrawArguments& arguments, const PatchedVertexShader& vertex_shader, ConstantsCopy constants, ConstantsCopy palette, bool blended, PreviousDraw& previous)
{
   const Config& config = *state.config;
   // The previous vertices: an opaque draw from a vertex buffer the CPU wrote this frame or the last (dgVoodoo presents from another
   // thread, so the frame index can step between a write at the frame's start and its draw). Its key leaves the buffer out: dgVoodoo
   // gives a D3D9 buffer rewritten with DISCARD another D3D11 one every frame. Alpha blended ones are particles: reordered as they spawn
   // and die, vertex i isn't last frame's.
   bool cpu_vertices = false;
   if (config.previous_vertices_slot != UINT32_MAX && !config.streamed_vertices)
   {
      state.track_vertex_writes = true;
      const auto it = blended ? state.vertex_writes.end() : state.vertex_writes.find(state.bound_states.vertex_buffer);
      cpu_vertices = it != state.vertex_writes.end() && state.frame - it->second <= 1;
   }
   const uint64_t key = GetDrawKey(state, hashes, arguments, cpu_vertices);
   const std::optional<ObjectTransform> transform = ReadTransform(state, vertex_shader, constants);
   state.stats.untransformed += !transform;
   SceneObject object = {.transform = transform.value_or(ObjectTransform{})};
   const bool frame_camera = IsDrawnWithFrameCamera(state, vertex_shader, *constants);
   if (frame_camera && config.pre_view_translation_row != Patch::Layout::NO_ROW)
      ApplyPreViewTranslation(state, vertex_shader, *constants, object.transform);

   // Last frame's list outlives the draw (the previous objects only change at the next frame start)
   const SceneObject* match = nullptr;
   if (transform)
   {
      match = state.objects.FindNearest(key, object.transform, [&](const SceneObject& candidate) { return candidate.constants->size() == constants->size() && (candidate.palette != nullptr) == (palette != nullptr); });
      state.stats.inexact_matches += match && match->transform != object.transform;
      if (!match)
      {
#if DEVELOPMENT
         const bool has_candidates = state.objects.Previous().contains(key);
#else
         constexpr bool has_candidates = false;
#endif
         (has_candidates ? state.stats.unmatched_candidates : state.stats.unmatched_new_key)++;
      }
   }
   if (match)
   {
      previous.upload = match->constants.get();
      if (palette && match->palette->size() == palette->size())
         previous.palette = match->palette.get();
      previous.object_matched = true;
      state.stats.matched++;
   }
   else if (state.previous_camera && frame_camera)
   {
      previous.upload = &MakeCameraOnlyConstants(state, vertex_shader, *constants);
      state.stats.camera_only++;
   }
   else
   {
      state.stats.other_camera++;
   }
   if (transform && config.previous_vertices_slot != UINT32_MAX)
   {
      if (config.streamed_vertices)
         StreamPreviousVertices(state, hashes, arguments, vertex_shader, key, match, object, previous);
      else if (cpu_vertices)
         CopyPreviousVertices(state, hashes, arguments, match, object, previous);
   }
   object.constants = std::move(constants);
   object.palette = std::move(palette);
   // Untransformed draws are never looked up
   state.objects.Push(key, std::move(object), transform.has_value());
}

// The previous constants and the jitter, unless the last draw left them bound
void BindDrawConstants(State& state, const PreviousDraw& previous)
{
   const Patch::Layout& layout = state.config->layout;
   ID3D11Buffer* const object_buffer = state.bound_states.object_buffer;
   const UINT read_size = previous.vertex_shader->read_size;
   if (previous.stream_base != UINT32_MAX)
   {
      // A stream draw uploads its own jitter buffer too, with its base, in the same Map
      const std::array<uint32_t, 4> base_jitter = {std::bit_cast<uint32_t>(state.jitter_ndc.x), std::bit_cast<uint32_t>(state.jitter_ndc.y), previous.stream_base, 0};
      std::memcpy(state.stream_base_upload.data(), base_jitter.data(), sizeof(base_jitter));
      const std::pair<uint32_t, uint32_t> pairs[] = {layout.previous_slots[0], {layout.jitter_slot, layout.jitter_slot}};
      const std::vector<uint8_t>* const uploads[] = {previous.upload, &state.stream_base_upload};
      ID3D11Buffer* const current[] = {object_buffer, state.jitter_buffer.Get()};
      const UINT read_sizes[] = {read_size, UINT(sizeof(base_jitter))};
      state.previous_constants.Bind(state.device, state.context, pairs, uploads, current, read_sizes);
      state.bound_states.jitter_bound = false; // The next draw binds the shared jitter buffer again
   }
   else
   {
      // A matched object's constants are last frame's copy, unchanged and alive until the next frame: still bound when the last draw
      // bound the same (the draws sharing an upload). Other uploads are rewritten in place (`camera_only_copy`).
      const bool still_bound = previous.object_matched && state.bound_states.previous_bound && previous.upload == state.bound_previous_upload && read_size == state.bound_previous_read_size;
      if (!still_bound)
         state.previous_constants.Bind(state.device, state.context, layout.previous_slots, {&previous.upload, 1}, {&object_buffer, 1}, {&read_size, 1});
      BindJitter(state);
   }
   state.bound_states.previous_bound = previous.object_matched;
   state.bound_previous_upload = previous.upload;
   state.bound_previous_read_size = read_size;
}

// Draws an opaque or alpha blended draw into the scene color (alone, with the scene depth) with the patched shaders, adding the motion
// vector target (past the game's) and the previous frame's constants. False if it can't (the draw then goes to PrepareJitterDraw).
bool DrawWithMotionVectors(State& state, const Game::D3D11::Call& call, ShaderHashes hashes, Targets& targets)
{
   const Config& config = *state.config;
   ID3D11DeviceContext* const context = state.context;
   const uint32_t target_slot = config.layout.target_slot;
   const uint32_t reactive_slot = config.GetReactiveSlot();
   // The scene target alone (or the game's targets), plus the motion vector and mask targets the last patched draws left bound
   for (uint32_t slot = config.game_target_count; slot < targets.rtvs.size(); slot++)
   {
      const ComPtr<ID3D11RenderTargetView>& view = targets.rtvs[slot];
      if (view && (slot != target_slot || view != state.rtv) && (slot != reactive_slot || view != state.reactive_target_rtv))
         return RefuseDraw(state, Reject::ExtraTarget);
   }
   if (!targets.rtvs[0] || !targets.dsv)
      return RefuseDraw(state, Reject::NoScene);
   if (!state.bound_states.DepthTested())
      return RefuseDraw(state, Reject::DepthTest);
   ClassifyBoundBlend(state);
   // Alpha blended draws (SRC_ALPHA / INV_SRC_ALPHA) take their own motion vectors too, blended by their alpha: the particles are such
   // draws. Additive ones and the other blends keep what's behind them.
   const bool blended = state.alpha_blended;
   if ((!state.blend_opaque && !blended) || (blended && config.is_excluded_pixel_shader && config.is_excluded_pixel_shader(hashes.pixel)))
      return RefuseDraw(state, Reject::Blend);
   if (!AcceptTargets(state, targets))
      return false;
   if (hashes.pixel == 0)
      return RefuseDraw(state, Reject::Shaders);
   const PatchedVertexShader& vertex_shader = GetLastVertexShader(state, hashes.vertex);
   // The alpha blended draws write no masks: they write their own motion vectors, and FSR's reactive and transparency & composition
   // masks are for content without them (AMD's FSR manual)
   const PatchedPixelShader* pixel_shader = &GetLastPixelShader(state, hashes.pixel, blended);
   if (!vertex_shader.shader || !pixel_shader->shader || !state.jitter_buffer)
      return RefuseDraw(state, Reject::Shaders);
   // A shader without a camera has no motion to rebuild
   if (!vertex_shader.has_camera)
      return RefuseDraw(state, Reject::NoCamera);
   // The game's constants (object, camera and bones in one). The slots added past it stay bound after the draw: no game shader reads
   // them.
   ObjectConstants::Entry* const entry = ReadSceneDrawConstants(state, vertex_shader);
   // The buffer's copy as of this draw (null until its first upload)
   ConstantsCopy constants = entry ? SnapshotConstants(state, *entry, vertex_shader) : nullptr;
   // Before a refusal: a palette is followed from its first draw too
   VertexResources resources = GetVertexResources(state, vertex_shader);
   if (config.frame_camera_only && (!constants || !IsDrawnWithFrameCamera(state, vertex_shader, *constants)))
      return RefuseDraw(state, Reject::OtherCamera);
   if (std::exchange(state.frame_ended, false))
      StartFrame(state, *call.device_data);

   PreviousDraw previous = {.vertex_shader = &vertex_shader};
   if (constants)
      FindPreviousDraw(state, hashes, GetArguments(*call.draw), vertex_shader, std::move(constants), std::move(resources.palette), blended, previous);
   else
      state.stats.uncopied++;
   // An alpha blended draw blends its motion vector with what's under it: texels no opaque motion vector draw wrote still hold the fill's
   // marker (65504), which the blend would turn into a huge motion. The game's fill gives them their camera motion first.
   if (config.fill_markers_before_blend && blended && state.fill_pending && !std::exchange(state.markers_filled, true))
   {
      Luma::Draw::D3D11::StateStack graphics_state = {.mask = Luma::Draw::FULL_GRAPHICS};
      Luma::Draw::D3D11::StateStack compute_state = {.mask = Luma::Draw::COMPUTE};
      Luma::Draw::D3D11::Save(context, graphics_state);
      Luma::Draw::D3D11::Save(context, compute_state);
      config.fill_markers_before_blend(context, *call.device_data);
      Luma::Draw::D3D11::Restore(context, compute_state);
      Luma::Draw::D3D11::Restore(context, graphics_state);
      // Its passes may have used the added slots
      state.bound_states.previous_bound = false;
      state.bound_states.jitter_bound = false;
   }
   BindDrawConstants(state, previous);
   // An unmatched alpha blended draw (particles: their vertices are rewritten every frame, so no draw key repeats) has the camera motion
   // only, not its own: it also writes the reactive mask, as its motion vectors are wrong (AMD's FSR manual). Matched ones (hair) move
   // right and stay unmasked.
   bool masked = blended && !previous.object_matched && state.reactive_target_rtv && config.mask_unmatched_blended && config.mask_unmatched_blended(*call.device_data) && !IsDepthWritingBlendUnmasked(state);
   if (masked)
   {
      const PatchedPixelShader& mask_shader = GetPatchedPixelRecord(state, hashes.pixel, PixelPatch::BlendedMask);
      masked = mask_shader.shader != nullptr;
      if (masked)
         pixel_shader = &mask_shader;
   }
   // Left bound after the draw: the game's next draws either bind their own targets and shaders, or are motion vector draws too. The
   // game's pixel shaders write its own targets only, so the motion vector target keeps its contents; a mask target left by an earlier
   // draw goes (its max blend would take an undefined value).
   ID3D11RenderTargetView* const mask = masked ? state.reactive_target_rtv.Get() : nullptr;
   if (targets.rtvs[target_slot] != state.rtv || targets.rtvs[reactive_slot].Get() != mask)
      SetTargets(state, targets, state.rtv.Get(), mask);
   BindPatchedShader(context, previous.vertex_shader->shader.Get(), &state.bound_vertex_shader);
   BindPatchedShader(context, pixel_shader->shader.Get(), &state.bound_pixel_shader);
   // The requests of a patch are bound before the draw events, a replacement file's only for a draw the events leave to the game
   if (pixel_shader->from_file)
      Resources::Database::D3D11::BindRequested(context, ShaderStage::Pixel, *pixel_shader->source, {});
   if (previous.vertices_srv)
      context->VSSetShaderResources(config.previous_vertices_slot, 1, &previous.vertices_srv);
   if (resources.any)
   {
      std::array<ID3D11ShaderResourceView*, MAX_RESOURCE_SLOTS> views;
      std::ranges::transform(resources.views, views.begin(), [](const ComPtr<ID3D11ShaderResourceView>& view) { return view.Get(); });
      if (previous.palette)
      {
         if (ID3D11ShaderResourceView* const palette = WritePreviousPalette(state, *previous.palette, views[config.palette_slot]))
         {
            views[config.palette_slot] = palette;
            state.stats.previous_palettes++;
         }
      }
      context->VSSetShaderResources(config.layout.previous_resources_slot, config.layout.resource_slots, views.data());
   }

   Luma::Draw::RunOriginal(call);

   if (resources.any)
   {
      // Unbound right away: the game may write them next
      constexpr std::array<ID3D11ShaderResourceView*, MAX_RESOURCE_SLOTS> NO_VIEWS = {};
      context->VSSetShaderResources(config.layout.previous_resources_slot, config.layout.resource_slots, NO_VIEWS.data());
   }
   if (previous.vertices_srv)
   {
      // Unbound before it's overwritten with this frame's vertices
      ID3D11ShaderResourceView* const no_view = nullptr;
      context->VSSetShaderResources(config.previous_vertices_slot, 1, &no_view);
   }
   if (previous.vertex_copy_destination)
   {
      context->CopySubresourceRegion(previous.vertex_copy_destination, 0, 0, 0, 0, previous.vertex_copy_source.Get(), 0, &previous.vertex_copy_box);
      state.stats.vertex_copies++;
   }
   // No mask bound for the next draws, which don't write it
   if (masked)
      SetTargets(state, targets, state.rtv.Get(), nullptr);
   state.stats.motion_vector_draws++;
   state.stats.reactive_draws += masked;
   return true;
}

// The reactive mask patch of a draw without motion vectors, Count for none
PixelPatch GetMaskPatch(State& state, const DeviceData& device_data, const Targets& targets, uint32_t pixel_shader_hash)
{
   const Config& config = *state.config;
   const ComPtr<ID3D11RenderTargetView>& bound_mask = targets.rtvs[config.GetReactiveSlot()];
   if (!state.reactive_target_rtv || !targets.rtvs[0] || (bound_mask && bound_mask != state.reactive_target_rtv))
      return PixelPatch::Count;
   if (targets.rtvs[0] != state.scene_rtv && (!config.second_scene_reactive || targets.rtvs[0] != state.second_scene_rtv))
      return PixelPatch::Count;
   if (!config.reactive_mask_used || !config.reactive_mask_used(device_data))
      return PixelPatch::Count;
   ClassifyBoundBlend(state);
   if (config.get_mask_patch)
      return config.get_mask_patch(state.blend_desc, pixel_shader_hash, state.bound_states.DepthWritten());
   // Without a stencil test: UE3's additive light passes test it (its light channels), its translucents don't
   if (config.additive_one_mask && state.additive_one && !state.bound_states.StencilTested())
      return PixelPatch::MaskAdditiveOne;
   if (state.reactive_blend == ReactiveBlend::None || IsDepthWritingBlendUnmasked(state))
      return PixelPatch::Count;
   return state.reactive_blend == ReactiveBlend::Additive ? PixelPatch::MaskAdditive : PixelPatch::MaskAlpha;
}

// Jitter for the scene's mesh draws without motion vectors (patched vertex shader, game pixel shader): the depth prepass, lights,
// shadow projections, decals, translucents. Every draw depth tested against the scene takes the same jitter, or jittered and unjittered
// depths of the same surface fail each other's test. False if it can't (the draw runs untouched).
bool PrepareJitterDraw(State& state, const Game::D3D11::Call& call, ShaderHashes hashes, Targets& targets)
{
   if (state.jitter == Math::float2{} || !state.jitter_buffer)
      return false;
   // Meshes only (full screen passes have no vertex buffer or no depth test), into the scene depth (not shadows)
   ID3D11DepthStencilView* const dsv = targets.dsv.Get();
   if (!dsv)
      return false;
   if (dsv != state.jitter_dsv)
   {
      ComPtr<ID3D11Resource> depth;
      dsv->GetResource(&depth);
      state.jitter_dsv = dsv;
      state.jitter_dsv_scene = depth == state.depth;
   }
   if (!state.jitter_dsv_scene || !state.bound_states.DepthTested() || (!state.bound_states.vertex_buffer && !state.config->jitter_without_vertex_buffer))
      return false;
   const PatchedVertexShader& vertex_shader = GetLastVertexShader(state, hashes.vertex);
   if (!vertex_shader.shader)
      return false;
   // Takes the frame's camera from the prepass' draws, which come through here
   if (vertex_shader.has_camera)
      ReadSceneDrawConstants(state, vertex_shader);

   // An alpha blended draw into the scene writes its mask, reactive or transparency & composition (its pixel shader patched, the mask
   // target added past the motion vector one)
   const PatchedPixelShader* mask_shader = nullptr;
   if (hashes.pixel != 0)
   {
      if (const PixelPatch patch = GetMaskPatch(state, *call.device_data, targets, hashes.pixel); patch != PixelPatch::Count)
         mask_shader = &GetPatchedPixelRecord(state, hashes.pixel, patch);
      if (mask_shader && !mask_shader->shader)
         mask_shader = nullptr;
   }
   // The patched vertex shader and the jitter stay bound after the draw (see DrawWithMotionVectors), with the game's pixel shader (a
   // motion vector draw's is put back) or its mask version, and the mask target. One left by an earlier draw goes when this one doesn't
   // write it.
   BindPatchedShader(state.context, vertex_shader.shader.Get(), &state.bound_vertex_shader);
   BindJitter(state);
   const uint32_t target_slot = state.config->layout.target_slot;
   const ComPtr<ID3D11RenderTargetView>& bound_mask = targets.rtvs[state.config->GetReactiveSlot()];
   ID3D11RenderTargetView* const mask = mask_shader ? state.reactive_target_rtv.Get() : nullptr;
   if (bound_mask.Get() != mask && (mask || bound_mask == state.reactive_target_rtv))
      SetTargets(state, targets, targets.rtvs[target_slot].Get(), mask);
   if (mask_shader)
   {
      BindPatchedShader(state.context, mask_shader->shader.Get(), &state.bound_pixel_shader);
      state.stats.reactive_draws++;
   }
   else
   {
      RestoreGameShader(state.context, &state.bound_pixel_shader);
   }
   state.stats.jitter_draws++;
   return true;
}
} // namespace

// ---- Matrix44D ----

Matrix44D Matrix44D::GetTransposed() const
{
   Matrix44D result;
   for (size_t row = 0; row < 4; row++)
   {
      for (size_t column = 0; column < 4; column++)
         result.m[row * 4 + column] = m[column * 4 + row];
   }
   return result;
}

Matrix44D Matrix44D::GetInverted() const
{
   // By the 2x2 minors of its upper and lower rows
   const std::array<double, 6> upper = {m[0] * m[5] - m[4] * m[1], m[0] * m[6] - m[4] * m[2], m[0] * m[7] - m[4] * m[3], m[1] * m[6] - m[5] * m[2], m[1] * m[7] - m[5] * m[3], m[2] * m[7] - m[6] * m[3]};
   const std::array<double, 6> lower = {m[8] * m[13] - m[12] * m[9], m[8] * m[14] - m[12] * m[10], m[8] * m[15] - m[12] * m[11], m[9] * m[14] - m[13] * m[10], m[9] * m[15] - m[13] * m[11], m[10] * m[15] - m[14] * m[11]};
   const double scale = 1.0 / (upper[0] * lower[5] - upper[1] * lower[4] + upper[2] * lower[3] + upper[3] * lower[2] - upper[4] * lower[1] + upper[5] * lower[0]);
   Matrix44D result;
   result.m = {
      m[5] * lower[5] - m[6] * lower[4] + m[7] * lower[3],
      -m[1] * lower[5] + m[2] * lower[4] - m[3] * lower[3],
      m[13] * upper[5] - m[14] * upper[4] + m[15] * upper[3],
      -m[9] * upper[5] + m[10] * upper[4] - m[11] * upper[3],
      -m[4] * lower[5] + m[6] * lower[2] - m[7] * lower[1],
      m[0] * lower[5] - m[2] * lower[2] + m[3] * lower[1],
      -m[12] * upper[5] + m[14] * upper[2] - m[15] * upper[1],
      m[8] * upper[5] - m[10] * upper[2] + m[11] * upper[1],
      m[4] * lower[4] - m[5] * lower[2] + m[7] * lower[0],
      -m[0] * lower[4] + m[1] * lower[2] - m[3] * lower[0],
      m[12] * upper[4] - m[13] * upper[2] + m[15] * upper[0],
      -m[8] * upper[4] + m[9] * upper[2] - m[11] * upper[0],
      -m[4] * lower[3] + m[5] * lower[1] - m[6] * lower[0],
      m[0] * lower[3] - m[1] * lower[1] + m[2] * lower[0],
      -m[12] * upper[3] + m[13] * upper[1] - m[14] * upper[0],
      m[8] * upper[3] - m[9] * upper[1] + m[10] * upper[0],
   };
   for (double& value : result.m)
      value *= scale;
   return result;
}

Matrix44D operator*(const Matrix44D& a, const Matrix44D& b)
{
   Matrix44D result;
   for (size_t row = 0; row < 4; row++)
   {
      for (size_t column = 0; column < 4; column++)
      {
         double sum = 0.0;
         for (size_t k = 0; k < 4; k++)
            sum += a.m[row * 4 + k] * b.m[k * 4 + column];
         result.m[row * 4 + column] = sum;
      }
   }
   return result;
}

// ---- Init ----

bool AddEvents(Game::Events& events, Game::D3D11::Events& d3d11_events, const Config& config)
{
   if (const char* const error = module_config ? "added twice" : FindConfigError(config))
   {
      Log::Error("Motion vectors: {}", error);
      return false;
   }
   module_config = &config;
   game_events = events;
   game_d3d11_events = d3d11_events;
   events.on_init_device = OnInitDevice;
   events.on_destroy_device = OnDestroyDevice;
   d3d11_events.on_create_shader = OnCreateShader;
   d3d11_events.on_create_blend_state = OnCreateBlendState;
   d3d11_events.on_draw_while_off = OnDrawWhileOff;
   if (config.masks_only)
      return true;
   d3d11_events.on_resource_destroyed = OnResourceDestroyed;
   d3d11_events.on_bind_constant_buffers = OnBindConstantBuffers;
   d3d11_events.on_bind_blend_state = OnBindBlendState;
   d3d11_events.on_bind_depth_stencil_state = OnBindDepthStencilState;
   d3d11_events.on_bind_vertex_buffers = OnBindVertexBuffers;
   d3d11_events.on_bind_index_buffer = OnBindIndexBuffer;
   if (config.previous_vertices_slot != UINT32_MAX)
   {
      d3d11_events.on_init_input_layout = OnInitInputLayout;
      d3d11_events.on_input_layout_destroyed = OnInputLayoutDestroyed;
   }
   d3d11_events.on_clear_state = OnClearState;
   d3d11_events.on_execute_command_list = OnExecuteCommandList;
   d3d11_events.on_map = OnMap;
   d3d11_events.on_unmap = OnUnmap;
   d3d11_events.on_update_subresource = OnUpdateSubresource;
   return true;
}

State* GetState(ID3D11Device* device)
{
   if (!device)
      return nullptr;
   const auto slot = std::ranges::find_if(slots, [&](const Slot& candidate) { return candidate.device.load(std::memory_order_acquire) == device; });
   return slot != slots.end() ? slot->state.get() : nullptr;
}

State* GetState(ID3D11DeviceContext* context)
{
   if (!context)
      return nullptr;
   const auto slot = std::ranges::find_if(slots, [&](const Slot& candidate) { return candidate.context.load(std::memory_order_acquire) == context; });
   return slot != slots.end() ? slot->state.get() : nullptr;
}

// ---- Each present ----

void EndFrame(State& state, bool active)
{
   active = active && Settings::IsEnabled();
   state.frame++;
   // The uploads the hooks missed while inactive make the older ones stale
   if (active && !state.active)
      state.constants.Restart();
   state.active = active;
   state.trim_pending = true;
   state.scene_open = false;
   state.scene_done = false;
   state.frame_ended = true;
   state.view_restarted = false; // Luma turned off before its view opened again
   state.fill_pending = false;
#if DEVELOPMENT
   const std::unique_lock lock(state.mutex); // For GetSnapshots
#endif
   state.last_stats = std::exchange(state.stats, {});
}

// ---- The scene ----

bool BeginFrame(State& state, ID3D11DepthStencilView* dsv, uint2 depth_size, Math::float2 jitter_pixels, std::optional<uint2> viewport_size)
{
   Trim(state);
   const bool same_size = state.scene_size == depth_size;
   state.scene_open = true;
   state.scene_size = depth_size;
   state.depth.Reset();
   dsv->GetResource(&state.depth);
   state.scene_color.Reset();
   state.scene_rtv.Reset();
   state.second_scene_color.Reset();
   state.second_scene_rtv.Reset();
   state.jitter_dsv = nullptr;
   state.accepted_dsv = nullptr;
   state.refused_rtv = nullptr;
   state.refused_dsv = nullptr;
   state.bound_states.ResetDepthTest();
   state.bound_states.jitter_bound = false;
   // Last frame's copies go back to the pool, the camera changes
   state.bound_states.previous_bound = false;
   state.solved_constants.reset();
   ResetBlendClass(state);
   RefreshLookups(state);
   // A view restarted in this frame (see RestartView): last frame's camera and objects were rolled over when the frame opened
   if (std::exchange(state.view_restarted, false))
   {
      state.pre_view_translation_delta = state.frame_start_pre_view_translation_delta;
   }
   else
   {
      const uint32_t frame = state.frame;
      // Last frame's camera and objects are the previous ones, unless frames without a scene (menus, videos) came between
      const bool previous_valid = state.camera && same_size && frame - state.frame_index <= 1;
      state.frame_index = frame;
      state.previous_camera = previous_valid ? std::move(state.camera) : nullptr;
      state.camera = nullptr;
      state.previous_pre_view_translation = previous_valid ? state.pre_view_translation : std::nullopt;
      state.pre_view_translation.reset();
      if (!state.previous_pre_view_translation)
         state.pre_view_translation_delta = {};
      state.frame_start_pre_view_translation_delta = state.pre_view_translation_delta;
#if DEVELOPMENT
      // Counted every few frames, kept in between: its sort took 0.75 ms a frame on RE4's 13.4k draws
      if (frame - state.tiebreak_frame >= TIEBREAK_COUNT_FRAMES)
      {
         // Objects without a transform match by their draw key alone: any twin has the same vertices
         state.tiebreak_collisions = CountTieBreakCollisions(state.objects.Current(), [](const SceneObject& a, const SceneObject& b) { return a.transform == ObjectTransform{} || (*a.constants == *b.constants && (a.palette == b.palette || (a.palette && b.palette && *a.palette == *b.palette))); });
         state.tiebreak_frame = frame;
      }
      state.stats.tiebreak_collisions = state.tiebreak_collisions;
#endif
      state.objects.EndFrame(previous_valid);
      std::erase_if(state.vertex_writes, [&](const auto& write) { return frame - write.second > 1; });
      // The streamed previous vertices: this frame's, its last copy issued, is last frame's now. Both are recreated larger (at the next
      // candidate draw, losing last frame's) when it refused appends.
      FlushVertexCopies(state);
      state.vertex_stream_index ^= 1;
      state.previous_vertex_stream_valid = !std::exchange(state.vertex_copies_lost, false) && previous_valid;
      state.vertex_copy_sources.clear();
      state.bound_vertex_stream_srv = nullptr;
      if (state.vertex_stream_used > state.vertex_stream_size && state.vertex_stream_size < MAX_VERTEX_STREAM_SIZE)
      {
         state.vertex_stream_size = std::clamp(std::bit_ceil(state.vertex_stream_used), MIN_VERTEX_STREAM_SIZE, MAX_VERTEX_STREAM_SIZE);
         state.vertex_streams = {};
      }
      state.vertex_stream_used = 0;
   }
   // Pixels to NDC (y up)
   const uint2 jitter_extent = viewport_size.value_or(depth_size);
   state.jitter = jitter_pixels;
   state.jitter_ndc = {jitter_pixels.x * 2.f / float(jitter_extent.x), jitter_pixels.y * -2.f / float(jitter_extent.y)};
   const std::array<float, 4> constants = {state.jitter_ndc.x, state.jitter_ndc.y, 0.f, 0.f};
   if (WriteDynamicConstants(state.device, state.context, state.jitter_buffer, constants.data(), sizeof(constants)))
      return true;
   // No stale jitter on the scene draws either: no motion vectors this frame
   state.jitter = {};
   state.jitter_ndc = {};
   state.jitter_buffer.Reset();
   return false;
}

Game::DrawResult DrawScene(State& state, const Game::D3D11::Call& call)
{
   if (!call.draw || call.context != state.context)
      return Game::DrawResult::None;
   const ShaderHashes hashes = {.vertex = call.hashes[size_t(ShaderStage::Vertex)], .pixel = call.hashes[size_t(ShaderStage::Pixel)]};
   // A tessellated or geometry shader draw's SV_Position isn't its vertex shader's
   const bool other_stages = call.hashes[size_t(ShaderStage::Hull)] != 0 || call.hashes[size_t(ShaderStage::Geometry)] != 0;
   if (!state.active || !state.scene_open || hashes.vertex == 0 || other_stages)
   {
      RestoreGameShaders(state);
      return Game::DrawResult::None;
   }
   RefreshLookups(state);
   Targets targets = GetTargets(state);
   // Even for a draw with neither: the last ones' stay bound
   state.left_bindings = true;
   if (DrawWithMotionVectors(state, call, hashes, targets))
      return Game::DrawResult::Replaced;
   UnbindBlendedTarget(state, targets);
   if (!PrepareJitterDraw(state, call, hashes, targets))
      RestoreGameShaders(state);
   return Game::DrawResult::None;
}

void RestoreGameShaders(State& state)
{
   RestoreGameShader(state.context, &state.bound_vertex_shader);
   RestoreGameShader(state.context, &state.bound_pixel_shader);
}

void RestoreGameBindings(State& state)
{
   if (!std::exchange(state.left_bindings, false))
      return;
   // A variant of the game's shader goes too when Luma turned off, as the game's next bind would do
   const bool vertex = state.bound_vertex_shader.patched != nullptr;
   const bool pixel = state.bound_pixel_shader.patched != nullptr;
   RestoreGameShaders(state);
   ResetBlendClass(state); // Its reference
   if (!Settings::IsEnabled())
   {
      if (vertex)
         Shaders::Variants::UseOriginal(state.context, ShaderStage::Vertex);
      if (pixel)
         Shaders::Variants::UseOriginal(state.context, ShaderStage::Pixel);
   }
   Targets targets = GetTargets(state);
   const ComPtr<ID3D11RenderTargetView>& motion_vectors = targets.rtvs[state.config->layout.target_slot];
   const ComPtr<ID3D11RenderTargetView>& mask = targets.rtvs[state.config->GetReactiveSlot()];
   const bool own_motion_vectors = motion_vectors && motion_vectors == state.rtv;
   const bool own_mask = mask && mask == state.reactive_target_rtv;
   if (own_motion_vectors || own_mask)
      SetTargets(state, targets, own_motion_vectors ? nullptr : motion_vectors.Get(), own_mask ? nullptr : mask.Get());
   RestoreConstantBuffer(state, state.config->layout.jitter_slot, state.game_jitter_slot);
   RestoreConstantBuffer(state, state.config->layout.previous_slots[0].second, state.game_previous_slot);
   state.bound_states.jitter_bound = false;
   state.bound_states.previous_bound = false;
   // The other previous vertices are unbound after their draw. Even without `bound_vertex_stream_srv`: BeginFrame resets it.
   if (state.config->streamed_vertices && state.config->previous_vertices_slot != UINT32_MAX)
   {
      ID3D11ShaderResourceView* const no_view = nullptr;
      state.context->VSSetShaderResources(state.config->previous_vertices_slot, 1, &no_view);
      state.bound_vertex_stream_srv = nullptr;
   }
}

void RestartView(State& state)
{
   state.scene_open = false;
   state.camera = nullptr;
   state.pre_view_translation.reset();
   state.objects.ClearCurrent();
   state.frame_ended = true;
   state.fill_pending = false;
   state.view_restarted = true;
   state.stats.view_restarts++;
}

bool SetFrameCamera(State& state, ConstantsCopy camera)
{
   const Config& config = *state.config;
   if (!camera || camera->size() < GetCameraEnd(config.frame_camera) || (config.accept_frame_camera && !config.accept_frame_camera(*camera)))
      return false;
   state.camera = std::move(camera);
   UpdateReprojection(state);
   state.world_solve.reset();
   if (!config.streamed_vertices)
      return true;
   Matrix44D view_projection = ReadMatrix(*state.camera, config.frame_camera.row * 16);
   if (!config.frame_camera.row_vectors)
      view_projection = view_projection.GetTransposed();
   State::WorldSolve solve = {.camera = state.camera};
   for (size_t k = 0; k < 3; k++)
   {
      for (size_t row = 0; row < 3; row++)
         solve.inverse_axes.m[row * 4 + k] = view_projection.m[row * 4 + State::WorldSolve::CLIP_COLUMNS[k]];
      solve.translation[k] = view_projection.m[12 + State::WorldSolve::CLIP_COLUMNS[k]];
   }
   solve.inverse_axes = solve.inverse_axes.GetInverted();
   // Not invertible (no frame camera's x, y and w span the world axes): the tie-break stays the product
   if (std::ranges::all_of(solve.inverse_axes.m, [](double value) { return std::isfinite(value); }))
      state.world_solve = std::move(solve);
   return true;
}

void FlushVertexCopies(State& state)
{
   ID3D11Buffer* const stream = state.vertex_streams[state.vertex_stream_index].buffer.Get();
   for (const State::PendingVertexCopy& copy : state.pending_vertex_copies)
      state.context->CopySubresourceRegion(stream, 0, copy.destination, 0, 0, copy.source.Get(), 0, &copy.box);
   state.stats.vertex_copies += uint32_t(state.pending_vertex_copies.size());
   state.pending_vertex_copies.clear();
}

bool EnsureReactiveMasks(State& state, uint2 size, bool previous)
{
   D3D11_TEXTURE2D_DESC desc = {};
   if (state.reactive)
      state.reactive->GetDesc(&desc);
   if (desc.Width != size.x || desc.Height != size.y)
   {
      const auto create = [&](DXGI_FORMAT format, UINT bind_flags, ComPtr<ID3D11Texture2D>& texture, ComPtr<ID3D11UnorderedAccessView>& uav) {
         texture.Reset();
         uav.Reset();
         const CD3D11_TEXTURE2D_DESC texture_desc(format, size.x, size.y, 1, 1, bind_flags);
         return SUCCEEDED(state.device->CreateTexture2D(&texture_desc, nullptr, &texture)) && SUCCEEDED(state.device->CreateUnorderedAccessView(texture.Get(), nullptr, &uav));
      };
      create(DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, state.reactive, state.reactive_uav);
      create(DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, state.transparency, state.transparency_uav);
      state.reactive_previous.Reset();
      state.reactive_previous_uav.Reset();
      if (previous && create(DXGI_FORMAT_R32_FLOAT, D3D11_BIND_UNORDERED_ACCESS, state.reactive_previous, state.reactive_previous_uav))
      {
         constexpr FLOAT ZERO[4] = {};
         state.context->ClearUnorderedAccessViewFloat(state.reactive_previous_uav.Get(), ZERO);
      }
      RecordTextures(state);
   }
   return state.reactive_uav && state.transparency_uav && (!previous || state.reactive_previous_uav);
}

// ---- Masks only ----

void OpenMaskScene(State& state)
{
   Trim(state);
   if (!state.active || state.scene_open || state.scene_done)
      return;
   state.scene_open = true;
   state.frame_index = state.frame;
   ResetBlendClass(state);
   ClearReactiveTarget(state);
}

Game::DrawResult DrawMasks(State& state, const Game::D3D11::Call& call)
{
   if (call.context != state.context)
      return Game::DrawResult::None;
   Trim(state);
   const uint32_t hash = call.hashes[size_t(ShaderStage::Pixel)];
   if (!state.scene_open || !call.draw || hash == 0 || !state.scene_color || !state.reactive_target_rtv)
      return Game::DrawResult::None;
   // The blend state first: one query sends the opaque draws back
   ComPtr<ID3D11BlendState> blend_state;
   state.context->OMGetBlendState(&blend_state, nullptr, nullptr);
   if (blend_state != state.blend_state)
   {
      state.mask_patch = GetBlendMaskPatch(blend_state.Get());
      state.blend_state = blend_state;
   }
   if (state.mask_patch == PixelPatch::Count)
      return Game::DrawResult::None;
   Targets targets = GetTargets(state);
   ComPtr<ID3D11Resource> color;
   if (targets.rtvs[0])
      targets.rtvs[0]->GetResource(&color);
   if (color != state.scene_color || std::any_of(targets.rtvs.begin() + 1, targets.rtvs.end(), [](const auto& view) { return view != nullptr; }))
      return Game::DrawResult::None;
   if (targets.dsv)
   {
      ComPtr<ID3D11DepthStencilState> depth_stencil_state;
      state.context->OMGetDepthStencilState(&depth_stencil_state, nullptr);
      D3D11_DEPTH_STENCIL_DESC desc = CD3D11_DEPTH_STENCIL_DESC(D3D11_DEFAULT);
      if (depth_stencil_state)
         depth_stencil_state->GetDesc(&desc);
      if (desc.DepthEnable)
      {
         RefuseDraw(state, Reject::DepthTest);
         return Game::DrawResult::None;
      }
   }
   const PatchedPixelShader& pixel_shader = GetPatchedPixelRecord(state, hash, state.mask_patch);
   if (!pixel_shader.shader)
   {
      RefuseDraw(state, Reject::Shaders);
      return Game::DrawResult::None;
   }
   const uint32_t reactive_slot = state.config->GetReactiveSlot();
   std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> views = {targets.rtvs[0].Get()};
   views[reactive_slot] = state.reactive_target_rtv.Get();
   BoundShader<ID3D11PixelShader> bound;
   BindPatchedShader(state.context, pixel_shader.shader.Get(), &bound);
   if (pixel_shader.from_file)
      Resources::Database::D3D11::BindRequested(state.context, ShaderStage::Pixel, *pixel_shader.source, {});
   state.context->OMSetRenderTargets(reactive_slot + 1, views.data(), targets.dsv.Get());

   Luma::Draw::RunOriginal(call);

   state.context->OMSetRenderTargets(1, views.data(), targets.dsv.Get());
   RestoreGameShader(state.context, &bound);
   state.stats.reactive_draws++;
   return Game::DrawResult::Replaced;
}

bool PrepareMasks(State& state, ID3D11Resource* scene_color)
{
   ComPtr<ID3D11Texture2D> texture;
   if (!scene_color || FAILED(scene_color->QueryInterface(IID_PPV_ARGS(&texture))))
      return false;
   D3D11_TEXTURE2D_DESC desc;
   texture->GetDesc(&desc);
   const uint2 size = {desc.Width, desc.Height};
   if (size != state.scene_size)
      ReleaseReactiveMasks(state);
   state.scene_color = scene_color;
   state.scene_size = size;
   state.reactive_frame = state.frame;
   const bool created = !state.reactive_target_srv;
   if (created)
      CreateReactiveTarget(state, size);
   if (created || state.frame_index != state.frame)
      ClearReactiveTarget(state);
   return EnsureReactiveMasks(state, size, false) && state.reactive_target_srv;
}

// ---- Pieces for a game that draws on its own ----

ID3D11PixelShader* GetPatchedPixelShader(State& state, uint32_t hash, PixelPatch patch)
{
   return hash != 0 && patch < PixelPatch::Count ? GetPatchedPixelRecord(state, hash, patch).shader.Get() : nullptr;
}

void ReleaseMotionVectorTargets(State& state)
{
   state.texture.Reset();
   state.rtv.Reset();
   state.srv.Reset();
   state.uav.Reset();
   state.device_depth.Reset();
   state.device_depth_uav.Reset();
   ReleaseReactiveMasks(state);
}

void ReleaseReactiveMasks(State& state)
{
   state.reactive.Reset();
   state.reactive_uav.Reset();
   state.transparency.Reset();
   state.transparency_uav.Reset();
   state.reactive_previous.Reset();
   state.reactive_previous_uav.Reset();
   state.reactive_target.Reset();
   state.reactive_target_rtv.Reset();
   state.reactive_target_srv.Reset();
   RecordTextures(state);
}

void ReleaseSceneResources(State& state)
{
   RestoreGameBindings(state);
   ReleaseMotionVectorTargets(state);
   state.objects.Reset();
   state.previous_constants = {}; // Its 4 MiB dynamic ring is address space too
   state.bound_previous_upload = nullptr;
   state.previous_palette.Reset();
   state.previous_palette_srv.Reset();
   state.palette_game_view.Reset();
   state.scene_open = false;
   state.depth.Reset();
   state.scene_color.Reset();
   state.scene_rtv.Reset();
   state.second_scene_color.Reset();
   state.second_scene_rtv.Reset();
   state.scene_size = {};
   state.camera.reset();
   state.previous_camera.reset();
   state.world_solve.reset();
   state.solved_constants.reset();
   state.jitter_buffer.Reset();
   state.vertex_streams = {};
   state.pending_vertex_copies.clear();
   state.vertex_copy_sources.clear();
   state.vertex_copies_lost = false;
   state.previous_vertex_stream_valid = false;
   state.constants.ReleasePool();
}

#if DEVELOPMENT
// ---- Development ----

namespace {
// `previous_vertices`: the upper half of a vertex shader's key (GetPatchedVertexShader)
std::string DescribeVariant(uint32_t previous_vertices, const PatchSource& source, bool from_file)
{
   std::string variant;
   if (previous_vertices != 0)
      variant = std::format("previous vertices stride={} offset={} components={}{}", (previous_vertices >> 1) & 0xFFF, (previous_vertices >> 13) & 0xFFF, ((previous_vertices >> 25) & 1) != 0 ? 4 : 3, ((previous_vertices >> 26) & 1) != 0 ? " per_draw_base" : "");
   if (source)
      variant += std::format("{}{}", variant.empty() ? "" : ", ", from_file ? "replacement file" : "bytecode patch");
   return variant;
}
} // namespace

std::vector<Snapshot> GetSnapshots()
{
   std::vector<Snapshot> snapshots;
   const std::scoped_lock slots_lock(slots_mutex); // Keeps the states alive
   for (const Slot& slot : slots)
   {
      if (!slot.state)
         continue;
      State& state = *slot.state;
      const std::shared_lock lock(state.mutex);
      Snapshot& snapshot = snapshots.emplace_back(Snapshot{.masks_only = state.config->masks_only, .active = state.active, .frame = state.frame, .textures = state.texture_records, .last_stats = state.last_stats});
      for (const auto& [key, record] : state.vertex_shaders)
         snapshot.shaders.push_back({.hash = uint32_t(key), .stage = ShaderStage::Vertex, .patch = "VS", .variant = DescribeVariant(uint32_t(key >> 32), record.source, false), .patched = record.shader != nullptr, .refusal = record.refusal, .camera_offset = record.has_camera ? std::optional(record.camera_offset) : std::nullopt});
      for (size_t patch = 0; patch < std::size(state.pixel_shaders); patch++)
      {
         for (const auto& [hash, record] : state.pixel_shaders[patch])
            snapshot.shaders.push_back({.hash = hash, .patch = GetName(PixelPatch(patch)), .variant = DescribeVariant(0, record.source, record.from_file), .patched = record.shader != nullptr, .refusal = record.refusal});
      }
   }
   return snapshots;
}
#endif
} // namespace D3D11
} // namespace MotionVectors
} // namespace Effects
} // namespace Luma
