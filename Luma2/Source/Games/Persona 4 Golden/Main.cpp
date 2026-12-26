#include "Luma.hpp"
#include "DeviceData/ViewProjectionCamera.hpp"
#include "Draw/Draw.hpp"
#include "Effects/FrameGeneration/FrameGeneration.hpp"
#include "Effects/MotionVectors/D3D11/D3D11MotionVectors.hpp"
#include "Effects/RCAS/D3D11/D3D11Rcas.hpp"
#include "Effects/SMAA/D3D11/D3D11Smaa.hpp"
#include "Effects/SuperResolution/D3D11/D3D11SuperResolution.hpp"
#include "Shaders/D3D11/D3D11Variants.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShaderOutputClamp.hpp"
#include "System/MemoryScan.hpp"
#include "Trace/Trace.hpp"
#include "UI/UI.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#include <wrl/client.h>

using namespace Luma;
using Microsoft::WRL::ComPtr;

// A field ending in "_frame" holds the frame something last happened in, 0 for never
struct Luma::Game::GameDeviceData
{
   uint32_t frame = 2; // Presents. From 2 on, so that 0 is never the last frame.

   // Decided at present for the whole next frame
   bool sr_active = false;
   bool fg_active = false;
   bool smaa = false;
   bool t2x = false;
   bool masks = false; // The blended scene draws write the reactive masks
   Effects::SR::Type sr_failed = Effects::SR::Type::None; // Its textures couldn't be made. SMAA takes over until another upscaler, or it again, is picked.
   bool reset_sr = true;

   // This frame's
   bool sr_drawn = false;
   bool final_drawn = false;
   bool motion_ready = false; // The fill ran, so no marker is left in the motion vectors
   uint32_t final_target_draws = 0; // Onto Final's target, without Final itself, the videos and the clears
   CB::LumaGameData shader_data = {}; // Of the draw being made (see "RunReplacement")

   // The targets Final wrote, only compared by address (not referenced)
   std::array<const void*, 4> final_targets = {};
   size_t next_final_target = 0;

   // The depth of this frame's first world draw (D24S8, so it takes no shader view), and its R24G8 copy, for SMAA's predication and the
   // motion vector fill
   ComPtr<ID3D11Resource> scene_depth;
   ComPtr<ID3D11Texture2D> depth_copy;
   ComPtr<ID3D11ShaderResourceView> depth_copy_srv;
   uint32_t depth_copy_frame = 0; // Of the finished scene

   uint32_t scene_frame = 0; // The scene opened
   int t2x_phase = -1; // SMAA T2x's jitter phase in this frame, -1 without jitter
   uint32_t t2x_frame = 0; // SMAA T2x resolved
   uint32_t smaa_frame = 0;
   ComPtr<ID3D11Buffer> fill_constants;
   float exposure = 0.f; // In "p4g_exposure"

   uint32_t antialiased_scene_frame = 0; // The antialiased scene went back to its target (see "AntialiasBeforeFeedback")
   uint32_t feedback_frame = 0; // The game's feedback draws
   // "p4g_feedback_delta" and "p4g_vanilla_canvas": what the feedback adds to the previous frame's Final target to get its vanilla canvas
   // back, and that canvas. Final only writes them while the feedback runs.
   uint32_t feedback_delta_frame = 0;
   // For frame generation, which needs the image without the UI, while the feedback adds the last frame's UI to the scene: what that adds
   // to the scene ("p4g_ui_feedback") and to Final's target ("p4g_ui_echo", its SV_TARGET4), the target from before the UI
   // ("p4g_canvas"), and the same without the echo ("p4g_hudless").
   uint32_t fg_inputs_frame = 0; // The scene gave the generator its depth and motion vectors
   uint32_t ui_feedback_frame = 0;
   uint32_t ui_echo_frame = 0;
   uint32_t ui_start_frame = 0; // The UI's first draw came
   uint32_t canvas_frame = 0;
   uint32_t hudless_frame = 0;
   uint32_t hudless_output_frame = 0; // The generator has its image without the UI
   // The game's color layer on Final's target. What it draws there before that is part of the scene, not UI.
   uint32_t color_layer_frame = 0;
   uint32_t draws_before_color_layer = 0; // In that frame, onto Final's target

   float frame_time = 1.f / 60.f; // Smoothed, in seconds
   // MAX blend on the color, for the zero floor under the subtracting sprites
   ComPtr<ID3D11BlendState> max_blend;
   // Only scales the target, color and alpha, by 1 - the sprite's alpha, for the UI's echo under the alpha blended sprites
   ComPtr<ID3D11BlendState> cover_blend;
};

