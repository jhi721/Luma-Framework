#include "Luma.hpp"
#include "DeviceData/ViewProjectionCamera.hpp"
#include "Effects/FrameGeneration/FrameGeneration.hpp"
#include "Effects/SuperResolution/D3D12/D3D12SuperResolution.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Resources/D3D12/D3D12ResourceAllocator.hpp"
#include "Shaders/D3D12/D3D12Database.hpp"
#include "Shaders/D3D12/D3D12Variants.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <format>
#include <limits>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Engine.hpp"
#include "Hashes.hpp"
#include "ObjectMotion.hpp"
#include "Passes.hpp"

using namespace Luma;

// RGG's "Old Engine" on D3D12 (DXIL SM 6.0): Yakuza Kiwami and Yakuza 0 Director's Cut. The materials tonemap inline (Hable, then a gamma
// 2.0 encoding) into an 8 bit scene. "material_hdr.recipe.yml" continues that curve unbounded in HDR, the targets are upgraded to fp16, and
// the color correct replacements map the scene to the display, before FXAA, the HUD and ps_render_fb.

// The fields without a comment of their own that end in "_frame" are stamps (Frames)
struct Luma::Game::GameDeviceData
{
   std::atomic<uint64_t> frame = 2; // Presents

   // Decided at present for the whole next frame
   std::atomic<bool> dlaa_active = false; // An upscaler or Luma TAA
   std::atomic<bool> t2x_active = false;
   std::atomic<bool> fg_active = false;
   std::atomic<bool> hdr_tonemap = false; // The color correct takes its HDR branch
   std::atomic<Effects::SR::Type> sr_type = Effects::SR::Type::None;
   // It failed to draw. SMAA takes over until another upscaler, or it again, is picked.
   std::atomic<Effects::SR::Type> sr_failed = Effects::SR::Type::None;

   // The game's surfaces
   Passes::LatchedSurface scene_depth;
   Passes::LatchedSurface scene_normals; // The depth prepass's target
   Passes::LatchedSurface fxaa_input;
   Passes::LatchedSurface color_correct_target; // The HUD draws on it from the world UI phase on
   Passes::LatchedSurface glow_level_0;
   Passes::LatchedSurface glow_target;

   std::atomic<uint64_t> depth_size = 0; // Width << 32 | height, for the jitter
   std::atomic<uint64_t> depth_copy_frame = Frames::NEVER;
   std::atomic<uint64_t> predication_frame = Frames::NEVER;

   // The upscaler, or only its motion vectors
   std::atomic<uint64_t> dlaa_claimed_frame = Frames::NEVER; // Draws once a frame
   std::atomic<uint64_t> dlaa_drawn_frame = Frames::NEVER; // FXAA and SMAA step aside
   std::atomic<uint64_t> motion_vectors_frame = Frames::NEVER;
   // The frame whose draws may write into it, the one after its clear
   std::atomic<uint64_t> object_motion_frame = Frames::NEVER;
   std::atomic<uint64_t> reactive_frame = Frames::NEVER;
   std::atomic<uint64_t> water_frame = Frames::NEVER;
   ObjectMotion::State object_motion;

   // The main camera's view projection at the last two motion vector passes. Both, as XeGTAO may be recorded before or after this frame's.
   struct ViewProjections
   {
      mutable std::shared_mutex mutex; // Guards the rest
      Effects::MotionVectors::D3D11::Matrix44D current; // For column vectors
      Effects::MotionVectors::D3D11::Matrix44D previous;
      uint64_t current_frame = Frames::NEVER;
      uint64_t previous_frame = Frames::NEVER;
   } view_projections;

   std::atomic<uint64_t> t2x_claimed_frame = Frames::NEVER;
   std::atomic<uint64_t> t2x_drawn_frame = Frames::NEVER;
   std::atomic<uint64_t> smaa_frame = Frames::NEVER;
   std::atomic<uint64_t> gtao_frame = Frames::NEVER;

   struct GtaoHistory
   {
      std::mutex mutex; // Guards the rest
      uint32_t index = 0; // The last one written
      uint64_t frame = Frames::NEVER;
   } gtao_history;

   std::atomic<uint64_t> bloom_frame = Frames::NEVER;
   std::atomic<uint64_t> hudless_claimed_frame = Frames::NEVER;

   // c_ps_user[0].xyz of the last ps_render_fb, the brightness of the scene without the HUD
   struct RenderFB
   {
      std::shared_mutex mutex; // Guards the rest
      std::array<float, 3> constants = {};
      bool known = false; // False after its _d93
   } render_fb;
};

namespace {
using Effects::MotionVectors::D3D11::Matrix44D;
using Game::DrawResult;
using Game::GameDeviceData;
using Game::D3D12::Call;
using Hashes::Has;
using Hashes::Pass;
using Math::uint2;
using Passes::GetBoundSurfaces;
using Passes::PassTexture;
using Passes::Surface;
using Passes::ToConstants;
using Passes::Transition;
using Resources::LumaCBuffers::cb_luma_global_settings;
namespace DB = Resources::Database;
namespace FG = Effects::FG;
namespace SR = Effects::SR;

constexpr DXGI_FORMAT SCENE_FORMAT = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr D3D12_RESOURCE_STATES RENDER_TARGET = D3D12_RESOURCE_STATE_RENDER_TARGET;
constexpr D3D12_RESOURCE_STATES PIXEL_READABLE = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
// A mode's textures go this many presents after its last draw
constexpr uint64_t IDLE_FRAMES = 300;
// cb_luma_global_settings.DisplayMode
constexpr int32_t DISPLAY_SDR = 0;
constexpr int32_t DISPLAY_HDR = 1;
// The reactive mask keeps the strongest of what is drawn into it
constexpr D3D12_RENDER_TARGET_BLEND_DESC MAX_BLEND = {.BlendEnable = TRUE, .SrcBlend = D3D12_BLEND_ONE, .DestBlend = D3D12_BLEND_ONE, .BlendOp = D3D12_BLEND_OP_MAX, .SrcBlendAlpha = D3D12_BLEND_ONE, .DestBlendAlpha = D3D12_BLEND_ONE, .BlendOpAlpha = D3D12_BLEND_OP_MAX, .LogicOp = D3D12_LOGIC_OP_NOOP, .RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL};

// ---- Settings' values ----

// Written on the presenting thread, read by the recording ones
int32_t SmaaEnable = 1;
int32_t SmaaPredication = 1;
int32_t SmaaT2x = 0;
float RcasSharpness = 0.f;
float BloomIntensity = 1.f;
int32_t GtaoEnable = 1;
int32_t GtvbaoEnable = 0;
int32_t HideUI = 0;
// Development knobs
int32_t LumaBloom = 1; // Against the game's glow pyramid
int32_t MipBias = 1;
int32_t ReactiveMask = 1;
float ReactiveScale = 1.f;
float WaterScale = 1.f;
float GtaoPower = 1.f;
float GtaoRadius = 0.f; // Meters, 0 for the game's
float GtaoHistoryWeight = 0.9f; // 0 turns the history off
int32_t GtaoDebugView = 0;
int32_t GtaoTemporal = 0; // 0: with DLAA or SMAA T2x, 1: off, 2: on

#if DEVELOPMENT
std::atomic<uint32_t> reactive_draws = 0; // Being counted
uint32_t frame_reactive_draws = 0; // The last frame's
#endif

// ---- What a recording thread remembers between draws ----

// The scene: the target of this thread's last draw, and its state since, from the game's barriers. What a color correct draw reads.
struct SceneWriter
{
   Surface surface;
   D3D12_RESOURCE_STATES state = RENDER_TARGET;
   uint64_t frame = Frames::NEVER; // Of the draw: the game may have destroyed an older frame's
};

// The offscreen particle buffers this thread cleared and didn't composite yet, with their state since
struct ParticleBuffer
{
   Surface surface;
   D3D12_RESOURCE_STATES state = RENDER_TARGET;
};

struct ParticleBuffers
{
   std::vector<ParticleBuffer> buffers;
   uint64_t frame = Frames::NEVER; // Of their clears
};

thread_local SceneWriter scene_writer;
thread_local ParticleBuffers particle_buffers;
// The list whose last draws are the water's, while the scene from before them is in "yk_water_scene"
thread_local const ID3D12GraphicsCommandList* water_list = nullptr;
// One glow chain records on one thread. A second view's glow is another thread's.
thread_local bool glow_chromatic = false; // Its levels are the chromatic aberration ones, which stay the game's
thread_local float glow_sigma = 1.7f; // Of its pass 1's kernel
// LumaData.CustomData1 of the draw being made, for the replacements that read it
thread_local std::optional<bool> draw_flag;

struct ListState
{
   bool gtao = false; // XeGTAO replaced the list's SSAO test, so the rest of the chain follows
};

Pass GetPasses(uint32_t pixel_shader)
{
   static const auto PASSES = [] {
      std::unordered_map<uint32_t, Pass> passes;
      const auto add = [&](std::span<const uint32_t> hashes, Pass pass) {
         for (const uint32_t hash : hashes)
            passes[hash] = passes[hash] | pass;
      };
      for (const auto& [hashes, pass] : Hashes::PASSES)
         add(hashes, pass);
      add(ObjectMotion::GetPixelShaders(), Pass::ObjectMotion);
      return passes;
   }();
   const auto found = PASSES.find(pixel_shader);
   return found != PASSES.end() ? found->second : Pass::None;
}

ListState* GetListState(ID3D12GraphicsCommandList* command_list)
{
   return Hooks::Lifetime::GetOrCreateStateCached<ListState>(command_list);
}

bool IsReadable(D3D12_RESOURCE_STATES state)
{
   return (state & PIXEL_READABLE) != 0;
}

void OnResourceBarrier(ID3D12GraphicsCommandList*, UINT count, const D3D12_RESOURCE_BARRIER* barriers)
{
   if (!scene_writer.surface.original && particle_buffers.buffers.empty())
      return;
   for (const D3D12_RESOURCE_BARRIER& barrier : std::span(barriers, count))
   {
      if (barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || (barrier.Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY))
         continue;
      const auto& transition = barrier.Transition;
      if (transition.pResource == scene_writer.surface.original)
         scene_writer.state = transition.StateAfter;
      for (ParticleBuffer& buffer : particle_buffers.buffers)
      {
         if (transition.pResource == buffer.surface.original)
            buffer.state = transition.StateAfter;
      }
   }
}

// Only the offscreen particle buffers are cleared to no color and full transmittance in their phase
void OnClearRenderTargetView(ID3D12GraphicsCommandList* command_list, D3D12_CPU_DESCRIPTOR_HANDLE view, const FLOAT color[4])
{
   if (color[0] != 0.f || color[1] != 0.f || color[2] != 0.f || color[3] != 1.f || OldEngine::GetPhase() != OldEngine::PARTICLE_PHASE)
      return;
   Microsoft::WRL::ComPtr<ID3D12Device> device;
   if (FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))))
      return;
   const DeviceData* const data = Devices::Find(device.Get());
   const Surface surface = Passes::GetSurface(view, /*resolve_mirror*/ true);
   if (!data || !data->game || !surface.resource)
      return;
   const uint64_t frame = data->game->frame.load(std::memory_order_relaxed);
   if (std::exchange(particle_buffers.frame, frame) != frame)
      particle_buffers.buffers.clear();
   std::erase_if(particle_buffers.buffers, [&](const ParticleBuffer& buffer) { return buffer.surface.original == surface.original; });
   particle_buffers.buffers.push_back({.surface = surface});
}