namespace {
using Game::DrawResult;
using Game::D3D11::Call;
using Math::uint2;
namespace DB = Resources::Database;
namespace FG = Effects::FG;
namespace MV = Effects::MotionVectors;
namespace SMAA = Effects::SMAA;
namespace SR = Effects::SR;

// Persona 4 Golden is an x64 D3D11 game. The hashes match the CRC32 of the shaders in sysdat.cpk (win/shader), 18 in all.
// "Final___fp": FXAA and contrast, from the scene target into the target the UI draws on. Replaced by "Final_0xECC924BC.ps_5_0.hlsl",
// which adds the display map. The scene closes before it.
constexpr uint32_t FINAL_PS[] = {0xECC924BC};
// "sprite_f": the 2D sprites, replaced by "Sprite_0x8954E12A.ps_5_0.hlsl"
constexpr uint32_t SPRITE_PS[] = {0x8954E12A};
// "ps_prim_2d_sys": scales Final's target, with the UI, onto the swapchain
constexpr uint32_t SWAPCHAIN_BLIT_PS[] = {0x73C09769};
// "custom_ps_Prim_Flat": the world and characters, drawn on the scene depth. Replaced by "Uber_0x082180F8.ps_5_0.hlsl". The motion vector
// patch takes the replacement's code, as it refuses the game's (it has three "ret").
constexpr uint32_t UBER_PS = 0x082180F8;
// "custom_vs_Prim3D_Flat": the vertex shader of the world and characters, the only one that projects with the frame camera
constexpr uint32_t UBER_VS = 0xA8595F94;
// "effect_f" and "effect_v": particles and effects. The pixel shader is patched in place (see "PatchBytecode"), and they are only jittered
// (no motion vectors, as they project with their own uWorldViewProj).
constexpr uint32_t EFFECT_PS = 0x331C4ACF;
constexpr uint32_t EFFECT_VS = 0x6631BDA4;
// "movie_frag": the videos, onto Final's target. Replaced by "Movie_0xD19388B1.ps_5_0.hlsl".
constexpr uint32_t MOVIE_PS = 0xD19388B1;
// "clear_p" and "sys_clear_p"
constexpr uint32_t CLEAR_PS = 0xE622FD8C;
constexpr uint32_t SYSTEM_CLEAR_PS = 0x71FCFBF8;
#if DEVELOPMENT
constexpr uint32_t SHADOW_PS = 0xC1E8867A;
#endif

#if DEVELOPMENT
int32_t SmaaPredication = 1; // From the scene depth
float SmaaPredicationTolerance = 0.02f; // Plane deviation (see "Luma_P4G_DepthEdges.cs_5_0.hlsl")
int32_t MotionVectorsEnable = 0; // Without an upscaler
int32_t DisableJitter = 0; // No projection jitter with the upscaler (to compare jitter dependent artifacts)
int32_t ForceJitter = 0; // Projection jitter without an upscaler
int32_t AlphaMotionVectors = 1; // Alpha blended scene draws write their own motion vectors (or they keep what's behind them)
int32_t ReactiveMask = 1; // The masks for FSR, Luma TAA and XeSS from the blended scene draws
float ReactiveScale = 2.f;
float ReactiveThreshold = 0.5f; // Reactivity under this is 0, over it 0.9. At 0 it's only scaled and capped (see "WriteFsrMasks").
int32_t UnlockFrameRate = 0; // See "UpdateFrameRateLimit"
#else
constexpr int32_t SmaaPredication = 1;
constexpr float SmaaPredicationTolerance = 0.02f;
constexpr int32_t MotionVectorsEnable = 0;
constexpr int32_t DisableJitter = 0;
constexpr int32_t ForceJitter = 0;
constexpr int32_t AlphaMotionVectors = 1;
constexpr int32_t ReactiveMask = 1;
constexpr float ReactiveScale = 2.f;
constexpr float ReactiveThreshold = 0.5f;
#endif
// The motion blur is as long as the game's own at this frame rate, at any frame rate (in vanilla its length is fixed in frames)
constexpr std::string_view MOTION_BLUR_LENGTHS[] = {"Normal", "Short"};
constexpr float MOTION_BLUR_FRAME_RATES[] = {30.f, 60.f};
// SMAA's depth copy goes after this many frames without it
constexpr uint32_t IDLE_RELEASE_FRAMES = 600;

#if DEVELOPMENT
struct Counters
{
   uint32_t sr_ran = 0;
   uint32_t t2x_resolved = 0; // SMAA ran as T2x (with the previous frame, or seeding it)
   uint32_t feedback_resolves = 0; // The scene was antialiased before the game's feedback draws
   uint32_t motion_blur_draws = 0; // Feedback draws with the motion blur's length fixed in time, or removed
   uint32_t ui_hidden_draws = 0; // Skipped by Hide Gameplay UI
   uint32_t floor_draws = 0; // Subtracting sprites drawn again for their zero floor
   uint32_t ui_starts = 0;
   uint32_t replayed_blits = 0;
   // Opaque scene draws without their own motion vectors after the markers were filled. Their texels keep the camera motion of what was
   // behind them.
   uint32_t stale_draws = 0;
};

Counters counters; // This frame's
Counters last_counters; // The last complete frame's
#endif

// ---- Motion vectors ----

// The game renders none, so the scene's vertex shaders run twice (see Core's "Effects/MotionVectors"). The second run reads the previous
// frame's globalParam (cb0) and the resources from t64 on. The slots come from all the 18 shaders the game creates.
// globalParam, in "custom_vs_Prim3D_Flat": MatViewProj (rows 0-3) and MatTransform (rows 4-7), as row vectors: clip = position *
// MatTransform * MatViewProj. "effect_v" reads uWorldViewProj (rows 1-4).
// The second run reads the current globalParam2 (cb1). It only affects the vertices by its joint count (skining.x), which is the same for
// an object every frame.
constexpr std::pair<uint32_t, uint32_t> PREVIOUS_SLOTS[] = {{0, 10}};
constexpr MV::Camera CAMERA = {.type = MV::CameraType::ViewProjection, .row = 0, .row_vectors = true};
constexpr MV::Camera CAMERAS[] = {CAMERA};
constexpr MV::TieBreakRow MAT_TRANSFORM[] = {{.row = 4, .row_vectors = true}};

bool AcceptSceneColor(const D3D11_RENDER_TARGET_VIEW_DESC&, const D3D11_TEXTURE2D_DESC& texture)
{
   return texture.SampleDesc.Count == 1 && (texture.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || texture.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS);
}

bool UsesMasks(const DeviceData& data)
{
   return data.game->masks;
}

bool CanFill(const DeviceData& data)
{
   return DB::HasShader(std::get<ID3D11Device*>(data.device), "P4G_MotionVectorFill"_h);
}

// The frame camera is the MatViewProj of the first world draw with a perspective, which means that clip w (the 4th column, with row
// vectors) depends on the position
bool AcceptFrameCamera(const std::vector<uint8_t>& constants)
{
   const auto* const view_projection = reinterpret_cast<const float*>(constants.data());
   return std::abs(view_projection[3]) + std::abs(view_projection[7]) + std::abs(view_projection[11]) >= 0.5f;
}

// The draws of another view would take the wrong previous camera. We compare with a tolerance, as the draws of one view can round
// differently.
bool DrawnWithFrameCamera(const std::vector<uint8_t>& constants, const MV::D3D11::PatchedVertexShader&, const std::vector<uint8_t>& frame_camera)
{
   const auto* const view_projection = reinterpret_cast<const float*>(constants.data());
   const auto* const camera = reinterpret_cast<const float*>(frame_camera.data());
   for (size_t i = 0; i < 16; i++)
   {
      if (!(std::abs(view_projection[i] - camera[i]) <= 1e-5f * std::max(1.f, std::abs(camera[i]))))
         return false;
   }
   return true;
}

// A blended mesh that writes depth is a surface (it gets its camera motion from its own depth), so it isn't reactive. The effects always
// are.
MV::PixelPatch GetMaskPatch(const D3D11_RENDER_TARGET_BLEND_DESC& blend, uint32_t pixel_shader_hash, bool writes_depth)
{
   using MV::PixelPatch;
   if (!blend.RenderTargetWriteMask || !blend.BlendEnable || blend.BlendOp != D3D11_BLEND_OP_ADD || (writes_depth && pixel_shader_hash != EFFECT_PS))
      return PixelPatch::Count;
   if (blend.SrcBlend == D3D11_BLEND_SRC_ALPHA && blend.DestBlend == D3D11_BLEND_INV_SRC_ALPHA)
      return PixelPatch::MaskAlpha;
   if (blend.SrcBlend == D3D11_BLEND_SRC_ALPHA && blend.DestBlend == D3D11_BLEND_ONE)
      return PixelPatch::MaskAdditive;
   if ((blend.SrcBlend == D3D11_BLEND_ONE || blend.SrcBlend == D3D11_BLEND_INV_DEST_COLOR) && blend.DestBlend == D3D11_BLEND_ONE)
      return PixelPatch::MaskAdditiveOne;
   if (blend.SrcBlend == D3D11_BLEND_ONE && blend.DestBlend == D3D11_BLEND_INV_SRC_ALPHA)
      return PixelPatch::MaskPremultiplied;
   return PixelPatch::Count;
}

bool FillMotionVectors(ID3D11DeviceContext* context, DeviceData& data, bool finished);

constexpr MV::D3D11::Config MOTION_VECTORS = {
   .layout =
      {
         .object_slot = 0,
         .previous_slots = PREVIOUS_SLOTS,
         .jitter_slot = 9, // The game's shaders use cbuffer slots 0-4, and Luma's b12-b13
         .resource_slots = 3, // jointMatrices (t0) and blendIndices (t1) for the uber shader, the vertices (t0-t2) for "effect_v"
         .previous_resources_slot = 64,
         .current_position_register = 30, // The game's vertex outputs end at o8
         .previous_position_register = 31,
         .target_slot = 1, // Every pixel shader of the game only writes o0
      },
   .cameras = CAMERAS,
   .tie_break_rows = MAT_TRANSFORM,
   .frame_camera = CAMERA,
   .accept_scene_color = AcceptSceneColor,
   .reactive_mask_used = UsesMasks,
   .can_fill = CanFill,
   .mask_targets_only = false,
   .patches_replacement = [](uint32_t hash) { return hash == UBER_PS; },
   .is_excluded_pixel_shader = [](uint32_t) { return !AlphaMotionVectors; },
   .fill_markers_before_blend = [](ID3D11DeviceContext* context, DeviceData& data) { FillMotionVectors(context, data, false); },
   .accept_frame_camera = AcceptFrameCamera,
   .drawn_with_frame_camera = DrawnWithFrameCamera,
   .frame_camera_only = true,
   .jitter_without_vertex_buffer = true, // "effect_v" reads its vertices from t0-t2
   .previous_resources = true,
   .palette_slot = 0, // jointMatrices
   .get_mask_patch = GetMaskPatch,
};

// ---- Helpers ----

ComPtr<ID3D11ShaderResourceView> Input(const Call& call, UINT slot)
{
   ComPtr<ID3D11ShaderResourceView> view;
   call.context->PSGetShaderResources(slot, 1, &view);
   return view;
}

ComPtr<ID3D11Resource> Resource(ID3D11View* view)
{
   ComPtr<ID3D11Resource> resource;
   if (view)
      view->GetResource(&resource);
   return resource;
}

D3D11_TEXTURE2D_DESC Describe(ID3D11Resource* resource)
{
   D3D11_TEXTURE2D_DESC desc{};
   ComPtr<ID3D11Texture2D> texture;
   if (resource && SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&texture))))
      texture->GetDesc(&desc);
   return desc;
}

uint2 Size(ID3D11View* view)
{
   const auto desc = Describe(Resource(view).Get());
   return {desc.Width, desc.Height};
}

struct Targets
{
   ComPtr<ID3D11RenderTargetView> color;
   ComPtr<ID3D11DepthStencilView> depth;

   explicit Targets(const Call& call) { call.context->OMGetRenderTargets(1, &color, &depth); }

   void Restore(const Call& call) const { call.context->OMSetRenderTargets(1, color.GetAddressOf(), depth.Get()); }
};

struct Blend
{
   ComPtr<ID3D11BlendState> state;
   FLOAT factor[4];
   UINT sample_mask;

   explicit Blend(const Call& call) { call.context->OMGetBlendState(&state, factor, &sample_mask); }

   void Set(const Call& call, ID3D11BlendState* other) const { call.context->OMSetBlendState(other, factor, sample_mask); }

   void Restore(const Call& call) const { Set(call, state.Get()); }

   D3D11_RENDER_TARGET_BLEND_DESC Describe() const
   {
      D3D11_BLEND_DESC desc = CD3D11_BLEND_DESC(D3D11_DEFAULT);
      if (state)
         state->GetDesc(&desc);
      return desc.RenderTarget[0];
   }
};

constexpr UINT TARGET = D3D11_BIND_RENDER_TARGET;

auto Texture(ID3D11Device* device, uint64_t key, uint2 size, DXGI_FORMAT format = DXGI_FORMAT_R16G16B16A16_FLOAT, UINT bind = TARGET)
{
   return DB::GetTexture(device, key, size.x, size.y, format, D3D11_BIND_SHADER_RESOURCE | bind);
}

ComPtr<ID3D11ShaderResourceView> FindView(ID3D11Device* device, uint64_t key)
{
   const auto texture = DB::FindTexture(device, key);
   return texture ? texture->srv : nullptr;
}

void DispatchOver(ID3D11DeviceContext* context, uint2 size)
{
   context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
}

// The game's draw with the replacement shader and its values. Core leaves the replacement's cbuffers to a callback that ran shaders of
// Luma's, so we bind them.
void RunReplacement(const Call& call, const CB::LumaGameData& shader_data)
{
   auto& game = *call.device_data->game;
   game.shader_data = shader_data;
   Shaders::Variants::D3D11::BindRequestedResources(call.context, call.variant_stages);
   Draw::RunOriginal(call);
   game.shader_data = {};
}

bool IsFinalTarget(const Game::GameDeviceData& game, ID3D11Resource* resource)
{
   return resource && std::ranges::contains(game.final_targets, static_cast<const void*>(resource));
}

// The view of the scene depth's R24G8 copy, or null without a scene depth. "finished" is the depth at the end of the scene, copied once per
// frame and shared by the fill and SMAA. Otherwise it's copied as it is mid-scene. The depth target has to be unbound.
ID3D11ShaderResourceView* CopySceneDepth(ID3D11Device* device, ID3D11DeviceContext* context, Game::GameDeviceData& game, bool finished)
{
   if (!game.scene_depth)
      return nullptr;
   if (finished && game.depth_copy_frame == game.frame)
      return game.depth_copy_srv.Get();
   D3D11_TEXTURE2D_DESC desc = Describe(game.scene_depth.Get());
   // CopyResource needs formats of the same type group, and one sample
   if (desc.SampleDesc.Count != 1 || (desc.Format != DXGI_FORMAT_D24_UNORM_S8_UINT && desc.Format != DXGI_FORMAT_R24G8_TYPELESS))
      return nullptr;
   const auto copy_desc = Describe(game.depth_copy.Get());
   if (copy_desc.Width != desc.Width || copy_desc.Height != desc.Height || copy_desc.MipLevels != desc.MipLevels || copy_desc.ArraySize != desc.ArraySize)
   {
      game.depth_copy.Reset();
      game.depth_copy_srv.Reset();
      desc.Format = DXGI_FORMAT_R24G8_TYPELESS;
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      desc.CPUAccessFlags = 0;
      desc.MiscFlags = 0;
      const CD3D11_SHADER_RESOURCE_VIEW_DESC view_desc(D3D11_SRV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R24_UNORM_X8_TYPELESS, 0, 1);
      if (FAILED(device->CreateTexture2D(&desc, nullptr, &game.depth_copy)) || FAILED(device->CreateShaderResourceView(game.depth_copy.Get(), &view_desc, &game.depth_copy_srv)))
      {
         game.depth_copy.Reset();
         return nullptr;
      }
   }
   context->CopyResource(game.depth_copy.Get(), game.scene_depth.Get());
   game.depth_copy_frame = finished ? game.frame : 0;
   return game.depth_copy_srv.Get();
}

// ---- The scene ----

// Writes camera motion, from the scene depth, to the motion vector pixels no patched draw wrote, and the depth the upscalers and frame
// generation read. "finished" is the last fill of the scene, which also makes the masks from what the blended draws wrote.
// The caller saves the state.
bool FillMotionVectors(ID3D11DeviceContext* context, DeviceData& data, bool finished)
{
   auto& game = *data.game;
   auto* const device = std::get<ID3D11Device*>(data.device);
   auto* const state = MV::D3D11::GetState(context);
   if (!state || !state->fill_pending || !CanFill(data))
      return false;
   context->OMSetRenderTargets(0, nullptr, nullptr);
   ID3D11ShaderResourceView* const depth = CopySceneDepth(device, context, game, finished);
   const uint2 size = state->scene_size;
   if (!depth || Size(depth) != size || Size(state->srv.Get()) != size)
      return false;
   const bool write_masks = finished && game.masks && state->reactive_target_srv && MV::D3D11::EnsureReactiveMasks(*state, size, false);
   CB::MotionVectorFillConstants constants = {
      .jitter_ndc = state->jitter_ndc,
      .render_size = {float(size.x), float(size.y)},
      .reactive_scale = ReactiveScale,
      .reactive_threshold = ReactiveThreshold,
      .reactive_enabled = write_masks ? 1.f : 0.f,
   };
   for (size_t row = 0; row < 4; row++)
   {
      const double* const values = &state->reprojection.m[row * 4];
      constants.reprojection[row] = {float(values[0]), float(values[1]), float(values[2]), float(values[3])};
   }
   constexpr D3D11_BUFFER_DESC CONSTANTS_DESC = {.ByteWidth = sizeof(constants), .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_CONSTANT_BUFFER};
   if (!game.fill_constants && FAILED(device->CreateBuffer(&CONSTANTS_DESC, nullptr, &game.fill_constants)))
      return false;
   context->UpdateSubresource(game.fill_constants.Get(), 0, nullptr, &constants, 0, 0);

   DB::BindShader(context, "P4G_MotionVectorFill"_h);
   context->CSSetConstantBuffers(0, 1, game.fill_constants.GetAddressOf());
   ID3D11UnorderedAccessView* const outputs[] = {
      state->uav.Get(), write_masks ? state->reactive_uav.Get() : nullptr, write_masks ? state->transparency_uav.Get() : nullptr, state->device_depth_uav.Get()};
   ID3D11ShaderResourceView* const inputs[] = {depth, write_masks ? state->reactive_target_srv.Get() : nullptr};
   context->CSSetUnorderedAccessViews(0, UINT(std::size(outputs)), outputs, nullptr);
   context->CSSetShaderResources(0, UINT(std::size(inputs)), inputs);
   DispatchOver(context, size);
   ID3D11UnorderedAccessView* const no_outputs[std::size(outputs)] = {};
   context->CSSetUnorderedAccessViews(0, UINT(std::size(no_outputs)), no_outputs, nullptr);
   return true;
}

// The first world draw of the frame into the scene opens it
void OpenScene(const Call& call, MV::D3D11::State& state)
{
   auto& game = *call.device_data->game;
   const Targets targets(call);
   const auto color = Describe(Resource(targets.color.Get()).Get());
   const uint2 size = {color.Width, color.Height};
   if (!targets.color || !targets.depth || !AcceptSceneColor({}, color) || Size(targets.depth.Get()) != size)
      return;
   // A released state's address can come back as another state
   state.bound_states.ResetDepthTest();
   if (!state.bound_states.DepthTested())
      return;
   game.scene_frame = game.frame;
   game.scene_depth = Resource(targets.depth.Get());

   Math::float2 jitter = {};
   game.t2x_phase = -1;
   if ((game.sr_active || ForceJitter) && !DisableJitter)
   {
      const int phase = int(game.frame % uint32_t(std::max(SR::GetJitterPhases(call.device), 1)));
      jitter = {SR::HaltonSequence(phase, 2), SR::HaltonSequence(phase, 3)};
   }
   else if (game.t2x && !DisableJitter && game.t2x_frame == game.frame - 1)
   {
      // SMAA T2x only jitters right after a resolved frame. The first frame, or one after a gap, is unjittered and seeds the history.
      game.t2x_phase = int(game.frame & 1);
      const float shift = game.t2x_phase ? 0.25f : -0.25f;
      jitter = {shift, shift};
   }
   if (!MV::D3D11::BeginFrame(state, targets.depth.Get(), size, jitter))
      game.t2x_phase = -1;
}

// The depth, motion vectors and camera of the closed scene, for the upscalers and frame generation
void PublishSceneInputs(const Call& call, const MV::D3D11::State& state)
{
   Camera fallback;
   fallback.vert_fov = 1.04719755f; // FSR fails without one
   // The game's unit is a centimeter
   Camera camera = MakeViewProjectionCamera(reinterpret_cast<const float*>(state.camera->data()), /*row_vectors*/ true, 0.01).value_or(fallback);
   // The jitter as we applied it (pixels, +y down). The motion vectors are UV deltas from the current to the previous position, without it.
   camera.jitter_pixels = state.jitter;
   camera.mvs_scale = {float(state.scene_size.x), float(state.scene_size.y)};
   camera.camera_cut = !state.previous_camera;
   const auto reprojection = state.reprojection.GetTransposed(); // For row vectors
   const auto inverse = reprojection.GetInverted();
   if (std::ranges::all_of(inverse.m, [](double value) { return std::isfinite(value); }))
   {
      std::ranges::transform(reprojection.m, camera.clip_to_prev_clip, [](double value) { return float(value); });
      std::ranges::transform(inverse.m, camera.prev_clip_to_clip, [](double value) { return float(value); });
   }
   // Before the tags, as another resolution drops them
   call.device_data->SetRenderResolution(state.scene_size, &camera);
   DB::TagResource(call.context, DB::Scene::DEPTH, state.device_depth.Get());
   DB::TagResource(call.context, DB::Scene::MOTION_VECTORS, state.texture.Get());
   if (call.device_data->game->fg_active)
      call.device_data->game->fg_inputs_frame = call.device_data->game->frame;
}

// DLSS, FSR, XeSS or Luma TAA at native resolution, on the jittered scene canvas. When it draws, Final reads its output in place of the
// scene. While it can't draw SMAA does, and Core gives the next frames to another one.
void DrawUpscaler(const Call& call, const MV::D3D11::State& state)
{
   auto& game = *call.device_data->game;
   const auto output = Texture(call.device, "p4g_sr_output"_h, state.scene_size, DXGI_FORMAT_R16G16B16A16_FLOAT, TARGET | D3D11_BIND_UNORDERED_ACCESS);
   const auto exposure = Texture(call.device, "p4g_exposure"_h, {1, 1}, DXGI_FORMAT_R32_FLOAT, TARGET);
   if (output && exposure)
   {
      // The game has no eye adaptation and the canvas is already exposed (1 = paper white), so it's our Exposure setting. Final applies that
      // in linear after the upscaler, so here it's converted to the gamma 2.2 encoding of the canvas.
      const auto& settings = Resources::LumaCBuffers::cb_luma_global_settings.GameSettings;
      const float value = settings.HDRTonemap > 0.f ? std::pow(settings.Exposure, 1.f / 2.2f) : 1.f;
      if (exposure->created || value != game.exposure)
      {
         call.context->UpdateSubresource(exposure->resource.Get(), 0, nullptr, &value, sizeof(value), sizeof(value));
         game.exposure = value;
      }
      DB::TagResource(call.context, DB::Sr::COLOR, state.scene_color.Get());
      DB::TagResource(call.context, DB::Sr::OUTPUT, output->resource.Get());
      DB::TagResource(call.context, DB::Sr::EXPOSURE, exposure->resource.Get());
      if (game.masks && state.reactive)
      {
         DB::TagResource(call.context, DB::Sr::REACTIVE, state.reactive.Get());
         DB::TagResource(call.context, DB::Sr::TRANSPARENCY, state.transparency.Get());
      }
      game.sr_drawn = SR::Draw(call.context, {.output_size = state.scene_size, .render_size = state.scene_size, .reset = game.reset_sr || output->created});
   }
   else
      game.sr_failed = SR::GetActiveType(call.device);
#if DEVELOPMENT
   counters.sr_ran += game.sr_drawn;
#endif
}