// ---- The camera ----

Matrix44D GetViewProjection(const OldEngine::CameraCapture& capture)
{
   Matrix44D view;
   Matrix44D projection;
   std::ranges::copy(capture.view, view.m.begin());
   std::ranges::copy(capture.projection, projection.m.begin());
   return (view * projection).GetTransposed();
}

struct Reprojection
{
   Matrix44D matrix; // Clip space to the frame before's, for column vectors. The identity without that frame.
   bool has_previous = false;
};

// For the motion vectors and the AO history, which must agree
Reprojection GetReprojection(const GameDeviceData& game, const Matrix44D& current, uint64_t frame)
{
   const auto& history = game.view_projections;
   std::shared_lock lock(history.mutex);
   const bool drawn = history.current_frame == frame; // This frame's motion vectors are already recorded
   if (!Frames::IsLast(drawn ? history.previous_frame : history.current_frame, frame))
      return {};
   return {(drawn ? history.previous : history.current) * current.GetInverted(), true};
}

void CopyMatrix(const Matrix44D& matrix, float* destination)
{
   std::ranges::transform(matrix.m, destination, [](double value) { return float(value); });
}

Camera MakeCamera(const OldEngine::CameraCapture& capture, const Matrix44D& view_projection, const Reprojection& reprojection, uint2 size)
{
   Camera fallback;
   fallback.vert_fov = 1.04719755f; // FSR fails without one
   Camera camera = MakeViewProjectionCamera(view_projection.m.data(), /*row_vectors*/ false, /*meters_per_unit*/ 1.0).value_or(fallback);
   camera.jitter_pixels = capture.jitter_pixels;
   camera.mvs_scale = {float(size.x), float(size.y)}; // They're UV deltas, previous minus current, without the jitter
   camera.camera_cut = !reprojection.has_previous;
   const Matrix44D clip_to_prev_clip = reprojection.matrix.GetTransposed(); // For row vectors
   const Matrix44D prev_clip_to_clip = clip_to_prev_clip.GetInverted();
   if (std::ranges::all_of(prev_clip_to_clip.m, [](double value) { return std::isfinite(value); }))
   {
      CopyMatrix(clip_to_prev_clip, camera.clip_to_prev_clip);
      CopyMatrix(prev_clip_to_clip, camera.prev_clip_to_clip);
   }
   return camera;
}

// ---- Object motion ----

// The prepass draw of an object that moves on its own, in the game's place. False if the game's has to run.
bool DrawObjectMotion(const Call& call, GameDeviceData& game, uint64_t frame)
{
   const ObjectMotion::Pair* const pair = ObjectMotion::FindPair(call.hashes[size_t(ShaderStage::Vertex)], call.hashes[size_t(ShaderStage::Pixel)]);
   if (!pair)
      return false;
   const Passes::BoundSurfaces& bound = GetBoundSurfaces(call.command_list);
   const bool is_scene = game.scene_depth.Holds(bound.depth);
   std::optional<ObjectMotion::World> world;
   if (const float* const constants = OldEngine::GetWorldConstants())
      std::copy_n(constants, world.emplace().size(), world->begin());

   // A static part or a new one keeps the camera motion, which is exact for it
   ObjectMotion::World previous_world = {};
   if (pair->rigid && (!world || !is_scene || !ObjectMotion::RigidEnabled || game.object_motion.MatchRigid(call, *world, frame, previous_world) != ObjectMotion::RigidMotion::Moving))
      return false;

   ObjectMotion::DrawInputs inputs = {.pair = pair,
      .world = world ? &*world : nullptr,
      .previous_world = &previous_world,
      .frame = frame,
      .target_count = bound.targets.render_target_count,
      .target = bound.targets.render_targets[0],
      .target_format = bound.color.format,
      .depth = is_scene ? bound.targets.depth : D3D12_CPU_DESCRIPTOR_HANDLE{}};
   // This frame's motion vector pass may already be recorded and have stamped the next frame. The GPU still runs this list before it.
   std::optional<Passes::Texture> motion;
   if (Frames::IsThisOrNext(game.object_motion_frame.load(std::memory_order_relaxed), frame))
      motion = Passes::FindTexture(call.command_list, "yk_object_motion"_h);
   if (motion && Passes::GetSize(*motion) == bound.color.size)
   {
      inputs.motion = motion->resource.Get();
      inputs.motion_target = motion->rtv;
   }
   return game.object_motion.Draw(call, inputs);
}

// ---- The reactive masks ----

// The coverage of the offscreen particle buffers this composite draw reads (those cleared since the last one and readable by now)
void DrawReactiveMask(const Call& call, GameDeviceData& game, uint64_t frame)
{
   if (particle_buffers.frame != frame || !Frames::IsThisOrNext(game.reactive_frame.load(std::memory_order_relaxed), frame))
      return;
   const auto mask = Passes::FindTexture(call.command_list, "yk_reactive"_h);
   if (!mask)
      return;
   const uint2 size = Passes::GetSize(*mask);
   const std::array<float, 3> constants = {float(size.x), float(size.y), ReactiveScale};
   std::erase_if(particle_buffers.buffers, [&](const ParticleBuffer& buffer) {
      if (!IsReadable(buffer.state))
         return false;
      const bool drawn = Passes::Draw(call.command_list, {.name = "Reactive mask", .shader = "YK_ReactiveMaskPS"_h, .sources = {buffer.surface.Read()}, .constants = ToConstants(constants), .blend = MAX_BLEND}, {.texture = {.resource = mask->resource.Get()}}, size);
#if DEVELOPMENT
      reactive_draws.fetch_add(drawn ? 1 : 0, std::memory_order_relaxed);
#endif
      return drawn;
   });
}

// The mask of what the water changed in the scene (its reflections have no motion vectors): the scene is copied before the first of its draws
// and compared at the first other draw after them. Before `scene_writer` takes the current draw. A second run of water draws in a frame
// replaces the first's mask.
void TrackWater(const Call& call, GameDeviceData& game, uint64_t frame, bool is_water)
{
   ID3D12GraphicsCommandList* const list = call.command_list;
   if (is_water == (water_list == list))
      return;
   water_list = nullptr;
   if (is_water)
   {
      const Surface& scene = GetBoundSurfaces(list).color;
      if (!ReactiveMask || !game.dlaa_active.load(std::memory_order_relaxed) || game.sr_type.load(std::memory_order_relaxed) == SR::Type::Dlss || !scene.resource)
         return;
      const auto before = Passes::GetTexture(list, "yk_water_scene"_h, scene.size, SCENE_FORMAT);
      if (!before)
         return;
      Transition(list, scene.resource, RENDER_TARGET, PIXEL_READABLE);
      if (Passes::Draw(list, {.name = "Water scene copy", .shader = Passes::COPY_PS, .sources = {scene.Read()}}, *before))
         water_list = list;
      Transition(list, scene.resource, PIXEL_READABLE, RENDER_TARGET);
      return;
   }

   const SceneWriter scene = scene_writer;
   if (!scene.surface.resource || scene.frame != frame)
      return;
   const auto before = Passes::FindTexture(list, "yk_water_scene"_h);
   const auto mask = Passes::GetTexture(list, "yk_water_mask"_h, scene.surface.size, DXGI_FORMAT_R8_UNORM);
   if (!before || !mask || Passes::GetSize(*before) != scene.surface.size)
      return;
   const D3D12_RESOURCE_STATES readable = IsReadable(scene.state) ? scene.state : PIXEL_READABLE;
   const std::array<float, 3> constants = {float(scene.surface.size.x), float(scene.surface.size.y), WaterScale};
   Transition(list, scene.surface.resource, scene.state, readable);
   if (Passes::Draw(list, {.name = "Water mask", .shader = "YK_WaterMaskPS"_h, .sources = {{.resource = before->resource.Get()}, scene.surface.Read()}, .constants = ToConstants(constants)}, *mask))
      game.water_frame.store(frame, std::memory_order_relaxed);
   Transition(list, scene.surface.resource, readable, scene.state);
}

// ---- The upscaler ----

// The masks the upscalers other than DLSS read, tagged for them. Returns the reactive one.
std::optional<Passes::Texture> TagMasks(const Call& call, GameDeviceData& game, uint64_t frame, uint2 size, SR::Type type)
{
   ID3D12GraphicsCommandList* const list = call.command_list;
   if (type == SR::Type::Dlss)
      return std::nullopt;
   // Always there, empty without particles: XeSS is created with or without one
   auto reactive = Passes::GetTexture(list, "yk_reactive"_h, size, DXGI_FORMAT_R8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, RENDER_TARGET);
   if (!reactive)
      return std::nullopt;
   // The frame before cleared it, unless it didn't get here
   if (reactive->created || game.reactive_frame.load(std::memory_order_relaxed) != frame)
      Passes::Clear(list, *reactive, {});
   auto water = ReactiveMask && Frames::IsThisOrLast(game.water_frame.load(std::memory_order_relaxed), frame) ? Passes::FindTexture(list, "yk_water_mask"_h) : std::nullopt;
   if (water && Passes::GetSize(*water) != size)
      water.reset();
   // Only FSR reads a transparency and composition mask. The reactive one suits the water too: it lowers the history.
   const bool is_fsr = type == SR::Type::Fsr3 || type == SR::Type::Fsr4;
   if (water && is_fsr)
      DB::TagResource(list, DB::Sr::TRANSPARENCY, water->resource.Get(), Passes::READABLE);
   else if (water)
   {
      Passes::Draw(list, {.name = "Water into the reactive mask", .shader = Passes::COPY_PS, .sources = {{.resource = water->resource.Get()}}, .blend = MAX_BLEND}, {.texture = {.resource = reactive->resource.Get()}}, size);
   }
   Transition(list, reactive->resource.Get(), RENDER_TARGET, Passes::READABLE);
   DB::TagResource(list, DB::Sr::REACTIVE, reactive->resource.Get(), Passes::READABLE);
   return reactive;
}