// Closes the scene before the first pass after it (the feedback draws, or Final without them). Its color, depth and motion vectors are
// complete at that point, so we fill the camera motion and run the upscaler. The UI's draws come after this, and stay unjittered.
void CloseScene(const Call& call, MV::D3D11::State& state)
{
   auto& game = *call.device_data->game;
   MV::D3D11::RestoreGameBindings(state);
   state.scene_open = false;
   state.scene_done = true;
   if (state.frame_ended || !state.texture)
      return; // No motion vector draw
   Draw::D3D11::StateStack graphics{.mask = Draw::FULL_GRAPHICS};
   Draw::D3D11::StateStack compute{.mask = Draw::COMPUTE};
   Draw::D3D11::Save(call.context, graphics);
   Draw::D3D11::Save(call.context, compute);
   game.motion_ready = FillMotionVectors(call.context, *call.device_data, true);
   state.fill_pending = false;
   if (game.motion_ready && state.camera)
   {
      if (game.sr_active || game.fg_active)
         PublishSceneInputs(call, state);
      if (game.sr_active)
         DrawUpscaler(call, state);
   }
   Draw::D3D11::Restore(call.context, compute);
   Draw::D3D11::Restore(call.context, graphics);
}

// ---- Anti-aliasing ----

// SharpU keeps the triangular areas for patterns 3 and 12 (1.0's SMAA_SMOOTH_U_SHAPES 0). Edges are detected on the encoded canvas, the
// neighborhood blend filters in linear light.
constexpr SMAA::Options SMAA_OPTIONS = {.area_texture = SMAA::AreaTexture::SharpU, .gamma_encoded = true};

// SMAA's predication mask from this frame's scene depth. Null, for a plain ULTRA, if an input is missing.
ComPtr<ID3D11ShaderResourceView> DrawPredication(const Call& call, uint2 size)
{
   if (!SmaaPredication || !DB::HasShader(call.device, "P4G_DepthEdges"_h))
      return {};
   Draw::D3D11::StateStack stack{.mask = Draw::COMPUTE};
   stack.mask.targets = true;
   Draw::D3D11::Save(call.context, stack);
   call.context->OMSetRenderTargets(0, nullptr, nullptr);
   ID3D11ShaderResourceView* const depth = CopySceneDepth(call.device, call.context, *call.device_data->game, true);
   // The mask is in the 0-1 range and is only tested against 0.5, so 8 bits are enough
   const auto edges = depth && Size(depth) == size ? Texture(call.device, "p4g_predication"_h, size, DXGI_FORMAT_R8_UNORM, D3D11_BIND_UNORDERED_ACCESS) : std::nullopt;
   if (edges)
   {
      DB::BindShader(call.context, "P4G_DepthEdges"_h, {.custom_data_3 = SmaaPredicationTolerance});
      call.context->CSSetUnorderedAccessViews(0, 1, edges->uav.GetAddressOf(), nullptr);
      call.context->CSSetShaderResources(0, 1, &depth);
      DispatchOver(call.context, size);
      ID3D11UnorderedAccessView* const no_output = nullptr;
      call.context->CSSetUnorderedAccessViews(0, 1, &no_output, nullptr);
   }
   Draw::D3D11::Restore(call.context, stack);
   return edges ? edges->srv : nullptr;
}

// SMAA ULTRA, 1x or T2x, on the gamma encoded scene canvas. Null if it didn't draw.
ComPtr<ID3D11ShaderResourceView> DrawSmaa(const Call& call, ID3D11ShaderResourceView* scene)
{
   auto& game = *call.device_data->game;
   const uint2 size = Size(scene);
   const auto output = size.x && size.y ? Texture(call.device, "p4g_smaa"_h, size) : std::nullopt;
   if (!output)
      return {};
   game.smaa_frame = game.frame;
   const auto predication = DrawPredication(call, size);
   // T2x needs the complete motion vectors of this frame at the same size, and runs once per frame. Without them this frame is 1x, and the
   // next one doesn't jitter.
   const auto* const state = MV::D3D11::GetState(call.context);
   if (state && game.t2x && game.motion_ready && game.t2x_frame != game.frame && Size(state->srv.Get()) == size &&
      SMAA::D3D11::DrawT2x(call.context, scene, output->rtv.Get(), {.velocity = state->srv.Get(), .subsample = float(game.t2x_phase + 1), .history_valid = game.t2x_frame == game.frame - 1}, SMAA_OPTIONS, nullptr, predication.Get()))
   {
      game.t2x_frame = game.frame;
#if DEVELOPMENT
      counters.t2x_resolved++;
#endif
      return output->srv;
   }
   return SMAA::D3D11::Draw(call.context, scene, output->rtv.Get(), SMAA_OPTIONS, nullptr, predication.Get()) ? output->srv : nullptr;
}

// The closed scene antialiased (the upscaler's output if it drew this frame, or SMAA of "scene") and sharpened. Null with neither, and Final
// then runs its own FXAA.
ComPtr<ID3D11ShaderResourceView> AntialiasScene(const Call& call, ID3D11ShaderResourceView* scene)
{
   const auto& game = *call.device_data->game;
   ComPtr<ID3D11ShaderResourceView> antialiased;
   if (game.sr_drawn)
      antialiased = FindView(call.device, "p4g_sr_output"_h);
   else if (game.smaa)
      antialiased = DrawSmaa(call, scene);
   const float sharpness = Settings::Get<float>("RCASSharpness");
   if (!antialiased || sharpness <= 0.f)
      return antialiased;
   const auto sharpened = Texture(call.device, "p4g_rcas"_h, Size(antialiased.Get()));
   return sharpened && Effects::RCAS::D3D11::Draw(call.context, antialiased.Get(), sharpened->rtv.Get(), sharpness) ? sharpened->srv : antialiased;
}

// The scene target if it's the one bound, once the world draws ran. The game's feedback draws blend the previous frame's Final target (UI
// included) into it, before Final. The UI can draw a Final target too, but onto another Final target or a target of another size.
ComPtr<ID3D11Resource> GetFeedbackScene(const Call& call)
{
   const auto& game = *call.device_data->game;
   const auto target = Resource(Targets(call).color.Get());
   if (!target || !game.scene_depth || IsFinalTarget(game, target.Get()))
      return {};
   const auto desc = Describe(target.Get());
   const auto depth = Describe(game.scene_depth.Get());
   return AcceptSceneColor({}, desc) && desc.Width == depth.Width && desc.Height == depth.Height ? target : nullptr;
}

ComPtr<ID3D11ShaderResourceView> CreateCanvasView(ID3D11Device* device, ID3D11Resource* canvas)
{
   const CD3D11_SHADER_RESOURCE_VIEW_DESC desc(D3D11_SRV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R16G16B16A16_FLOAT, 0, 1);
   ComPtr<ID3D11ShaderResourceView> view;
   device->CreateShaderResourceView(canvas, &desc, &view);
   return view;
}

// Antialiases the scene and writes it back to its target, before the first feedback draw. If we did it after, RCAS would sharpen its own
// output again every frame (it diverges into noise), and the upscaler would accumulate an unjittered image and the UI with the scene's
// motion vectors. Returns the view it was written back from (the same image as the scene, until the next draw), or null if nothing was
// written.
ComPtr<ID3D11ShaderResourceView> AntialiasBeforeFeedback(const Call& call, ID3D11Resource* scene)
{
   auto& game = *call.device_data->game;
   if (game.antialiased_scene_frame == game.frame)
      return {};
   if (auto* const state = MV::D3D11::GetState(call.context); state && state->scene_open)
      CloseScene(call, *state);
   const auto scene_view = CreateCanvasView(call.device, scene);
   const auto antialiased = scene_view ? AntialiasScene(call, scene_view.Get()) : nullptr;
   if (!antialiased)
      return {};
   call.context->CopyResource(scene, Resource(antialiased.Get()).Get());
   game.antialiased_scene_frame = game.frame;
#if DEVELOPMENT
   counters.feedback_resolves++;
#endif
   return antialiased;
}

// ---- Frame generation ----

// Whether the frame still waits for the UI's first draw
bool WantsUIStart(const Game::GameDeviceData& game)
{
   return game.fg_inputs_frame == game.frame && game.ui_start_frame != game.frame;
}

// Before the UI's first draw onto Final's target ("target"): keeps the target, and a version without what the feedback added of the last
// frame's UI. The game's own target keeps that, as translucent UI is brighter with it.
void MarkUIStart(const Call& call, ID3D11Resource* target)
{
   auto& game = *call.device_data->game;
   if (!WantsUIStart(game))
      return;
   game.ui_start_frame = game.frame;
#if DEVELOPMENT
   counters.ui_starts++;
#endif
   const auto desc = Describe(target);
   const uint2 size = {desc.Width, desc.Height};
   const auto canvas = AcceptSceneColor({}, desc) && desc.MipLevels == 1 ? Texture(call.device, "p4g_canvas"_h, size) : std::nullopt;
   if (!canvas)
      return;
   call.context->CopyResource(canvas->resource.Get(), target);
   game.canvas_frame = game.frame;
   const auto echo = game.ui_echo_frame == game.frame ? FindView(call.device, "p4g_ui_echo"_h) : nullptr;
   const auto hudless = echo ? Texture(call.device, "p4g_hudless"_h, size) : std::nullopt;
   if (!hudless)
      return;
   Draw::D3D11::StateStack stack{.mask = Draw::FULL_GRAPHICS};
   Draw::D3D11::Save(call.context, stack);
   call.context->PSSetShaderResources(1, 1, echo.GetAddressOf());
   if (Draw::D3D11::DrawFullscreen(call.context, {.shaders = {.name = "Hudless Canvas", .vertex_shader = "Copy_VS"_h, .pixel_shader = "P4G_HudlessCanvas"_h}, .source = canvas->srv.Get(), .target = hudless->rtv.Get()}))
      game.hudless_frame = game.frame;
   Draw::D3D11::Restore(call.context, stack);
}