// The scene through the upscaler at its own resolution, back into the scene in place. The depth, motion vectors and camera are published.
void DrawUpscaler(const Call& call, GameDeviceData& game, uint64_t frame, const SceneWriter& scene)
{
   ID3D12GraphicsCommandList* const list = call.command_list;
   const uint2 size = scene.surface.size;
   const auto decoded = Passes::GetTexture(list, DB::Sr::COLOR, size, SCENE_FORMAT);
   const auto output = Passes::GetTexture(list, DB::Sr::OUTPUT, size, SCENE_FORMAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
   const auto exposure = Passes::GetTexture(list, DB::Sr::EXPOSURE, {1, 1}, DXGI_FORMAT_R32_FLOAT);
   if (!decoded || !output || !exposure)
      return;
   const D3D12_RESOURCE_STATES readable = IsReadable(scene.state) ? scene.state : PIXEL_READABLE; // The color correct reads it
   Transition(list, scene.surface.resource, scene.state, readable);
   bool drawn = false;
   if (Passes::Draw(list, {.name = "Upscaler decode", .shader = "YK_DecodePS"_h, .sources = {scene.surface.Read()}}, *decoded))
   {
      const SR::Type type = SR::GetActiveType(call.device);
      const auto reactive = TagMasks(call, game, frame, size, type);
      // The materials already applied the game's exposure, so it's our setting, which the color correct multiplies after the upscaler in the
      // same linear domain, on its HDR branch only (YKR_ColorCorrectHDR). Above 0: the upscalers divide by it.
      const float value = game.hdr_tonemap.load(std::memory_order_relaxed) ? std::max(cb_luma_global_settings.GameSettings.Exposure, 0.01f) : 1.f;
      Transition(list, exposure->resource.Get(), Passes::READABLE, RENDER_TARGET);
      Passes::Clear(list, *exposure, {value, value, value, value});
      Transition(list, exposure->resource.Get(), RENDER_TARGET, Passes::READABLE);

      DB::TagResource(list, DB::Sr::COLOR);
      DB::TagResource(list, DB::Sr::OUTPUT);
      DB::TagResource(list, DB::Sr::EXPOSURE);
      const bool reset = output->created || !Frames::IsLast(game.dlaa_drawn_frame.load(std::memory_order_relaxed), frame);
      drawn = SR::Draw(list, {.output_size = size, .render_size = size, .reset = reset});
      {
         // It leaves the targets and viewports as the upscaler set them
         Hooks::Scope::Guard scope;
         Draw::D3D12::Restore(list);
      }
      if (!drawn)
         game.sr_failed.store(type, std::memory_order_relaxed);
      if (reactive)
      {
#if DEVELOPMENT
         // For the dev tools, which read at present
         if (const auto view = Passes::GetTexture(list, "yk_reactive_view"_h, size, DXGI_FORMAT_R8_UNORM))
            Passes::Draw(list, {.name = "Reactive mask view", .shader = Passes::COPY_PS, .sources = {{.resource = reactive->resource.Get()}}}, *view);
#endif
         // For the next frame's particles
         Transition(list, reactive->resource.Get(), Passes::READABLE, RENDER_TARGET);
         Passes::Clear(list, *reactive, {});
         game.reactive_frame.store(frame + 1, std::memory_order_relaxed);
      }
   }
   if (drawn)
   {
      Transition(list, output->resource.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, Passes::READABLE);
      Transition(list, scene.surface.resource, readable, RENDER_TARGET);
      // Its alpha stays, which some color corrects read
      if (Passes::Draw(list, {.name = "Upscaler encode", .shader = "YK_EncodePS"_h, .sources = {{.resource = output->resource.Get()}}, .blend = Passes::RGB_ONLY}, scene.surface.Write(), size))
         game.dlaa_drawn_frame.store(frame, std::memory_order_relaxed);
      Transition(list, scene.surface.resource, RENDER_TARGET, readable);
      Transition(list, output->resource.Get(), Passes::READABLE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
   }
   Transition(list, scene.surface.resource, readable, scene.state);
}

// Before the frame's first color correct draw, which reads the scene: the motion vectors (the camera's from the depth copy, merged with the
// objects'), what the upscalers and frame generation read, then the upscaler. If anything is missing the scene stays as it is, and FXAA or
// SMAA run.
void DrawSceneInputs(const Call& call, GameDeviceData& game, uint64_t frame)
{
   ID3D12GraphicsCommandList* const list = call.command_list;
   const SceneWriter scene = scene_writer;
   const Passes::BoundSurfaces& bound = GetBoundSurfaces(list);
   if (!scene.surface.resource || scene.frame != frame || !bound.HasColor() || bound.color.original == scene.surface.original || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT ||
      game.dlaa_claimed_frame.exchange(frame, std::memory_order_relaxed) == frame)
      return;
   const uint2 size = scene.surface.size;
   const auto capture = OldEngine::GetCameraCapture();
   if (!capture || !Frames::IsThisOrLast(game.depth_copy_frame.load(std::memory_order_relaxed), frame))
      return;
   const Matrix44D view_projection = GetViewProjection(*capture);
   {
      auto& history = game.view_projections;
      std::scoped_lock lock(history.mutex);
      history.previous = std::exchange(history.current, view_projection);
      history.previous_frame = std::exchange(history.current_frame, frame);
   }
   const Reprojection reprojection = GetReprojection(game, view_projection, frame);
   // Before anything takes the entries' textures: another resolution drops them, the depth copy included. The next frame has one then.
   const Camera camera = MakeCamera(*capture, view_projection, reprojection, size);
   call.device_data->SetRenderResolution(size, &camera);

   const auto depth = Passes::FindTexture(list, DB::Scene::DEPTH);
   if (!depth || Passes::GetSize(*depth) != size)
      return;
   const auto motion_vectors = Passes::GetTexture(list, DB::Scene::MOTION_VECTORS, size, DXGI_FORMAT_R16G16_FLOAT);
   if (!motion_vectors)
      return;
   std::optional<Passes::Texture> object_motion;
   if (ObjectMotion::Enabled)
      object_motion = Passes::GetTexture(list, "yk_object_motion"_h, size, ObjectMotion::FORMAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, RENDER_TARGET);
   // Only what was written since the clear of the frame before counts
   const bool use_object_motion = object_motion && !object_motion->created && game.object_motion_frame.load(std::memory_order_relaxed) == frame;

   std::array<float, 22> constants = {float(size.x), float(size.y), use_object_motion ? 1.f : 0.f};
   CopyMatrix(reprojection.matrix, constants.data() + 4);
   constants[20] = capture->jitter_ndc.x;
   constants[21] = capture->jitter_ndc.y;
   if (use_object_motion)
      Transition(list, object_motion->resource.Get(), RENDER_TARGET, Passes::READABLE);
   const bool drawn = Passes::Draw(list, {.name = "Motion vectors", .shader = "YK_MotionVectorsPS"_h, .sources = {{.resource = depth->resource.Get()}, {.resource = use_object_motion ? object_motion->resource.Get() : depth->resource.Get()}}, .constants = ToConstants(constants)}, *motion_vectors);
   if (use_object_motion)
      Transition(list, object_motion->resource.Get(), Passes::READABLE, RENDER_TARGET);
   if (object_motion)
   {
      // For the next frame's draws
      Passes::Clear(list, *object_motion, {ObjectMotion::MARKER, ObjectMotion::MARKER, 0.f, 0.f});
      game.object_motion_frame.store(frame + 1, std::memory_order_relaxed);
   }
   if (!drawn)
      return;
   game.motion_vectors_frame.store(frame, std::memory_order_relaxed);
   DB::TagResource(list, DB::Scene::DEPTH);
   DB::TagResource(list, DB::Scene::MOTION_VECTORS);
   if (game.dlaa_active.load(std::memory_order_relaxed))
      DrawUpscaler(call, game, frame, scene);
}

// ---- Frame generation ----

// The scene without the HUD, once a frame: before the first draw of the world UI phase on the color correct's target (the anti-aliased
// scene), or before the copy of it that follows the phase if no HUD draws there. The engine resets the phase before that copy and uses its
// shaders for others too, so it's known by the draw before it on this thread, the last one into the scene. The brightness is the last
// ps_render_fb's, which only comes after the 2D: a frame late while a fade moves it, and wrong with the limited range output.
void DrawFrameGenerationScene(const Call& call, GameDeviceData& game, uint64_t frame, bool is_hud_phase, bool has_copy_shaders)
{
   ID3D12GraphicsCommandList* const list = call.command_list;
   const Surface target = GetBoundSurfaces(list).color;
   const auto scene = game.color_correct_target.Get(frame);
   if (!target.resource || !scene)
      return;
   const bool is_target = target.original == scene->original;
   const bool is_hud_draw = is_hud_phase && is_target;
   const bool is_copy = has_copy_shaders && !is_target && scene_writer.surface.original == scene->original && scene_writer.frame == frame;
   if (!is_hud_draw && !is_copy)
      return;
   std::array<float, 3> render_fb;
   {
      std::shared_lock lock(game.render_fb.mutex);
      if (!game.render_fb.known)
         return;
      render_fb = game.render_fb.constants;
   }
   if (game.hudless_claimed_frame.exchange(frame, std::memory_order_relaxed) == frame)
      return;
   const uint2 size = call.device_data->GetResolutions().output;
   const auto hudless = Passes::GetTexture(list, DB::Fg::HUDLESS, size, SCENE_FORMAT);
   if (!hudless)
      return;
   const auto& settings = cb_luma_global_settings;
   const float peak = settings.DisplayMode != DISPLAY_SDR ? settings.PeakWhiteNits / std::max(settings.UIPaperWhiteNits, 1.f) : 0.f;
   const std::array<float, 9> constants = {float(size.x), float(size.y), render_fb[0], render_fb[1], render_fb[2], peak, settings.UIPaperWhiteNits, settings.GameSettings.Dithering, float(settings.FrameIndex)};
   // The game made the scene readable for its copy
   if (is_hud_draw)
      Transition(list, scene->resource, RENDER_TARGET, PIXEL_READABLE);
   if (Passes::Draw(list, {.name = "Frame generation scene", .shader = "YK_FrameGenerationScenePS"_h, .sources = {scene->Read()}, .constants = ToConstants(constants)}, *hudless))
      DB::TagResource(list, DB::Fg::HUDLESS);
   if (is_hud_draw)
      Transition(list, scene->resource, PIXEL_READABLE, RENDER_TARGET);
}

// ---- Anti-aliasing at the game's FXAA ----

// SMAA T2x into the FXAA draw's target. False, for the 1x to run, without this frame's motion vectors or a texture.
bool DrawSmaaT2x(const Call& call, GameDeviceData& game, uint64_t frame, Passes::Smaa inputs, const Passes::PassTarget& target, uint2 size)
{
   ID3D12GraphicsCommandList* const list = call.command_list;
   // Recorded at the color correct, maybe on another thread
   if (!Frames::IsThisOrLast(game.motion_vectors_frame.load(std::memory_order_relaxed), frame))
      return false;
   const auto motion_vectors = Passes::FindTexture(list, DB::Scene::MOTION_VECTORS);
   if (!motion_vectors || Passes::GetSize(*motion_vectors) != size)
      return false;
   const std::array names = {"yk_t2x_0"_h, "yk_t2x_1"_h};
   const auto current = Passes::GetTexture(list, names[frame & 1], size, SCENE_FORMAT);
   const auto previous = Passes::GetTexture(list, names[(frame & 1) ^ 1], size, SCENE_FORMAT);
   if (!current || !previous)
      return false;
   // The first frame, or one after a gap, has no history: the resolve reads this one's blend twice
   const bool has_history = !current->created && !previous->created && Frames::IsLast(game.t2x_drawn_frame.load(std::memory_order_relaxed), frame);

   // A sample offset of (+0.25, +0.25) takes the area texture's subsample 1, (-0.25, -0.25) the 2
   const auto capture = OldEngine::GetCameraCapture();
   const float jitter = capture ? capture->jitter_pixels.x : 0.f;
   inputs.subsample = jitter == 0.f ? 0.f : jitter > 0.f ? 1.f
                                                         : 2.f;
   inputs.velocity = {.resource = motion_vectors->resource.Get()};
   Transition(list, current->resource.Get(), Passes::READABLE, RENDER_TARGET);
   const bool blended = Passes::DrawSmaa(list, inputs, {.texture = {.resource = current->resource.Get()}}, size);
   Transition(list, current->resource.Get(), RENDER_TARGET, Passes::READABLE);
   if (!blended)
      return false;

   const std::array<float, 4> constants = {float(size.x), float(size.y)};
   // The last source is the canvas, whose alpha the resolve keeps
   const auto resolve = [&](const auto&... into) { return Passes::Draw(list, {.name = "SMAA T2x resolve", .shader = "YK_SMAAT2xResolvePS"_h, .sources = {{.resource = current->resource.Get()}, {.resource = has_history ? previous->resource.Get() : current->resource.Get()}, inputs.velocity, inputs.color}, .constants = ToConstants(constants)}, into...); };
   bool drawn = false;
   if (RcasSharpness > 0.f)
   {
      // RCAS can't read the target it writes
      const auto resolved = Passes::GetTexture(list, "yk_t2x_resolved"_h, size, SCENE_FORMAT);
      drawn = resolved && resolve(*resolved) && Passes::DrawRcas(list, {.resource = resolved->resource.Get()}, target, size, RcasSharpness);
   }
   if (!drawn)
      drawn = resolve(target, size);
   if (drawn)
      game.t2x_drawn_frame.store(frame, std::memory_order_relaxed);
   return drawn;
}

DrawResult DrawAntiAliasing(const Call& call, GameDeviceData& game, uint64_t frame)
{
   ID3D12GraphicsCommandList* const list = call.command_list;
   const Passes::BoundSurfaces bound = GetBoundSurfaces(list);
   const auto input = game.fxaa_input.Get(frame);
   if (!input || !bound.HasColor() || bound.color.original == input->original)
      return DrawResult::None;
   const uint2 size = bound.color.size;
   const Passes::PassTarget target = bound.WriteColor();
   // The upscaler antialiased the scene: the canvas is copied, or sharpened as SMAA's output is
   if (game.dlaa_drawn_frame.load(std::memory_order_relaxed) == frame)
   {
      const bool drawn = (RcasSharpness > 0.f && Passes::DrawRcas(list, input->Read(), target, size, RcasSharpness)) ||
         Passes::Draw(list, {.name = "FXAA bypass", .shader = Passes::COPY_PS, .sources = {input->Read()}}, target, size);
      return drawn ? DrawResult::Replaced : DrawResult::None;
   }
   if (!SmaaEnable)
      return DrawResult::None;

   // The edge detection reads it unpredicated too, at no strength
   auto predication = Passes::FindTexture(list, "yk_predication"_h);
   const bool predicated = SmaaPredication && predication && Passes::GetSize(*predication) == size && Frames::IsThisOrLast(game.predication_frame.load(std::memory_order_relaxed), frame);
   if (!predication)
      predication = Passes::GetTexture(list, "yk_predication"_h, size, DXGI_FORMAT_R8_UNORM);
   if (!predication)
      return DrawResult::None;
   game.smaa_frame.store(frame, std::memory_order_relaxed);
   const Passes::Smaa inputs = {.color = input->Read(), .predication = {.resource = predication->resource.Get()}, .predicated = predicated};
   if (game.t2x_active.load(std::memory_order_relaxed) && game.t2x_claimed_frame.exchange(frame, std::memory_order_relaxed) != frame && DrawSmaaT2x(call, game, frame, inputs, target, size))
      return DrawResult::Replaced;
   if (RcasSharpness > 0.f)
   {
      if (const auto color = Passes::GetTexture(list, "yk_smaa_color"_h, size, SCENE_FORMAT))
      {
         Transition(list, color->resource.Get(), Passes::READABLE, RENDER_TARGET);
         const bool blended = Passes::DrawSmaa(list, inputs, {.texture = {.resource = color->resource.Get()}}, size);
         Transition(list, color->resource.Get(), RENDER_TARGET, Passes::READABLE);
         if (blended && Passes::DrawRcas(list, {.resource = color->resource.Get()}, target, size, RcasSharpness))
            return DrawResult::Replaced;
      }
   }
   return Passes::DrawSmaa(list, inputs, target, size) ? DrawResult::Replaced : DrawResult::None;
}

// ---- Ambient occlusion ----

// XeGTAO (Luma_YK_XeGTAO.hlsl) at fx_ssao_test, whose sources are the scene depth and the prepass normals, both readable there: copies of
// both, the depth pyramid, the main pass, the AO history (under a temporal anti-aliasing) and one or two denoisers into "yk_gtao_final". The
// camera is the main one's. False, with the game's SSAO to run, if anything is missing.
bool DrawXeGtao(const Call& call, GameDeviceData& game, uint64_t frame, const Surface& depth)
{
   constexpr uint32_t DEPTH_MIPS = 5;
   constexpr D3D12_RESOURCE_FLAGS UAV = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
   ID3D12GraphicsCommandList* const list = call.command_list;
   const uint2 size = depth.size;
   const auto normals = game.scene_normals.Get(frame);
   // Row vectors, right handed, standard Z
   const float* const projection = OldEngine::GetMainProjection();
   // The game's radius, as the engine wrote it for this draw
   const float* const pixel_constants = OldEngine::GetPixelConstants();
   if (!normals || normals->size != size || !projection || !pixel_constants || projection[0] == 0.f || projection[5] == 0.f || std::max(size.x, size.y) >> (DEPTH_MIPS - 1) == 0)
      return false;

   // Under a temporal anti-aliasing the noise moves every frame, for it and the history to average, and GT-VBAO takes one slice. Without one a
   // moving pattern would boil, so it's frozen and the AO is denoised twice.
   const bool temporal = GtaoTemporal ? GtaoTemporal == 2 : game.dlaa_active.load(std::memory_order_relaxed) || game.t2x_active.load(std::memory_order_relaxed);
   const bool gtvbao = GtvbaoEnable != 0;
   // The power that matches the darkening of the game's SSAO: 1.3 for XeGTAO, 1 for GT-VBAO, whose strength is its thickness
   std::array<float, 36> constants = {1.f / float(size.x), 1.f / float(size.y), projection[10], projection[14], 2.f / projection[0], -2.f / projection[5],
      (projection[8] - 1.f) / projection[0], (1.f + projection[9]) / projection[5], GtaoPower * (gtvbao ? 1.f : 1.3f), GtaoRadius, float(GtaoDebugView),
      temporal ? float(frame % 64) : 0.f, pixel_constants[8 * 4 + 2], pixel_constants[8 * 4 + 3], pixel_constants[10 * 4 + 2], pixel_constants[10 * 4 + 3]};

   std::scoped_lock lock(game.gtao_history.mutex); // Two views recorded at once would write the same textures
   const auto capture = OldEngine::GetCameraCapture();
   const bool use_history = temporal && GtaoHistoryWeight > 0.f && capture;
   std::array<std::optional<Passes::Texture>, 2> history;
   std::optional<Passes::Texture> object_motion;
   if (use_history)
   {
      history = {Passes::GetTexture(list, "yk_gtao_history_0"_h, size, DXGI_FORMAT_R16G16_FLOAT, UAV), Passes::GetTexture(list, "yk_gtao_history_1"_h, size, DXGI_FORMAT_R16G16_FLOAT, UAV)};
      if (!history[0] || !history[1])
         return false;
      // As the motion vectors' reprojection
      const Reprojection reprojection = GetReprojection(game, GetViewProjection(*capture), frame);
      CopyMatrix(reprojection.matrix, constants.data() + 16);
      constants[32] = capture->jitter_ndc.x;
      constants[33] = capture->jitter_ndc.y;
      const bool valid = reprojection.has_previous && Frames::IsLast(game.gtao_history.frame, frame) && !history[0]->created && !history[1]->created;
      constants[34] = valid ? GtaoHistoryWeight : 0.f;
      if (ObjectMotion::Enabled && Frames::IsThisOrNext(game.object_motion_frame.load(std::memory_order_relaxed), frame))
         object_motion = Passes::FindTexture(list, "yk_object_motion"_h);
      if (object_motion && Passes::GetSize(*object_motion) != size)
         object_motion.reset();
      constants[35] = object_motion ? 1.f : 0.f;
   }

   const auto depth_copy = Passes::GetTexture(list, "yk_gtao_depth"_h, size, DXGI_FORMAT_R32_FLOAT);
   const auto normals_copy = Passes::GetTexture(list, "yk_gtao_normals"_h, size, DXGI_FORMAT_R8G8B8A8_UNORM);
   const std::array working = {Passes::GetTexture(list, "yk_gtao_working_0"_h, size, DXGI_FORMAT_R8G8_UNORM, UAV), Passes::GetTexture(list, "yk_gtao_working_1"_h, size, DXGI_FORMAT_R8G8_UNORM, UAV)};
   const auto final = Passes::GetTexture(list, "yk_gtao_final"_h, size, DXGI_FORMAT_R8_UNORM, UAV);
   const D3D12_RESOURCE_DESC pyramid_desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = size.x, .Height = size.y, .DepthOrArraySize = 1, .MipLevels = UINT16(DEPTH_MIPS), .Format = DXGI_FORMAT_R32_FLOAT, .SampleDesc = {1, 0}, .Flags = UAV};
   const auto pyramid = Resources::Allocator::D3D12::AcquireTransient(list, pyramid_desc, Passes::READABLE);
   if (!depth_copy || !normals_copy || !working[0] || !working[1] || !final || !pyramid)
      return false;
   if (!Passes::Draw(list, {.name = "XeGTAO depth copy", .shader = Passes::COPY_PS, .sources = {depth.Read()}}, *depth_copy) ||
      !Passes::Draw(list, {.name = "XeGTAO normals copy", .shader = Passes::COPY_PS, .sources = {normals->Read()}}, *normals_copy))
      return false;

   // Each output is writable around its dispatch only, so the next one reads it complete
   const auto dispatch = [&](std::string_view name, uint64_t shader, std::initializer_list<PassTexture> sources, std::initializer_list<ID3D12Resource*> written, std::initializer_list<PassTexture> outputs, uint2 group) {
      for (ID3D12Resource* const resource : written)
         Transition(list, resource, Passes::READABLE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      const bool dispatched = Passes::Dispatch(list, {.name = name, .shader = shader, .sources = sources, .constants = ToConstants(constants)}, outputs, {(size.x + group.x - 1) / group.x, (size.y + group.y - 1) / group.y});
      for (ID3D12Resource* const resource : written)
         Transition(list, resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, Passes::READABLE);
      return dispatched;
   };
   const auto mip = [&](uint32_t index) { return PassTexture{.resource = pyramid.Get(), .first_mip = index, .mips = 1}; };
   const PassTexture depth_source = {.resource = depth_copy->resource.Get()};
   const std::array<PassTexture, 2> ao = {{{.resource = working[0]->resource.Get()}, {.resource = working[1]->resource.Get()}}};
   const uint64_t main_shader = !gtvbao ? "YK_GTAOMainCS"_h : temporal ? "YK_GTVBAOTemporalMainCS"_h
                                                                       : "YK_GTVBAOMainCS"_h;
   if (!dispatch("XeGTAO prefilter", "YK_GTAOPrefilterCS"_h, {depth_source}, {pyramid.Get()}, {mip(0), mip(1), mip(2), mip(3), mip(4)}, {16, 16}) ||
      !dispatch("XeGTAO main pass", main_shader, {{.resource = pyramid.Get()}, {.resource = normals_copy->resource.Get()}}, {ao[0].resource}, {ao[0]}, {8, 8}))
      return false;
   uint32_t source = 0; // Of the working ones, what the next pass reads
   if (use_history)
   {
      const uint32_t next = game.gtao_history.index ^ 1;
      const PassTexture next_history = {.resource = history[next]->resource.Get()};
      // The patched draws' target rests as a render target. The depth stands in for it when it isn't read.
      if (object_motion)
         Transition(list, object_motion->resource.Get(), RENDER_TARGET, Passes::READABLE);
      const bool dispatched = dispatch("XeGTAO history", "YK_GTAOHistoryCS"_h, {ao[0], {.resource = history[next ^ 1]->resource.Get()}, object_motion ? PassTexture{.resource = object_motion->resource.Get()} : depth_source, depth_source}, {ao[1].resource, next_history.resource}, {ao[1], next_history}, {8, 8});
      if (object_motion)
         Transition(list, object_motion->resource.Get(), Passes::READABLE, RENDER_TARGET);
      if (!dispatched)
         return false;
      game.gtao_history.index = next;
      game.gtao_history.frame = frame;
      source = 1;
   }
   // The temporal mode skips the first denoiser (as Intel's with TAA), unless the history already averaged the noise
   if (!temporal || use_history)
   {
      if (!dispatch("XeGTAO denoise", "YK_GTAODenoiseCS"_h, {ao[source]}, {ao[source ^ 1].resource}, {ao[source ^ 1]}, {16, 8}))
         return false;
      source ^= 1;
   }
   return dispatch("XeGTAO last denoise", "YK_GTAOLastDenoiseCS"_h, {ao[source]}, {final->resource.Get()}, {{.resource = final->resource.Get()}}, {16, 8});
}

// ---- Bloom ----

// Luma Bloom (Luma_YK_Bloom.hlsl) in place of ps_glow_pass2: the glow's level 0 with that pass's weights folded in, blurred at pass 1's sigma
// over the game's 4 levels, and the sum of them into its target. False, with the game's draw to run, if anything is missing.
bool DrawLumaBloom(const Call& call, GameDeviceData& game, uint64_t frame)
{
   ID3D12GraphicsCommandList* const list = call.command_list;
   const Passes::BoundSurfaces bound = GetBoundSurfaces(list);
   const auto level_0 = game.glow_level_0.Get(frame);
   const float* const weights = OldEngine::GetPixelConstants(); // The stage's c_ps_user[0]
   if (!weights || !level_0 || !bound.HasColor() || bound.color.original == level_0->original)
      return false;
   const auto input = Passes::GetTexture(list, "yk_bloom_input"_h, level_0->size, SCENE_FORMAT);
   if (!input)
      return false;
   const float weight_scale = std::max({weights[0], weights[1], weights[2], weights[3], 1e-4f});
   const auto get_constants = [&](uint2 size) { return std::array<float, 8>{float(size.x), float(size.y), weight_scale, BloomIntensity, weights[0], weights[1], weights[2], weights[3]}; };
   // Pass 2 reads the level, so it's readable here
   const auto fold = get_constants(level_0->size);
   if (!Passes::Draw(list, {.name = "Bloom fold", .shader = "YK_GlowFoldPS"_h, .sources = {level_0->Read()}, .constants = ToConstants(fold)}, *input))
      return false;
   const PassTexture source = {.resource = input->resource.Get()};
   ID3D12Resource* const levels = Passes::DrawBloomLevels(list, source, level_0->size, glow_sigma);
   if (!levels)
      return false;
   const auto sum = get_constants(bound.color.size);
   return Passes::Draw(list, {.name = "Bloom composite", .shader = "YK_GlowSumPS"_h, .sources = {source, {.resource = levels}}, .constants = ToConstants(sum)}, bound.WriteColor(), bound.color.size);
}

// The glow added onto the scene in place of the game's blend. Always, not only for Bloom Intensity: the fp16 scene lost the 8 bit cap of the
// game's additive blend. False, with the game's draw to run, for another draw of the same shader or if anything is missing.
bool DrawGlowComposite(const Call& call, GameDeviceData& game, uint64_t frame)
{
   ID3D12GraphicsCommandList* const list = call.command_list;
   const Passes::BoundSurfaces bound = GetBoundSurfaces(list);
   const auto glow = game.glow_target.Get(frame);
   if (!glow || !bound.HasColor() || bound.color.original == glow->original)
      return false;
   const auto pipeline = Shaders::Variants::D3D12::GetBoundPipeline(list);
   const auto state = pipeline.tracked && pipeline.tracked->desc ? Shaders::Database::D3D12::GetGraphicsState(*pipeline.tracked->desc) : std::nullopt;
   if (!state)
      return false;
   const D3D12_RENDER_TARGET_BLEND_DESC& blend = state->blend.RenderTarget[0];
   if (!blend.BlendEnable || blend.SrcBlend != D3D12_BLEND_ONE || blend.DestBlend != D3D12_BLEND_ONE)
      return false;
   const float intensity = LumaBloom ? BloomIntensity : 1.f;
   if (intensity <= 0.f)
      return true;
   const uint2 size = bound.color.size;
   const auto scene = Passes::GetTexture(list, "yk_glow_scene"_h, size, bound.color.resource->GetDesc().Format);
   if (!scene)
      return false;
   Transition(list, bound.color.resource, RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
   Transition(list, scene->resource.Get(), Passes::READABLE, D3D12_RESOURCE_STATE_COPY_DEST);
   {
      Hooks::Scope::Guard scope;
      list->CopyResource(scene->resource.Get(), bound.color.resource);
   }
   Transition(list, scene->resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST, Passes::READABLE);
   Transition(list, bound.color.resource, D3D12_RESOURCE_STATE_COPY_SOURCE, RENDER_TARGET);
   const std::array<float, 4> constants = {float(size.x), float(size.y), cb_luma_global_settings.DisplayMode == DISPLAY_HDR ? 1.f : 0.f, intensity};
   return Passes::Draw(list, {.name = "Bloom apply", .shader = "YK_GlowApplyPS"_h, .sources = {glow->Read(), {.resource = scene->resource.Get(), .format = bound.color.format}}, .constants = ToConstants(constants)}, bound.WriteColor(), size);
}

// The sigma of ps_glow_pass1's kernel, one for all of its draws: c_ps_user[1..3].x weigh the tap pairs at +-0.5, 1.5 and 2.5 source texels,
// all on texel centers as every draw halves one axis. The same variance is DrawBloomLevels'.
void ReadGlowSigma()
{
   const float* const constants = OldEngine::GetPixelConstants();
   if (!constants)
      return;
   const float w0 = constants[4];
   const float w1 = constants[8];
   const float w2 = constants[12];
   const float sum = w0 + w1 + w2;
   if (sum > 0.f)
      glow_sigma = std::sqrt((0.25f * w0 + 2.25f * w1 + 6.25f * w2) / sum);
}

DrawResult OnGlow(const Call& call, GameDeviceData& game, uint64_t frame, Pass passes)
{
   const Surface& color = GetBoundSurfaces(call.command_list).color;
   if (Has(passes, Pass::GlowPass0))
   {
      glow_chromatic = false;
      if (LumaBloom)
         game.glow_level_0.Latch(color, frame);
      return DrawResult::None;
   }
   if (Has(passes, Pass::GlowPass1))
   {
      if (!LumaBloom)
         return DrawResult::None;
      ReadGlowSigma();
      // The levels are Luma Bloom's while it draws, from the frame before on too: the frame it starts in keeps the game's
      return Frames::IsThisOrLast(game.bloom_frame.load(std::memory_order_relaxed), frame) ? DrawResult::Skip : DrawResult::None;
   }
   if (Has(passes, Pass::GlowPass1Chromatic))
   {
      glow_chromatic = true;
      return DrawResult::None;
   }
   if (Has(passes, Pass::GlowPass2 | Pass::GlowPass2_5))
   {
      // A second view's glow, on another thread, isn't the composite's source. It's drawn after its phase ended, the main view's within one.
      // An unknown build has no phases and takes both.
      if (!OldEngine::IsKnownBuild() || OldEngine::GetPhase() != OldEngine::UNKNOWN_PHASE)
         game.glow_target.Latch(color, frame);
      if (!LumaBloom || !Has(passes, Pass::GlowPass2) || glow_chromatic || !DrawLumaBloom(call, game, frame))
         return DrawResult::None;
      game.bloom_frame.store(frame, std::memory_order_relaxed);
      return DrawResult::Replaced;
   }
   return DrawGlowComposite(call, game, frame) ? DrawResult::Replaced : DrawResult::None;
}

// ---- The game's draws ----

// The SSAO chain and the low resolution depth draw: what reads the scene depth while it's complete and readable
DrawResult OnSceneDepthRead(const Call& call, GameDeviceData& game, uint64_t frame, Pass passes, bool motion_active)
{
   ID3D12GraphicsCommandList* const list = call.command_list;
   ListState* const list_state = GetListState(list);
   const bool is_test = Has(passes, Pass::SsaoTest);
   // Every test starts a chain of its own: one XeGTAO doesn't replace must not inherit an older one's skips
   if (is_test && list_state)
      list_state->gtao = false;
   // No predication under the upscaler, where SMAA doesn't run (a frame it can't draw gets SMAA without it)
   const bool draw_predication = Has(passes, Pass::Ssao) && SmaaEnable && SmaaPredication && !game.dlaa_active.load(std::memory_order_relaxed);
   const bool copy_depth = Has(passes, Pass::DepthCopy) && motion_active;
   const bool draw_gtao = is_test && GtaoEnable;
   if (draw_predication || copy_depth || draw_gtao)
   {
      const auto depth = game.scene_depth.Get(frame);
      if (!depth)
         return DrawResult::None;
      game.depth_size.store((uint64_t(depth->size.x) << 32) | depth->size.y, std::memory_order_relaxed);
      if (draw_predication)
      {
         // The tolerance: 2% of the view depth
         const std::array<float, 4> constants = {float(depth->size.x), float(depth->size.y), 0.02f, 0.f};
         const auto predication = Passes::GetTexture(list, "yk_predication"_h, depth->size, DXGI_FORMAT_R8_UNORM);
         if (predication && Passes::Draw(list, {.name = "SMAA predication", .shader = "YK_SMAAPredicationPS"_h, .sources = {depth->Read()}, .constants = ToConstants(constants)}, *predication))
            game.predication_frame.store(frame, std::memory_order_relaxed);
      }
      if (copy_depth)
      {
         const auto copy = Passes::GetTexture(list, DB::Scene::DEPTH, depth->size, DXGI_FORMAT_R32_FLOAT);
         if (copy && Passes::Draw(list, {.name = "Depth copy", .shader = Passes::COPY_PS, .sources = {depth->Read()}}, *copy))
            game.depth_copy_frame.store(frame, std::memory_order_relaxed);
      }
      if (draw_gtao && list_state && DrawXeGtao(call, game, frame, *depth))
      {
         list_state->gtao = true;
         game.gtao_frame.store(frame, std::memory_order_relaxed);
         return DrawResult::Replaced;
      }
      return DrawResult::None;
   }

   // The rest of the game's SSAO, on a list where XeGTAO replaced its test
   if (!list_state || !list_state->gtao)
      return DrawResult::None;
   if (Has(passes, Pass::SsaoFilter))
      return DrawResult::Skip;
   if (!Has(passes, Pass::SsaoUpsampling))
      return DrawResult::None;
   list_state->gtao = false;
   const Passes::BoundSurfaces bound = GetBoundSurfaces(list);
   const auto ao = Passes::FindTexture(list, "yk_gtao_final"_h);
   // If it can't, the game's upsampling reads its blur target, which the skipped blurs left as an older frame's
   if (!ao || !bound.HasColor() || Passes::GetSize(*ao) != bound.color.size ||
      !Passes::Draw(list, {.name = "XeGTAO apply", .shader = "YK_GTAOApplyPS"_h, .sources = {{.resource = ao->resource.Get()}}, .blend = Passes::ALPHA_ONLY}, bound.WriteColor(), bound.color.size))
      return DrawResult::None;
   return DrawResult::Replaced;
}

// Hide Gameplay UI: the draws of the phases after FXAA. The screen effects, the copy between them, ps_render_fb and the videos stay.
bool IsHiddenUi(Pass passes, bool has_copy_shaders)
{
   if (!HideUI || OldEngine::IsInScreenEffect() || Has(passes, Pass::HudPhaseKept))
      return false;
   const uint32_t phase = OldEngine::GetPhase();
   return phase == OldEngine::UI_PHASE || (phase == OldEngine::WORLD_UI_PHASE && !has_copy_shaders);
}

// Whether the plain copy is the color correct of a stage without a grade: among the post effects, into a target of the scene's size
bool IsUngradedColorCorrect(const Call& call, const GameDeviceData& game, uint64_t frame)
{
   if (OldEngine::GetPhase() != OldEngine::POST_EFFECTS_PHASE)
      return false;
   const auto depth = game.scene_depth.Get(frame);
   const Surface& color = GetBoundSurfaces(call.command_list).color;
   return depth && color.resource && color.size == depth->size;
}

DrawResult OnDrawOrDispatch(const Call& call)
{
   draw_flag.reset();
   if (!call.draw || !call.device_data || !call.device_data->game)
      return DrawResult::None;
   GameDeviceData& game = *call.device_data->game;
   const uint64_t frame = game.frame.load(std::memory_order_relaxed);
   const Pass passes = GetPasses(call.hashes[size_t(ShaderStage::Pixel)]);
   const bool has_copy_shaders = Has(passes, Pass::PlainCopy) && call.hashes[size_t(ShaderStage::Vertex)] == Hashes::DEPTH_2D_COPY_VS;
   if (IsHiddenUi(passes, has_copy_shaders))
      return DrawResult::Skip;

   const bool is_direct = call.command_list->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT; // Our passes can't record in a bundle
   const bool fg_active = game.fg_active.load(std::memory_order_relaxed);
   const bool motion_active = game.dlaa_active.load(std::memory_order_relaxed) || game.t2x_active.load(std::memory_order_relaxed) || fg_active;
   if (fg_active && is_direct && game.hudless_claimed_frame.load(std::memory_order_relaxed) != frame)
   {
      const bool is_hud_phase = OldEngine::GetPhase() == OldEngine::WORLD_UI_PHASE;
      if (is_hud_phase || has_copy_shaders)
         DrawFrameGenerationScene(call, game, frame, is_hud_phase, has_copy_shaders);
   }
   if (Has(passes, Pass::RenderFB | Pass::RenderFBD93))
   {
      const float* const constants = OldEngine::GetPixelConstants();
      std::scoped_lock lock(game.render_fb.mutex);
      if (constants)
         std::copy_n(constants, game.render_fb.constants.size(), game.render_fb.constants.begin());
      game.render_fb.known = constants && Has(passes, Pass::RenderFB);
   }

   const Passes::BoundSurfaces& bound = GetBoundSurfaces(call.command_list);
   const bool is_ungraded = Has(passes, Pass::ColorCorrectUngraded) && IsUngradedColorCorrect(call, game, frame);
   if (is_ungraded || Has(passes, Pass::ColorCorrect))
   {
      // The last pass of the scene's post effects
      call.device_data->MarkPass(PassMarker::MainPostProcessing);
      game.color_correct_target.Latch(bound.color, frame);
      if (motion_active)
         DrawSceneInputs(call, game, frame);
   }
   if (motion_active)
   {
      if (is_direct)
         TrackWater(call, game, frame, Has(passes, Pass::Water));
      // What the next draw on this list may read as the scene
      if (bound.HasColor())
         scene_writer = {.surface = bound.color, .frame = frame};
   }
   if (passes == Pass::None)
      return DrawResult::None;

   if (Has(passes, Pass::ParticleComposite) && ReactiveMask && is_direct)
      DrawReactiveMask(call, game, frame);

   const bool is_prepass = Has(passes, Pass::DepthPrepass);
   const bool is_pair = Has(passes, Pass::ObjectMotion) && ObjectMotion::FindPair(call.hashes[size_t(ShaderStage::Vertex)], call.hashes[size_t(ShaderStage::Pixel)]);
   if (is_prepass || is_pair)
   {
      game.scene_depth.Latch(bound.depth, frame);
      // The hair's pair draws into another target of the same size and format on another thread, which isn't normals
      if (is_prepass)
         game.scene_normals.Latch(bound.color, frame);
      return motion_active && ObjectMotion::Enabled && is_pair && DrawObjectMotion(call, game, frame) ? DrawResult::Replaced : DrawResult::None;
   }

   if (is_direct)
   {
      if (Has(passes, Pass::Ssao | Pass::SsaoTest | Pass::DepthCopy | Pass::SsaoFilter | Pass::SsaoUpsampling))
         return OnSceneDepthRead(call, game, frame, passes, motion_active);
      if (Has(passes, Pass::GlowPass0 | Pass::GlowPass1 | Pass::GlowPass1Chromatic | Pass::GlowPass2 | Pass::GlowPass2_5 | Pass::PlainCopy))
      {
         if (const DrawResult result = OnGlow(call, game, frame, passes); result != DrawResult::None)
            return result;
      }
      if (Has(passes, Pass::FxaaInput))
      {
         game.fxaa_input.Latch(bound.color, frame);
         return DrawResult::None;
      }
      if (Has(passes, Pass::Fxaa))
         return DrawAntiAliasing(call, game, frame);
   }

   // What the replacements read in LumaData.CustomData1
   if (Has(passes, Pass::VanillaSceneSource))
      draw_flag = bound.color.format == DXGI_FORMAT_B8G8R8A8_UNORM || bound.color.format == DXGI_FORMAT_R8G8B8A8_UNORM || bound.color.format == DXGI_FORMAT_R32_FLOAT; // Not an upgraded target
   else if (Has(passes, Pass::ColorCorrectUngraded))
      draw_flag = is_ungraded;
   else if (Has(passes, Pass::ScreenEffectColor))
      draw_flag = OldEngine::IsInScreenEffect() && OldEngine::GetPhase() == OldEngine::UI_PHASE; // Over the canvas that is pre-scaled to the UI paper white
   return DrawResult::None;
}

void UpdateInstanceData(CB::LumaInstanceData& data, const GameDeviceData*, const Resolutions&)
{
   if (draw_flag)
      data.CustomData1 = *draw_flag ? 1 : 0;
}

// ---- Present ----

// The textures of a mode that stopped drawing go, e.g. DLAA, SMAA and T2x picked in turn
void ReleaseIdleTextures(ID3D12Device* device, GameDeviceData& game, uint64_t frame, bool motion_active)
{
   const auto end_idle = [frame](std::atomic<uint64_t>& stamp) {
      const uint64_t last = stamp.load(std::memory_order_relaxed);
      if (last == Frames::NEVER || last + IDLE_FRAMES >= frame)
         return false;
      stamp.store(Frames::NEVER, std::memory_order_relaxed);
      return true;
   };
   if (!motion_active && end_idle(game.motion_vectors_frame))
   {
      Passes::ReleaseTextures(device, {"yk_object_motion"_h, "yk_reactive"_h, "yk_water_scene"_h, "yk_water_mask"_h, DB::Scene::DEPTH, DB::Scene::MOTION_VECTORS, DB::Sr::COLOR, DB::Sr::OUTPUT, DB::Sr::EXPOSURE});
#if DEVELOPMENT
      Passes::ReleaseTextures(device, {"yk_reactive_view"_h});
#endif
      game.object_motion_frame.store(Frames::NEVER, std::memory_order_relaxed);
      game.reactive_frame.store(Frames::NEVER, std::memory_order_relaxed);
      game.water_frame.store(Frames::NEVER, std::memory_order_relaxed);
      game.object_motion.Release();
   }
   if (end_idle(game.t2x_drawn_frame))
      Passes::ReleaseTextures(device, {"yk_t2x_0"_h, "yk_t2x_1"_h, "yk_t2x_resolved"_h});
   if (end_idle(game.predication_frame))
      Passes::ReleaseTextures(device, {"yk_predication"_h});
   if (end_idle(game.smaa_frame))
      Passes::ReleaseTextures(device, {"yk_smaa_edges"_h, "yk_smaa_weights"_h, "yk_smaa_color"_h});
   if (end_idle(game.gtao_frame))
      Passes::ReleaseTextures(device, {"yk_gtao_depth"_h, "yk_gtao_normals"_h, "yk_gtao_working_0"_h, "yk_gtao_working_1"_h, "yk_gtao_history_0"_h, "yk_gtao_history_1"_h, "yk_gtao_final"_h});
   if (end_idle(game.bloom_frame))
      Passes::ReleaseTextures(device, {"yk_bloom_input"_h});
}

// Decides the next frame
void OnPresent(DeviceData& data, IDXGISwapChain*)
{
   auto* const* const device = std::get_if<ID3D12Device*>(&data.device);
   if (!device || !*device || !data.game)
      return;
   static std::once_flag hooks_installed;
   std::call_once(hooks_installed, OldEngine::InstallHooks);

   GameDeviceData& game = *data.game;
   const uint64_t frame = game.frame.load(std::memory_order_relaxed);
   const SR::Type provider = SR::GetActiveType(*device);
   if (provider != game.sr_failed.load(std::memory_order_relaxed))
      game.sr_failed.store(SR::Type::None, std::memory_order_relaxed);
   const bool can_fill = Settings::IsEnabled() && OldEngine::HasProjectionHook();
   const bool dlaa_active = can_fill && SR::IsActive() && provider != SR::Type::None && game.sr_failed.load(std::memory_order_relaxed) == SR::Type::None;
   // T2x needs the motion vectors and the jitter too
   const bool t2x_active = can_fill && !dlaa_active && SmaaEnable && SmaaT2x;
   const bool fg_active = can_fill && FG::ShouldGenerate();
   const bool motion_active = dlaa_active || t2x_active || fg_active;
   game.sr_type.store(provider, std::memory_order_relaxed);
   game.dlaa_active.store(dlaa_active, std::memory_order_relaxed);
   game.t2x_active.store(t2x_active, std::memory_order_relaxed);
   game.fg_active.store(fg_active, std::memory_order_relaxed);
   game.hdr_tonemap.store(cb_luma_global_settings.DisplayMode == DISPLAY_HDR && Settings::Get<int32_t>("Defines.TONEMAP_TYPE") >= 1, std::memory_order_relaxed);

   // The jitter follows the draws that resolve it: in a frame they can't draw (a menu without a scene) FXAA would show it
   OldEngine::CameraFrame camera = {.motion_active = motion_active};
   const uint64_t depth_size = game.depth_size.load(std::memory_order_relaxed);
   const uint2 size = {uint32_t(depth_size >> 32), uint32_t(depth_size)};
   if (size.x && size.y)
   {
      if (t2x_active && game.t2x_drawn_frame.load(std::memory_order_relaxed) == frame)
      {
         const float offset = (frame & 1) ? 0.25f : -0.25f;
         camera.jitter_pixels = {offset, offset};
      }
      else if (dlaa_active && game.dlaa_drawn_frame.load(std::memory_order_relaxed) == frame)
      {
         const int phase = int(frame % uint64_t(std::max(SR::GetJitterPhases(*device), 1)));
         camera.jitter_pixels = {SR::HaltonSequence(phase, 2), SR::HaltonSequence(phase, 3)};
      }
      camera.jitter_ndc = {camera.jitter_pixels.x * 2.f / float(size.x), camera.jitter_pixels.y * -2.f / float(size.y)};
   }
   OldEngine::SetCameraFrame(camera);
   // The upscalers' mip bias at native resolution. XeSS wants none there.
   Resources::Samplers::SetLodBias(data.device, dlaa_active && MipBias && provider != SR::Type::XeSS ? -1.f : 0.f);

   ReleaseIdleTextures(*device, game, frame, motion_active);
#if DEVELOPMENT
   for (size_t i = 0; i < ObjectMotion::counts.size(); i++)
      ObjectMotion::frame_counts[i] = ObjectMotion::counts[i].exchange(0, std::memory_order_relaxed);
   frame_reactive_draws = reactive_draws.exchange(0, std::memory_order_relaxed);
#endif
   game.frame.store(frame + 1, std::memory_order_relaxed);
}

// ---- Settings ----

using Settings::Range;
using Settings::Setting;
using Settings::Sources::Binding;

// For what lasts a session
Settings::Value KeepDefault(const Setting& setting, const Settings::Value&)
{
   return setting.default_value;
}

// They act on the HDR tonemap only
bool IsHdr()
{
   return cb_luma_global_settings.DisplayMode != DISPLAY_SDR;
}

#if DEVELOPMENT || TEST
constexpr Settings::Visibility TESTERS = Settings::Visibility::Test;
#endif
#if DEVELOPMENT
constexpr std::string_view GTAO_DEBUG_VIEWS[] = {"Off", "Depth gradient", "Normals", "AO x8", "Edges"};
constexpr std::string_view GTAO_TEMPORAL_MODES[] = {"Auto (DLAA/SMAA T2x)", "Off (frozen, 2 denoise passes)", "On (frame % 64, AO history)"};
#endif

const Setting SETTINGS[] = {
   {
      .key = "SMAAEnable",
      .label = "SMAA Enable",
      .tooltip = "Replaces the game's FXAA with SMAA (requires FXAA Quality enabled in the game's graphics settings; not used with DLSS/FSR/XeSS or Luma TAA).",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = true,
      .source = Binding{&SmaaEnable},
      .live = true,
   },
   {
      .key = "SMAAT2x",
      .label = "SMAA T2x",
      .tooltip = "Smoother edges and less shimmering, by blending each frame with the previous one.\nCan look slightly softer in motion. Not used with DLSS/FSR/XeSS or Luma TAA.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = false,
      .source = Binding{&SmaaT2x},
      .live = true,
   },
   {
      .key = "RCASSharpness",
      .label = "RCAS Sharpness",
      .tooltip = "Sharpening applied on top of anti-aliasing (0 = off; requires FXAA Quality enabled in the game's graphics settings).",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = 0.f,
      .range = Range{0.f, 1.f},
      .source = Binding{&RcasSharpness},
      .live = true,
   },
#if DEVELOPMENT
   {
      .key = "SMAAPredication",
      .label = "SMAA Predication",
      .tooltip = "Finds edges by geometry (scene depth) instead of by brightness alone (needs the game's SSAO draw, which cutscenes may lack).",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&SmaaPredication},
      .live = true,
      .save_value = KeepDefault,
   },
#endif
   {
      .key = "Exposure",
      .label = "Exposure",
      .tooltip = "Overall image brightness (1 = vanilla).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.Exposure},
      .live = true,
      .is_visible = IsHdr,
   },
   {
      .key = "Contrast",
      .label = "Contrast",
      .tooltip = "Overall image contrast, HDR only (1 = vanilla).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.Contrast},
      .live = true,
      .is_visible = IsHdr,
   },
   {
      .key = "Saturation",
      .label = "Saturation",
      .tooltip = "Color saturation, HDR only (1 = vanilla).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.Saturation},
      .live = true,
      .is_visible = IsHdr,
   },
   {
      .key = "HighlightDechroma",
      .label = "Highlights Desaturation",
      .tooltip = "How far the brightest sources fade to neutral white, HDR only (0 = keep color at any brightness).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 0.f,
      .range = Range{0.f, 1.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.HighlightDechroma},
      .live = true,
      .is_visible = IsHdr,
   },
   {
      .key = "ColorGradingIntensity",
      .label = "Color Grading Intensity",
      .tooltip = "Strength of the game's own color grading (1 = vanilla, 0 = neutral).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 1.f,
      .range = Range{0.f, 1.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.ColorGradingIntensity},
      .live = true,
   },
   {
      .key = "BloomIntensity",
      .label = "Bloom Intensity",
      .tooltip = "Bloom strength (1 = vanilla, 0 = none).",
      .category = "Bloom",
      .game_table = "Bloom",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&BloomIntensity},
      .live = true,
   },
   {
      .key = "GTAOEnable",
      .label = "XeGTAO Enable",
      .tooltip = "Replaces the game's SSAO with XeGTAO (cleaner, more accurate ambient occlusion).",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .default_value = true,
      .source = Binding{&GtaoEnable},
      .live = true,
   },
   {
      .key = "GTVBAOEnable",
      .label = "GT-VBAO Enable",
      .tooltip = "Replaces XeGTAO's occlusion with GT-VBAO (less dark halo around thin objects). Needs XeGTAO Enable.",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .default_value = false,
      .source = Binding{&GtvbaoEnable},
      .live = true,
   },
#if DEVELOPMENT || TEST
   {
      .key = "GTAOPower",
      .label = "GTAO Final Value Power",
      .tooltip = "Primary darkness dial (higher = darker AO).",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .visibility = TESTERS,
      .default_value = 1.f,
      .range = Range{0.3f, 4.5f},
      .source = Binding{&GtaoPower},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "GTAORadius",
      .label = "GTAO Radius Override",
      .tooltip = "0 = the game's own SSAO radius; > 0 overrides it, in meters.",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .visibility = TESTERS,
      .default_value = 0.f,
      .range = Range{0.f, 5.f},
      .format = "%.3f",
      .source = Binding{&GtaoRadius},
      .live = true,
      .save_value = KeepDefault,
   },
#endif
#if DEVELOPMENT
   {
      .key = "GTAODebugView",
      .label = "GTAO Debug View",
      .tooltip = "Draws diagnostics into the AO the materials multiply their ambient light by. Depth gradient flat or blocky = wrong input;\nNormals: camera-facing surfaces bright; AO x8 = spot broad over-occlusion.",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .visibility = Settings::Visibility::Development,
      .default_value = 0,
      .enum_labels = GTAO_DEBUG_VIEWS,
      .source = Binding{&GtaoDebugView},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "GTAOTemporal",
      .label = "GTAO Temporal Noise",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .visibility = Settings::Visibility::Development,
      .default_value = 0,
      .enum_labels = GTAO_TEMPORAL_MODES,
      .source = Binding{&GtaoTemporal},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "GTAOHistoryWeight",
      .label = "GTAO History Weight",
      .tooltip = "0 turns the AO history off.",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .visibility = Settings::Visibility::Development,
      .default_value = 0.9f,
      .range = Range{0.f, 0.98f},
      .source = Binding{&GtaoHistoryWeight},
      .live = true,
      .save_value = KeepDefault,
   },
#endif
   {
      .key = "VideoAutoHDREnable",
      .label = "Video AutoHDR",
      .tooltip = "Adds HDR highlights to pre-rendered videos (HDR only).",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = true,
      .source = Binding{&cb_luma_global_settings.GameSettings.VideoAutoHDREnable},
      .live = true,
   },
   {
      .key = "VideoAutoHDRBoost",
      .label = "Video HDR Boost",
      .tooltip = "Video highlight strength (0 = off).",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = 0.5f,
      .range = Range{0.f, 1.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.VideoAutoHDRBoost},
      .live = true,
   },
   {
      .key = "Dithering",
      .label = "Dithering",
      .tooltip = "Reduces gradient banding.",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = true,
      .source = Binding{&cb_luma_global_settings.GameSettings.Dithering},
      .live = true,
   },
   {
      .key = "HideGameplayUI",
      .label = "Hide Gameplay UI",
      .tooltip = "Disables the in-game UI.",
      .category = "UI",
      .game_table = "UI",
      .default_value = false,
      .source = Binding{&HideUI},
      .live = true,
      .save_value = KeepDefault,
   },
#if DEVELOPMENT
   {
      .key = "LumaBloom",
      .label = "Luma Bloom",
      .tooltip = "Off: the game's own glow pyramid. Not saved.",
      .category = "Bloom",
      .game_table = "Bloom",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&LumaBloom},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "MipBias",
      .label = "DLAA Mip Bias",
      .tooltip = "Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&MipBias},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "MVObjectMotion",
      .label = "MV Object Motion",
      .tooltip = "The characters' and hair's prepass draws write their own motion (patched shaders); off: camera motion only. Not saved.",
      .category = "Motion Vectors",
      .game_table = "MotionVectors",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&ObjectMotion::Enabled},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "MVRigidObjects",
      .label = "MV Rigid Objects",
      .tooltip = "Matches the rigid world's draws with last frame's on their world matrix: an unchanged one is static (camera motion), the\nothers moved. Not saved.",
      .category = "Motion Vectors",
      .game_table = "MotionVectors",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&ObjectMotion::RigidEnabled},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "MVMatchDistance",
      .label = "MV Match Distance",
      .tooltip = "Meters between an object and itself a frame ago.",
      .category = "Motion Vectors",
      .game_table = "MotionVectors",
      .visibility = Settings::Visibility::Development,
      .default_value = 0.5f,
      .range = Range{0.05f, 5.f},
      .source = Binding{&ObjectMotion::MatchDistance},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "MVMaxDistance",
      .label = "MV Max Distance",
      .tooltip = "A larger motion (meters) is a wrong match.",
      .category = "Motion Vectors",
      .game_table = "MotionVectors",
      .visibility = Settings::Visibility::Development,
      .default_value = 1.f,
      .range = Range{0.1f, 10.f},
      .source = Binding{&ObjectMotion::MaxDistance},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "MVRigidMatchDistance",
      .label = "MV Rigid Match Distance",
      .category = "Motion Vectors",
      .game_table = "MotionVectors",
      .visibility = Settings::Visibility::Development,
      .default_value = 1.f,
      .range = Range{0.05f, 10.f},
      .source = Binding{&ObjectMotion::RigidMatchDistance},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "ReactiveMask",
      .label = "SR Reactive Mask",
      .tooltip = "FSR, XeSS and Luma TAA (Medium and up) keep less history under the offscreen particles and the water's reflections. Not saved.",
      .category = "Motion Vectors",
      .game_table = "MotionVectors",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&ReactiveMask},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "ReactiveScale",
      .label = "SR Reactive Scale",
      .category = "Motion Vectors",
      .game_table = "MotionVectors",
      .visibility = Settings::Visibility::Development,
      .default_value = 1.f,
      .range = Range{0.f, 4.f},
      .source = Binding{&ReactiveScale},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "WaterScale",
      .label = "SR Water Scale",
      .category = "Motion Vectors",
      .game_table = "MotionVectors",
      .visibility = Settings::Visibility::Development,
      .default_value = 1.f,
      .range = Range{0.f, 4.f},
      .source = Binding{&WaterScale},
      .live = true,
      .save_value = KeepDefault,
   },