// "frame"'s Final target from before its UI, null without one
ComPtr<ID3D11ShaderResourceView> GetHudlessCanvas(const Call& call, uint32_t frame)
{
   const auto& game = *call.device_data->game;
   if (game.canvas_frame != frame)
      return {};
   return FindView(call.device, game.hudless_frame == frame ? "p4g_hudless"_h : "p4g_canvas"_h);
}

// The game's draw of Final's target into its back buffer: we run it a first time with the target from before the UI, into the generator's
// image without the UI
DrawResult SwapchainBlit(const Call& call)
{
   auto& game = *call.device_data->game;
   auto* const state = MV::D3D11::GetState(call.context);
   if (!call.draw || !state)
      return DrawResult::None;
   MV::D3D11::RestoreGameBindings(*state);
   const auto source = Input(call, 0);
   const auto canvas = Resource(source.Get());
   if (game.fg_inputs_frame != game.frame || game.hudless_output_frame == game.frame || !IsFinalTarget(game, canvas.Get()))
      return DrawResult::None;
   // A frame without UI can still have the last one's in the feedback
   if (game.ui_echo_frame == game.frame)
      MarkUIStart(call, canvas.Get());
   // Without a UI start there was no UI, and the target is right as it is. With one that couldn't be kept, the target has the UI by now.
   const auto hudless = game.ui_start_frame == game.frame ? GetHudlessCanvas(call, game.frame) : source;
   const Targets targets(call);
   const uint2 size = Size(targets.color.Get());
   if (!hudless || !size.x || size != call.device_data->GetResolutions().output)
      return DrawResult::None;
   D3D11_RENDER_TARGET_VIEW_DESC desc;
   targets.color->GetDesc(&desc);
   const auto output = Texture(call.device, DB::Fg::HUDLESS, size, desc.Format);
   if (!output)
      return DrawResult::None;
   constexpr FLOAT BLACK[4] = {};
   call.context->ClearRenderTargetView(output->rtv.Get(), BLACK); // The blit may not cover it all
   call.context->OMSetRenderTargets(1, output->rtv.GetAddressOf(), nullptr);
   call.context->PSSetShaderResources(0, 1, hudless.GetAddressOf());
   Draw::RunOriginal(call);
   targets.Restore(call);
   call.context->PSSetShaderResources(0, 1, source.GetAddressOf());
   DB::TagResource(call.context, DB::Fg::HUDLESS);
   game.hudless_output_frame = game.frame;
#if DEVELOPMENT
   counters.replayed_blits++;
#endif
   return DrawResult::None;
}

// ---- UI ----

enum class FinalTargetDraw : uint8_t
{
   Other,
   HiddenUI, // Skip it
   CoversUIEcho, // Between Final and the UI's start, over the UI's echo
};

// Every draw onto a Final target is UI (the HUD, dialogue and menus), besides Final itself, the videos and the clears.
// We keep the game's full screen color layer right after Final, which is a "sprite_f" draw too. It's depth tested (LESS) and added to or
// subtracted from the target (SRC_ALPHA / ONE), while the UI's additive sprites have the depth function ALWAYS, and its depth tested ones
// alpha blend.
// The dungeons' TV noise comes before that layer, and looks just like UI. So if the last frame had the layer, as many draws as came before
// it there are still the scene. Any draw after those is UI, even if this frame has no layer.
FinalTargetDraw ClassifyFinalTargetDraw(const Call& call)
{
   auto& game = *call.device_data->game;
   const uint32_t pixel_shader = call.hashes[size_t(ShaderStage::Pixel)];
   const bool hide_ui = Settings::Get<bool>("HideGameplayUI");
   const bool marks_ui_start = game.final_drawn && WantsUIStart(game);
   const bool finds_color_layer = pixel_shader == SPRITE_PS[0] && game.color_layer_frame != game.frame && game.final_drawn && game.fg_active;
   if ((!hide_ui && !marks_ui_start && !finds_color_layer) || !pixel_shader || pixel_shader == MOVIE_PS || pixel_shader == CLEAR_PS || pixel_shader == SYSTEM_CLEAR_PS)
      return FinalTargetDraw::Other;
   const auto target = Resource(Targets(call).color.Get());
   if (!IsFinalTarget(game, target.Get()))
      return FinalTargetDraw::Other;
   const uint32_t draw_index = game.final_target_draws++;
   const auto is_color_layer = [&] {
      const auto blend = Blend(call).Describe();
      if (pixel_shader != SPRITE_PS[0] || !blend.BlendEnable || blend.DestBlend != D3D11_BLEND_ONE)
         return false;
      ComPtr<ID3D11DepthStencilState> depth_state;
      UINT stencil_reference;
      call.context->OMGetDepthStencilState(&depth_state, &stencil_reference);
      D3D11_DEPTH_STENCIL_DESC depth = CD3D11_DEPTH_STENCIL_DESC(D3D11_DEFAULT);
      if (depth_state)
         depth_state->GetDesc(&depth);
      return depth.DepthEnable && depth.DepthFunc == D3D11_COMPARISON_LESS;
   };
   if (is_color_layer())
   {
      if (game.color_layer_frame != game.frame)
      {
         game.color_layer_frame = game.frame;
         game.draws_before_color_layer = draw_index;
      }
      return FinalTargetDraw::Other;
   }
   if (game.color_layer_frame == game.frame - 1 && draw_index < game.draws_before_color_layer)
      return game.ui_echo_frame == game.frame ? FinalTargetDraw::CoversUIEcho : FinalTargetDraw::Other;
   if (marks_ui_start)
      MarkUIStart(call, target.Get());
#if DEVELOPMENT
   counters.ui_hidden_draws += hide_ui;
#endif
   return hide_ui ? FinalTargetDraw::HiddenUI : FinalTargetDraw::Other;
}

// ---- Draws ----

// The scene's second and fourth targets of Final ("p4g_feedback_delta", "p4g_vanilla_canvas"), at the size of its first, while the feedback
// runs, and the fifth ("p4g_ui_echo") with what the last frame's UI added through it
struct FeedbackTargets
{
   std::optional<DB::D3D11::Texture> delta;
   std::optional<DB::D3D11::Texture> vanilla_canvas;
   std::optional<DB::D3D11::Texture> ui_echo;

   FeedbackTargets(const Call& call, uint2 size)
   {
      const auto& game = *call.device_data->game;
      if (!size.x || game.frame - game.feedback_frame > 1)
         return;
      // The delta is signed, the canvas 0-1
      vanilla_canvas = Texture(call.device, "p4g_vanilla_canvas"_h, size, DXGI_FORMAT_R10G10B10A2_UNORM);
      if (vanilla_canvas)
         delta = Texture(call.device, "p4g_feedback_delta"_h, size);
      if (delta && game.ui_feedback_frame == game.frame)
         ui_echo = Texture(call.device, "p4g_ui_echo"_h, size);
   }
};

DrawResult Final(const Call& call)
{
   auto& game = *call.device_data->game;
   if (auto* const state = MV::D3D11::GetState(call.context))
   {
      MV::D3D11::RestoreGameBindings(*state);
      // Unless the feedback draws already did (see "AntialiasBeforeFeedback")
      if (state->scene_open && call.draw)
         CloseScene(call, *state);
   }
   call.device_data->MarkPass(PassMarker::MainPostProcessing);
   game.final_drawn = true;
   const Targets targets(call);
   if (const auto target = Resource(targets.color.Get()); target && !IsFinalTarget(game, target.Get()))
      game.final_targets[game.next_final_target++ % game.final_targets.size()] = target.Get();
   if (!call.draw)
      return DrawResult::None;

   // Final reads the antialiased scene in place of the scene, unless the scene target already has it, under the feedback draws
   bool antialiased = game.antialiased_scene_frame == game.frame;
   const auto scene = Input(call, 0);
   if (!antialiased && scene)
   {
      if (const auto view = AntialiasScene(call, scene.Get()))
      {
         call.context->PSSetShaderResources(0, 1, view.GetAddressOf());
         antialiased = true;
      }
   }
   const FeedbackTargets feedback(call, Size(targets.color.Get()));
   ComPtr<ID3D11ShaderResourceView> game_input;
   const auto ui_feedback = feedback.ui_echo ? FindView(call.device, "p4g_ui_feedback"_h) : nullptr;
   if (ui_feedback)
   {
      game_input = Input(call, 1);
      call.context->PSSetShaderResources(1, 1, ui_feedback.GetAddressOf());
      game.ui_echo_frame = game.frame;
   }
   if (feedback.delta)
   {
      // Slot 2 stays empty, as every game blend state max blends FSR's masks there, in red and green only
      ID3D11RenderTargetView* const views[] = {
         targets.color.Get(), feedback.delta->rtv.Get(), nullptr, feedback.vanilla_canvas->rtv.Get(), ui_feedback ? feedback.ui_echo->rtv.Get() : nullptr};
      call.context->OMSetRenderTargets(UINT(std::size(views)), views, targets.depth.Get());
      game.feedback_delta_frame = game.frame;
   }
   RunReplacement(call, {.SceneAntialiased = antialiased, .HasUIFeedback = ui_feedback != nullptr});
   if (feedback.delta)
      targets.Restore(call);
   if (ui_feedback)
      call.context->PSSetShaderResources(1, 1, game_input.GetAddressOf());
   call.context->PSSetShaderResources(0, 1, scene.GetAddressOf());
   return DrawResult::Replaced;
}