#endif
};

using Reason = std::optional<std::string>;

Reason SmaaDisabled()
{
   return SR::IsActive() ? "Super Resolution replaces SMAA." : Reason();
}

Reason T2xDisabled()
{
   if (auto reason = SmaaDisabled())
      return reason;
   return SmaaEnable ? Reason() : "Enable SMAA first.";
}

Reason SharpnessDisabled()
{
   return SmaaEnable || SR::IsActive() ? Reason() : "Enable SMAA or Super Resolution first.";
}

Reason GtaoDisabled()
{
   return GtaoEnable ? Reason() : "Enable XeGTAO first.";
}

Reason VideoBoostDisabled()
{
   return cb_luma_global_settings.GameSettings.VideoAutoHDREnable > 0.5f ? Reason() : "Enable Video AutoHDR first.";
}

const Settings::Compatibility::Rule RULES[] = {
   {.id = "yk_smaa", .setting = "SMAAEnable", .check = SmaaDisabled},
   {.id = "yk_t2x", .setting = "SMAAT2x", .check = T2xDisabled},
   {.id = "yk_sharpness", .setting = "RCASSharpness", .check = SharpnessDisabled},
   {.id = "yk_gtvbao", .setting = "GTVBAOEnable", .check = GtaoDisabled},
   {.id = "yk_video", .setting = "VideoAutoHDRBoost", .check = VideoBoostDisabled},
};