// A subtracting sprite (e.g. the evening's color layer) stopped at 0 in the vanilla UNORM target. To get that floor back on fp16 we draw it
// again as black with a MAX blend.
DrawResult SubtractingSprite(const Call& call, const Blend& blend)
{
   auto& game = *call.device_data->game;
   if (!game.max_blend)
   {
      D3D11_BLEND_DESC desc = CD3D11_BLEND_DESC(D3D11_DEFAULT);
      desc.RenderTarget[0].BlendEnable = TRUE;
      desc.RenderTarget[0].SrcBlend = desc.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
      desc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_MAX;
      desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
      if (FAILED(call.device->CreateBlendState(&desc, &game.max_blend)))
         return DrawResult::None;
   }
   RunReplacement(call, {});
   blend.Set(call, game.max_blend.Get());
   RunReplacement(call, {.SpriteMode = CB::SPRITE_ZERO_FLOOR});
   blend.Restore(call);
#if DEVELOPMENT
   counters.floor_draws++;
#endif
   return DrawResult::Replaced;
}

// An alpha blended sprite (the dungeons' TV noise) covers a part of the UI's echo in the target. Drawn again, it takes the same part out of
// our copy of the echo, whose alpha keeps the share that's left for the next frame's feedback draw.
DrawResult CoveringSprite(const Call& call, const Blend& blend)
{
   auto& game = *call.device_data->game;
   const auto ui_echo = DB::FindTexture(call.device, "p4g_ui_echo"_h);
   if (!game.cover_blend)
   {
      D3D11_BLEND_DESC desc = CD3D11_BLEND_DESC(D3D11_DEFAULT);
      desc.RenderTarget[0].BlendEnable = TRUE;
      desc.RenderTarget[0].SrcBlend = desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
      desc.RenderTarget[0].DestBlend = desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
      call.device->CreateBlendState(&desc, &game.cover_blend);
   }
   if (!game.cover_blend || !ui_echo)
      return DrawResult::None;
   RunReplacement(call, {});
   const Targets targets(call);
   call.context->OMSetRenderTargets(1, ui_echo->rtv.GetAddressOf(), targets.depth.Get());
   blend.Set(call, game.cover_blend.Get());
   RunReplacement(call, {});
   blend.Restore(call);
   targets.Restore(call);
   return DrawResult::Replaced;
}

// The game's motion blur: before Final, "sprite_f" draws blend the previous frame's Final target (with the UI) into the scene. Luma's changes
// to that would compound frame over frame, so the sprite takes them back out (see "CB::SPRITE_FEEDBACK_PRE_SCALE"). The additive draw also
// works the blur out by time, or removes it.
DrawResult FeedbackSprite(const Call& call, const D3D11_RENDER_TARGET_BLEND_DESC& blend)
{
   auto& game = *call.device_data->game;
   std::optional<DB::D3D11::Texture> delta;
   ComPtr<ID3D11ShaderResourceView> scene_copy; // The scene under this draw
   if (const auto scene = MV::D3D11::GetState(call.context) ? GetFeedbackScene(call) : nullptr)
   {
      game.feedback_frame = game.frame;
      const auto antialiased = AntialiasBeforeFeedback(call, scene.Get());
      if (game.feedback_delta_frame == game.frame - 1)
         delta = DB::FindTexture(call.device, "p4g_feedback_delta"_h);
      if (delta && blend.RenderTargetWriteMask && blend.BlendEnable && blend.BlendOp == D3D11_BLEND_OP_ADD && blend.SrcBlend == D3D11_BLEND_SRC_ALPHA && blend.DestBlend == D3D11_BLEND_ONE)
      {
         scene_copy = antialiased;
         const auto desc = Describe(scene.Get());
         if (const auto copy = scene_copy ? std::nullopt : Texture(call.device, "p4g_feedback_scene"_h, {desc.Width, desc.Height}))
         {
            call.context->CopyResource(copy->resource.Get(), scene.Get());
            scene_copy = copy->srv;
         }
      }
   }
   CB::LumaGameData shader_data = {
      .SpriteMode = scene_copy ? CB::SPRITE_FEEDBACK_MOTION_BLUR : (delta ? CB::SPRITE_FEEDBACK_DELTA : CB::SPRITE_FEEDBACK_PRE_SCALE),
      // Without Motion Blur it's long enough for the previous frame to be gone
      .FrameTimeRatio = Settings::Get<bool>("MotionBlur") ? game.frame_time * MOTION_BLUR_FRAME_RATES[Settings::Get<int32_t>("MotionBlurLength") == 0 ? 0 : 1] : 1e4f,
   };
   if (!delta)
   {
      RunReplacement(call, shader_data);
      return DrawResult::Replaced;
   }
   // Null in the first frame of frame generation, the UI's echo then stays in its image without the UI
   const auto hudless = scene_copy ? GetHudlessCanvas(call, game.frame - 1) : nullptr;
   const auto canvas = FindView(call.device, "p4g_canvas"_h);
   const auto vanilla_canvas = FindView(call.device, "p4g_vanilla_canvas"_h);
   const auto ui_echo = game.ui_echo_frame == game.frame - 1 ? FindView(call.device, "p4g_ui_echo"_h) : nullptr;
   ID3D11ShaderResourceView* const inputs[] = {delta->srv.Get(), vanilla_canvas.Get(), scene_copy.Get(), hudless.Get(), canvas.Get(), ui_echo.Get()};
   std::array<ComPtr<ID3D11ShaderResourceView>, std::size(inputs)> game_inputs;
   for (UINT i = 0; i < game_inputs.size(); i++)
      game_inputs[i] = Input(call, 1 + i);
   call.context->PSSetShaderResources(1, UINT(std::size(inputs)), inputs);
   RunReplacement(call, shader_data);
   // Frame generation: the same draw again, with only what the last frame's UI added, into its own target
   if (const auto ui_feedback = hudless ? Texture(call.device, "p4g_ui_feedback"_h, Size(scene_copy.Get())) : std::nullopt)
   {
      const Targets targets(call);
      if (std::exchange(game.ui_feedback_frame, game.frame) != game.frame)
      {
         constexpr FLOAT BLACK[4] = {};
         call.context->ClearRenderTargetView(ui_feedback->rtv.Get(), BLACK);
      }
      call.context->OMSetRenderTargets(1, ui_feedback->rtv.GetAddressOf(), nullptr);
      shader_data.SpriteUIFeedbackOnly = 1;
      RunReplacement(call, shader_data);
      targets.Restore(call);
   }
   for (UINT i = 0; i < game_inputs.size(); i++)
      call.context->PSSetShaderResources(1 + i, 1, game_inputs[i].GetAddressOf());
#if DEVELOPMENT
   counters.motion_blur_draws += scene_copy != nullptr;
#endif
   return DrawResult::Replaced;
}

DrawResult Sprite(const Call& call)
{
   auto* const state = MV::D3D11::GetState(call.context);
   if (state)
      MV::D3D11::RestoreGameBindings(*state);
   if (!call.draw)
      return DrawResult::None;
   const FinalTargetDraw final_target_draw = state ? ClassifyFinalTargetDraw(call) : FinalTargetDraw::Other;
   if (final_target_draw == FinalTargetDraw::HiddenUI)
      return DrawResult::Skip;
   const Blend blend(call);
   const auto desc = blend.Describe();
   if (desc.BlendEnable && (desc.BlendOp == D3D11_BLEND_OP_SUBTRACT || desc.BlendOp == D3D11_BLEND_OP_REV_SUBTRACT))
      return SubtractingSprite(call, blend);
   if (final_target_draw == FinalTargetDraw::CoversUIEcho && desc.RenderTargetWriteMask && desc.BlendEnable && desc.BlendOp == D3D11_BLEND_OP_ADD && desc.SrcBlend == D3D11_BLEND_SRC_ALPHA && desc.DestBlend == D3D11_BLEND_INV_SRC_ALPHA)
      return CoveringSprite(call, blend);
   return IsFinalTarget(*call.device_data->game, Resource(Input(call, 0).Get()).Get()) ? FeedbackSprite(call, desc) : DrawResult::None;
}

// Every other draw: the scene's, and the UI's without a sprite
DrawResult OtherDraw(const Call& call)
{
   auto& game = *call.device_data->game;
   auto* const state = MV::D3D11::GetState(call.context);
   if (!state)
      return DrawResult::None;
   if (!call.draw)
   {
      MV::D3D11::RestoreGameBindings(*state);
      return DrawResult::None;
   }
   const uint32_t vertex_shader = call.hashes[size_t(ShaderStage::Vertex)];
   const uint32_t pixel_shader = call.hashes[size_t(ShaderStage::Pixel)];
   if (pixel_shader == UBER_PS)
   {
      // Once a frame, for SMAA's predication, the motion vector fill and "GetFeedbackScene". Final runs with no depth bound, and the depth
      // is cleared after it.
      if (!game.scene_depth)
         game.scene_depth = Resource(Targets(call).depth.Get());
      if (state->active && !state->scene_open && game.scene_frame != game.frame)
         OpenScene(call, *state);
   }
   if (state->scene_open && (vertex_shader == UBER_VS || vertex_shader == EFFECT_VS))
   {
      const DrawResult result = MV::D3D11::DrawScene(*state, call);
#if DEVELOPMENT
      if (result == DrawResult::None && state->markers_filled && Resource(Targets(call).depth.Get()) == game.scene_depth)
      {
         const auto blend = Blend(call).Describe();
         counters.stale_draws += blend.RenderTargetWriteMask && !blend.BlendEnable;
      }
#endif
      return result;
   }
   MV::D3D11::RestoreGameBindings(*state);
   return ClassifyFinalTargetDraw(call) == FinalTargetDraw::HiddenUI ? DrawResult::Skip : DrawResult::None;
}

// ---- Present ----

#if DEVELOPMENT
// The game's limiter spins on "jl" until the frame's time is over. Without that jump it goes on at once. The game's speed follows the frame
// time. We compare the bytes every time, so another build of the exe is left alone.
void UpdateFrameRateLimit(bool unlock)
{
   constexpr uintptr_t LIMITER_RVA = 0x4D2A2B;
   constexpr std::array<uint8_t, 5> LIMITED = {0x48, 0x3B, 0xC3, 0x7C, 0xF5}; // cmp rax, rbx; jl -11
   constexpr std::array<uint8_t, 5> UNLIMITED = {0x48, 0x3B, 0xC3, 0x90, 0x90}; // cmp rax, rbx; nop; nop
   constexpr size_t JUMP_OFFSET = 3;
   auto* const module = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
   const auto* const headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(module + reinterpret_cast<const IMAGE_DOS_HEADER*>(module)->e_lfanew);
   if (headers->OptionalHeader.SizeOfImage < LIMITER_RVA + LIMITED.size())
      return;
   uint8_t* const limiter = module + LIMITER_RVA;
   const auto& current = unlock ? LIMITED : UNLIMITED;
   const auto& wanted = unlock ? UNLIMITED : LIMITED;
   if (std::memcmp(limiter, current.data(), current.size()) == 0)
      System::Memory::PatchMemory(limiter + JUMP_OFFSET, wanted.data() + JUMP_OFFSET, wanted.size() - JUMP_OFFSET);
}
#endif

void OnInitSwapchain(DeviceData& data, IDXGISwapChain*, bool)
{
   auto& game = *data.game;
   game.final_targets = {};
   game.scene_depth.Reset();
   game.depth_copy.Reset();
   game.depth_copy_srv.Reset();
   game.depth_copy_frame = 0;
   game.reset_sr = true;
   if (auto* const state = MV::D3D11::GetState(std::get<ID3D11Device*>(data.device)))
      MV::D3D11::ReleaseSceneResources(*state);
}

void OnPresent(DeviceData& data, IDXGISwapChain*)
{
   auto& game = *data.game;
   auto* const device = std::get<ID3D11Device*>(data.device);
   const bool enabled = Settings::IsEnabled();
#if DEVELOPMENT
   last_counters = std::exchange(counters, {});
   UpdateFrameRateLimit(enabled && UnlockFrameRate);
#endif
   // Over ~10 frames, clamped against hitches and loading
   game.frame_time += (std::clamp(data.GetFrameInfo().timing.time_delta, 1.f / 1000.f, 1.f / 15.f) - game.frame_time) * 0.1f;

   const SR::Type provider = SR::GetActiveType(device);
   if (provider != game.sr_failed)
      game.sr_failed = SR::Type::None;
   const bool can_fill = CanFill(data);
   game.sr_active = enabled && can_fill && SR::IsActive() && provider != SR::Type::None && game.sr_failed == SR::Type::None;
   game.fg_active = enabled && can_fill && FG::ShouldGenerate();
   game.smaa = enabled && Settings::Get<bool>("SMAAEnable");
   game.t2x = game.smaa && !game.sr_active && can_fill && Settings::Get<bool>("SMAAT2x");
   // DLSS's current presets ignore the masks
   game.masks = game.sr_active && ReactiveMask && (provider == SR::Type::Fsr3 || provider == SR::Type::Fsr4 || provider == SR::Type::LumaTaa || provider == SR::Type::XeSS);
   // Any frame the upscaler didn't draw (menus, loading, or when it was just picked) restarts its history at the next one
   game.reset_sr = !std::exchange(game.sr_drawn, false);
   // The upscalers' mip bias at native resolution. XeSS wants none there.
   Resources::Samplers::SetLodBias(data.device, game.sr_active && provider != SR::Type::XeSS ? -1.f : 0.f);

   if (auto* const state = MV::D3D11::GetState(device))
   {
      const bool was_active = state->active;
      // A scene that Final didn't close ends here, without the fill
      MV::D3D11::EndFrame(*state, game.sr_active || game.fg_active || game.t2x || MotionVectorsEnable || ForceJitter);
      if (was_active && !state->active)
         MV::D3D11::ReleaseSceneResources(*state);
      else if (state->reactive_target && !game.masks)
         MV::D3D11::ReleaseReactiveMasks(*state);
      if (game.depth_copy && !state->active && game.frame - game.smaa_frame > IDLE_RELEASE_FRAMES)
      {
         game.depth_copy.Reset();
         game.depth_copy_srv.Reset();
      }
   }
   game.final_drawn = false;
   game.motion_ready = false;
   game.final_target_draws = 0;
   game.scene_depth.Reset();
   ++game.frame;
}

// The vanilla UNORM targets clamped the blend source, which the fp16 upgrade drops. We restore that in "effect_f", but keep color above 1
// for HDR. The replacement files of the uber shader, "sprite_f" and "movie_frag" clamp themselves.
std::optional<std::vector<uint8_t>> PatchBytecode(ShaderStage stage, uint32_t hash, std::span<const uint8_t> code, std::span<const uint8_t>)
{
   if (stage != ShaderStage::Pixel || hash != EFFECT_PS)
      return std::nullopt;
   return Shaders::Patching::ClampOutput0(code, Shaders::Patching::OutputClamp::BlendInput);
}

void UpdateInstanceData(CB::LumaInstanceData& data, const Game::GameDeviceData* game, const Resolutions&)
{
   data.GameData = game ? game->shader_data : CB::LumaGameData{};
}

// ---- Settings ----

using Resources::LumaCBuffers::cb_luma_global_settings;
using Settings::Range;
using Settings::Setting;
using Settings::Sources::Binding;

// For what lasts a session
Settings::Value KeepDefault(const Setting& setting, const Settings::Value&)
{
   return setting.default_value;
}

const Setting SETTINGS[] = {
   {
      .key = "SMAAEnable",
      .label = "SMAA Enable",
      .tooltip = "Replaces the game's FXAA with SMAA (works with the game's Anti Aliasing setting on or off; not used with DLSS/FSR/XeSS or Luma TAA).",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = true,
      .live = true,
   },
   {
      .key = "SMAAT2x",
      .label = "SMAA T2x",
      .tooltip = "Smoother edges and less shimmering, by blending each frame with the previous one.\nCan look slightly softer in motion. Not used with DLSS/FSR/XeSS or Luma TAA.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = false,
      .live = true,
   },
   {
      .key = "RCASSharpness",
      .label = "RCAS Sharpness",
      .tooltip = "Sharpening applied on top of anti-aliasing (0 = off).",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = 0.f,
      .range = Range{0.f, 1.f},
      .live = true,
   },
#if DEVELOPMENT
   {
      .key = "SMAAPredication",
      .label = "SMAA Predication",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&SmaaPredication},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "SMAAPredicationTolerance",
      .label = "SMAA Predication Tolerance",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = 0.02f,
      .range = Range{0.002f, 0.2f},
      .format = "%.3f",
      .source = Binding{&SmaaPredicationTolerance},
      .live = true,
      .save_value = KeepDefault,
   },
#endif
   {
      .key = "HDRTonemap",
      .label = "HDR Tonemap",
      .tooltip = "Disable to compare with the vanilla SDR curve.",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = true,
      .source = Binding{&cb_luma_global_settings.GameSettings.HDRTonemap},
      .live = true,
   },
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
      .key = "MotionBlur",
      .label = "Motion Blur",
      .tooltip = "The game's motion blur, which leaves a trail behind anything that moves.",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = true,
      .live = true,
   },
   {
      .key = "MotionBlurLength",
      .label = "Motion Blur Length",
      .tooltip = "How long the motion blur trail is. It stays the same at any frame rate.\nNormal: matches the original game at 30 FPS.\nShort: matches the original game at 60 FPS.",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = 1,
      .enum_labels = MOTION_BLUR_LENGTHS,
      .live = true,
   },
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
      .live = true,
      .save_value = KeepDefault,
   },