#if DEVELOPMENT || TEST
void DrawInfo(DeviceData& data)
{
   if (!data.game)
      return;
   const GameDeviceData& game = *data.game;
   const uint64_t frame = game.frame.load(std::memory_order_relaxed);
   const auto drew = [frame](const std::atomic<uint64_t>& stamp) { return Frames::IsThisOrLast(stamp.load(std::memory_order_relaxed), frame) ? "drawn" : "not drawn"; };
   const OldEngine::CameraFrame camera = OldEngine::GetCameraFrame();
   UI::Widgets::Property("Game build", OldEngine::IsKnownBuild() ? (OldEngine::HasProjectionHook() ? "Known, camera hooked" : "Known, camera hook failed") : "Unknown: no motion vectors, XeGTAO nor Hide Gameplay UI");
   UI::Widgets::Property("Upscaler", std::format("{}, {}{}", game.dlaa_active.load(std::memory_order_relaxed) ? "on" : "off", drew(game.dlaa_drawn_frame), game.sr_failed.load(std::memory_order_relaxed) != SR::Type::None ? ", FAILED" : ""));
   UI::Widgets::Property("Motion vectors", drew(game.motion_vectors_frame));
   UI::Widgets::Property("Jitter", std::format("{:.3f} {:.3f} px", camera.jitter_pixels.x, camera.jitter_pixels.y));
   UI::Widgets::Property("SMAA", std::format("{}, T2x {}", drew(game.smaa_frame), drew(game.t2x_drawn_frame)));
   UI::Widgets::Property("XeGTAO", drew(game.gtao_frame));
   UI::Widgets::Property("Luma Bloom", drew(game.bloom_frame));
}
#endif

#if DEVELOPMENT
void DrawDevelopment(DeviceData&)
{
   using ObjectMotion::Count;
   const auto count = [](Count index) { return ObjectMotion::frame_counts[size_t(index)]; };
   UI::Widgets::Property("Object motion", std::format("{} patched draws ({} matched, {} new, {} overflowed)", count(Count::Patched), count(Count::Matched), count(Count::New), count(Count::Overflow)));
   UI::Widgets::Property("Rigid draws", std::format("{} static, {} moving, {} new", count(Count::RigidStatic), count(Count::RigidMoving), count(Count::RigidNew)));
   std::string refused;
   for (size_t i = size_t(Count::RefusedBundle); i < ObjectMotion::frame_counts.size(); i++)
   {
      if (ObjectMotion::frame_counts[i])
         refused += std::format("{} {} ", ObjectMotion::frame_counts[i], std::string_view(ObjectMotion::COUNT_NAMES[i]).substr(std::string_view("mv.refused.").size()));
   }
   UI::Widgets::Property("Refused", refused.empty() ? "None" : refused);
   UI::Widgets::Property("Reactive draws", std::format("{}", frame_reactive_draws));
}
#endif

constexpr std::string_view DESCRIPTION =
   "Luma for \"Yakuza Kiwami\" and \"Yakuza 0 Director's Cut\" is developed by DristoforColumb and is open source and free.\n"
   "It adds HDR, DLAA, FSR 3/4 or XeSS native anti-aliasing or Luma TAA, and replaces the game's FXAA with SMAA (with T2x), its bloom with a smoother one and its SSAO with XeGTAO or GT-VBAO, plus 16x anisotropic filtering and frame generation (FSR, DLSS or XeSS).\n"
   "Enable FXAA Quality in the game's graphics settings for SMAA to apply.\n"
   "Do NOT run another HDR mod (e.g. RenoDX) alongside it.\n"
   "Thanks to the Luma team and contributors.\n"
   "If you enjoy it, consider donating.";