#if DEVELOPMENT
   {
      .key = "UnlockFPS",
      .label = "Unlock FPS",
      .tooltip = "Removes the game's frame rate limit (120 FPS at most). V-Sync still limits it. Some game logic may run too fast at very high\nframe rates. Not saved.",
      .category = "Frame Rate",
      .game_table = "FrameRate",
      .visibility = Settings::Visibility::Development,
      .default_value = false,
      .source = Binding{&UnlockFrameRate},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "MVEnable",
      .label = "MV Enable",
      .tooltip = "Draws the scene with the motion vector shaders without an upscaler. The image must not change. Not saved.",
      .category = "Motion Vectors",
      .game_table = "MotionVectors",
      .visibility = Settings::Visibility::Development,
      .default_value = false,
      .source = Binding{&MotionVectorsEnable},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "MVForceJitter",
      .label = "MV Force Jitter",
      .category = "Motion Vectors",
      .game_table = "MotionVectors",
      .visibility = Settings::Visibility::Development,
      .default_value = false,
      .source = Binding{&ForceJitter},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "MVDisableJitter",
      .label = "MV Disable Jitter",
      .category = "Motion Vectors",
      .game_table = "MotionVectors",
      .visibility = Settings::Visibility::Development,
      .default_value = false,
      .source = Binding{&DisableJitter},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "MVAlphaBlended",
      .label = "MV Alpha Blended",
      .tooltip = "Alpha blended scene draws write their own motion vectors, weighted by their alpha (else they keep what's behind them).",
      .category = "Motion Vectors",
      .game_table = "MotionVectors",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&AlphaMotionVectors},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "ReactiveMask",
      .label = "Reactive Mask",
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
      .label = "Reactive Scale",
      .category = "Motion Vectors",
      .game_table = "MotionVectors",
      .visibility = Settings::Visibility::Development,
      .default_value = 2.f,
      .range = Range{0.f, 4.f},
      .source = Binding{&ReactiveScale},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "ReactiveThreshold",
      .label = "Reactive Threshold",
      .tooltip = "Reactivity under it is 0, over it 0.9. At 0 it's only scaled and capped.",
      .category = "Motion Vectors",
      .game_table = "MotionVectors",
      .visibility = Settings::Visibility::Development,
      .default_value = 0.5f,
      .range = Range{0.f, 1.f},
      .source = Binding{&ReactiveThreshold},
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
   return Settings::Get<bool>("SMAAEnable") ? Reason() : "Enable SMAA first.";
}

Reason SharpnessDisabled()
{
   return Settings::Get<bool>("SMAAEnable") || SR::IsActive() ? Reason() : "Enable SMAA or Super Resolution first.";
}

Reason MotionBlurLengthDisabled()
{
   return Settings::Get<bool>("MotionBlur") ? Reason() : "Enable Motion Blur first.";
}

Reason VideoBoostDisabled()
{
   return Settings::Get<bool>("VideoAutoHDREnable") ? Reason() : "Enable Video AutoHDR first.";
}

const Settings::Compatibility::Rule RULES[] = {
   {.id = "p4g_smaa", .setting = "SMAAEnable", .check = SmaaDisabled},
   {.id = "p4g_t2x", .setting = "SMAAT2x", .check = T2xDisabled},
   {.id = "p4g_sharpness", .setting = "RCASSharpness", .check = SharpnessDisabled},
   {.id = "p4g_motion_blur", .setting = "MotionBlurLength", .check = MotionBlurLengthDisabled},
   {.id = "p4g_video", .setting = "VideoAutoHDRBoost", .check = VideoBoostDisabled},
};

#if DEVELOPMENT
void DrawDevelopment(DeviceData& data)
{
   if (const auto* const state = MV::D3D11::GetState(std::get<ID3D11Device*>(data.device)))
   {
      const auto& stats = state->last_stats;
      UI::Widgets::Property("Motion vectors", std::format("{} draws ({} matched, {} with last frame's joints, {} camera only), {} jitter draws ({} reactive), {} stale", stats.motion_vector_draws, stats.matched, stats.previous_palettes, stats.camera_only, stats.jitter_draws, stats.reactive_draws, last_counters.stale_draws));
      UI::Widgets::Property("Refused", std::format("{} shaders, {} other camera", stats.rejected[size_t(MV::Reject::Shaders)], stats.rejected[size_t(MV::Reject::OtherCamera)]));
   }
   UI::Widgets::Property("Last frame", std::format("upscaler {}, T2x {}, UI starts {}, replayed blits {}", last_counters.sr_ran, last_counters.t2x_resolved, last_counters.ui_starts, last_counters.replayed_blits));
}
#endif

constexpr std::string_view DESCRIPTION =
   "Luma for \"Persona 4 Golden\" is developed by DristoforColumb and is open source and free.\n"
   "It adds HDR, 16x anisotropic filtering and frame generation (FSR, DLSS or XeSS).\n"
   "It replaces the game's FXAA with SMAA (with T2x), DLAA, Luma TAA, or FSR 3/4 or XeSS at native resolution.\n"
   "Do NOT run another HDR mod (e.g. RenoDX) alongside it.\n"
   "Thanks to the Luma team and contributors.\n"
   "If you enjoy it, consider donating.";
constexpr std::string_view CREDITS[] = {"DristoforColumb", "RenoDX (HDR tonemap method)", "SMAA (Iryoku)", "AMD FidelityFX (RCAS + FSR)", "NVIDIA NGX (DLSS)", "Intel XeSS"};
constexpr Game::Link LINKS[] = {{"Buy DristoforColumb a Coffee on ko-fi", "https://ko-fi.com/dristoforcolumb"}, {"Join our \"HDR Den\" Discord", "https://discord.gg/J9fM3EVuEZ"}, {"Contribute on Github", "https://github.com/Filoppi/Luma-Framework"}};
} // namespace

void Luma::Game::Init()
{
   SetInfo({.version = "2.0.0", .description = DESCRIPTION, .credits = CREDITS, .links = LINKS});
   Settings::Register(SETTINGS);
   Settings::Compatibility::Register(RULES);
   // Paper white is the user's, not the OS reference level
   Settings::SetDefault(Display::Keys::LINK_OS_WHITE_LEVEL, false);
   SMAA::SetFeatures({.morphological_edges = true, .edgeness_predication = true, .t2x = true, .t2x_uv_velocity = true});

   // The scene stays gamma encoded (1 = paper white) up to Final's display map, which pre-scales it by the game and UI paper white (UI draw
   // type 2). The UI then blends on it as in vanilla, and the composition encodes to scRGB.
   SetOptions({
      .cbuffers = {.settings_slot = 13, .data_slot = 12, .update_luma_instance_data = UpdateInstanceData}, // The game binds 0-4, the motion vector patch adds b9 and b10
      .smaa = true,
      .samplers = {.upgrade = true, .force_upgrade_linear = true}, // The game's samplers are trilinear
      .patching = {.patch_sync = PatchBytecode},
      .swapchain = {.mode = Display::Swapchain::Mode::Mirror, .hdr_output = Display::Swapchain::OutputMode::ScRgb, .borderless = true, .upgrade_buffer = true},
      .composition = {.post_process_space = 0, .early_display_encoding = false, .vanilla_encoding = 1, .gamma_correction = 1, .gamut_mapping = 1, .ui_draw_type = 2},
      .sr = {.enable = true, .hdr = true, .inverted_depth = false, .mvs_jittered = false, .auto_exposure = false},
      .fg = {.enable = true},
      .device_data = GameDeviceDataType::Of<GameDeviceData>(),
      .supported_apis = {Api::D3D11},
   });
   // The scene target and the target Final writes and the UI draws on. Both are at the render resolution, which can differ from the window's,
   // so we also need the aspect ratio filter. The 2048x2048 shadow map stays 8 bit.
   using Resources::Upgrade::SizeFilters;
   Resources::Upgrade::SetRules({.formats = {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_TYPELESS}, .size_filters = SizeFilters::SwapchainResolution | SizeFilters::SwapchainAspectRatio});
   for (const auto name : {"p4g_sr_output", "p4g_exposure", "p4g_predication", "p4g_smaa", "p4g_rcas", "p4g_feedback_delta", "p4g_vanilla_canvas", "p4g_feedback_scene", "p4g_ui_feedback", "p4g_ui_echo", "p4g_canvas", "p4g_hudless"})
      DB::RegisterRuntimeTexture(name);

   Events events = {.on_init_swapchain = OnInitSwapchain, .on_present = OnPresent};
#if DEVELOPMENT
   events.on_draw_development = DrawDevelopment;
#endif
   D3D11::Events d3d11_events = {
      .on_shader_draw = {
         {FINAL_PS, Final},
         {SPRITE_PS, Sprite},
         {SWAPCHAIN_BLIT_PS, SwapchainBlit},
      },
      .on_draw_or_dispatch = OtherDraw,
   };
   MV::D3D11::AddEvents(events, d3d11_events, MOTION_VECTORS);
   SetEvents(events);
   SetEvents(d3d11_events);
#if DEVELOPMENT
   Trace::RegisterCounter("sr.ran", &last_counters.sr_ran);
   Trace::RegisterCounter("smaa.t2x_resolved", &last_counters.t2x_resolved);
   Trace::RegisterCounter("aa.feedback_resolves", &last_counters.feedback_resolves);
   Trace::RegisterCounter("feedback.motion_blur_draws", &last_counters.motion_blur_draws);
   Trace::RegisterCounter("ui.hidden_draws", &last_counters.ui_hidden_draws);
   Trace::RegisterCounter("sprite.floor_draws", &last_counters.floor_draws);
   Trace::RegisterCounter("mv.stale_draws", &last_counters.stale_draws);
   Trace::RegisterCounter("fg.ui_starts", &last_counters.ui_starts);
   Trace::RegisterCounter("fg.replayed_blits", &last_counters.replayed_blits);
   static constexpr uint32_t UBER[] = {UBER_PS}, MOVIE[] = {MOVIE_PS}, EFFECT[] = {EFFECT_PS}, SHADOW[] = {SHADOW_PS};
   static constexpr std::pair<std::string_view, std::span<const uint32_t>> NAMES[] = {
      {"Final (FXAA + Contrast)", FINAL_PS},
      {"Mesh (custom_ps_Prim_Flat)", UBER},
      {"Sprite", SPRITE_PS},
      {"Swapchain Blit (ps_prim_2d_sys)", SWAPCHAIN_BLIT_PS},
      {"Movie", MOVIE},
      {"Effect", EFFECT},
      {"Shadow Map", SHADOW},
   };
   for (const auto& [name, hashes] : NAMES)
      Shaders::Database::SetDebugName(name, hashes);
#endif
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