constexpr std::string_view CREDITS[] = {"DristoforColumb", "RenoDX (HDR tonemap method)", "MacLeod-Boynton hue emulation (RenoDX)", "SMAA (Iryoku)", "XeGTAO (Intel)", "GT-VBAO (Mirko Salm)", "AMD FidelityFX (RCAS + FSR)", "NVIDIA NGX (DLSS)", "Intel XeSS"};
constexpr Game::Link LINKS[] = {{"Buy DristoforColumb a Coffee on ko-fi", "https://ko-fi.com/dristoforcolumb"}, {"Join our \"HDR Den\" Discord", "https://discord.gg/J9fM3EVuEZ"}, {"Contribute on Github", "https://github.com/Filoppi/Luma-Framework"}};
} // namespace

void Luma::Game::Init()
{
   SetInfo({.version = "2.0.0", .description = DESCRIPTION, .credits = CREDITS, .links = LINKS});
   Settings::Register(SETTINGS);
   Settings::Compatibility::Register(RULES);
   // Paper white is the user's, not the OS reference level
   Settings::SetDefault(Display::Keys::LINK_OS_WHITE_LEVEL, false);
   Shaders::Defines::Add({.name = "TONEMAP_TYPE", .label = "Tonemap Type", .tooltip = "0 - Vanilla SDR\n1 - Luma HDR (Vanilla+)", .default_value = 1, .range = Range{0, 1}});
   Shaders::Files::AddRedirect("ColorCorrect", Hashes::COLOR_CORRECT);
   Shaders::Patching::SetRecipeMode("SM6/PS/material_hdr.recipe.yml", Shaders::Patching::Mode::Sync);
   Passes::RegisterShadersAndTextures();

   // The scene and the canvas stay gamma encoded. The color correct's display map pre-scales the canvas by the game and UI paper white (UI
   // draw type 2), the HUD blends on it as in vanilla, and the composition encodes to scRGB.
   SetOptions({
      .cbuffers = {.settings_slot = 13, .data_slot = 12, .update_luma_instance_data = UpdateInstanceData},
      .bindings = {.game_root_parameters = {std::begin(ObjectMotion::ROOT_PARAMETERS), std::end(ObjectMotion::ROOT_PARAMETERS)}},
      .samplers = {.upgrade = true},
      .swapchain = {.mode = Display::Swapchain::Mode::Mirror, .hdr_output = Display::Swapchain::OutputMode::ScRgb, .borderless = true, .upgrade_buffer = true},
      .composition = {.post_process_space = 0, .early_display_encoding = false, .vanilla_encoding = 1, .gamma_correction = 1, .ui_draw_type = 2},
      .sr = {.enable = true, .hdr = true, .inverted_depth = false, .mvs_jittered = false, .auto_exposure = false},
      .fg = {.enable = true},
      .device_data = GameDeviceDataType::Of<GameDeviceData>(),
      .supported_apis = {Api::D3D12},
   });
   using Resources::Upgrade::SizeFilters;
   Resources::Upgrade::SetRules({
      .formats = {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_TYPELESS,
         DXGI_FORMAT_B8G8R8X8_UNORM, DXGI_FORMAT_B8G8R8X8_UNORM_SRGB, DXGI_FORMAT_B8G8R8X8_TYPELESS, DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R11G11B10_FLOAT},
      .size_filters = SizeFilters::SwapchainResolution | SizeFilters::SwapchainAspectRatio | SizeFilters::CustomSize | SizeFilters::No1Px,
      .custom_sizes = {{1024, 768}},
   });

   Events events = {.on_present = OnPresent};
#if DEVELOPMENT || TEST
   events.on_draw_info = DrawInfo;
#endif
#if DEVELOPMENT
   events.on_draw_development = DrawDevelopment;
#endif
   SetEvents(events);
   SetEvents(D3D12::Events{
      .on_draw_or_dispatch = OnDrawOrDispatch,
      .on_resource_barrier = OnResourceBarrier,
      .on_set_vertex_buffers = ObjectMotion::OnSetVertexBuffers,
      .on_clear_render_target_view = OnClearRenderTargetView,
   });
#if DEVELOPMENT
   for (size_t i = 0; i < ObjectMotion::frame_counts.size(); i++)
      Trace::RegisterCounter(ObjectMotion::COUNT_NAMES[i], &ObjectMotion::frame_counts[i]);
   Trace::RegisterCounter("sr.reactive_draws", &frame_reactive_draws);
   static constexpr std::pair<std::string_view, std::span<const uint32_t>> NAMES[] = {
      {"Depth Prepass", Hashes::DEPTH_PREPASS},
      {"FXAA", Hashes::FXAA},
      {"SSAO Test", Hashes::SSAO_TEST},
      {"SSAO Upsampling", Hashes::SSAO_UPSAMPLING},
      {"Glow Pass 0", Hashes::GLOW_PASS0},
      {"Glow Pass 1", Hashes::GLOW_PASS1},
      {"Glow Pass 2", Hashes::GLOW_PASS2},
      {"Color Correct", Hashes::COLOR_CORRECT},
      {"Particle Composite", Hashes::PARTICLE_COMPOSITE},
      {"Water", Hashes::WATER},
      {"Render FB", Hashes::RENDER_FB},
   };
   for (const auto& [name, hashes] : NAMES)
      Shaders::Database::SetDebugName(name, hashes);
#endif
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   if (reason == DLL_PROCESS_DETACH)
      OldEngine::RemoveHooks();
   return Luma::DllMain(module, reason, reserved);
}
