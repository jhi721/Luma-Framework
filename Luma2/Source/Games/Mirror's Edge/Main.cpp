#include "Luma.hpp"
#include "DeviceData/ViewProjectionCamera.hpp"
#include "Draw/Draw.hpp"
#include "Effects/MotionVectors/D3D11/D3D11MotionVectors.hpp"
#include "Effects/MotionVectors/MotionVectorCoverage.hpp"
#include "Effects/RCAS/D3D11/D3D11Rcas.hpp"
#include "Effects/SMAA/D3D11/D3D11Smaa.hpp"
#include "Effects/SuperResolution/D3D11/D3D11SuperResolution.hpp"
#include "Log/Log.hpp"
#include "Shaders/D3D11/D3D11Variants.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShaderOutputClamp.hpp"
#include "Trace/Trace.hpp"
#include "UI/UI.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <format>
#include <optional>
#include <shared_mutex>
#include <span>
#include <unordered_set>
#include <utility>
#include <vector>
#include <wrl/client.h>

using namespace Luma;
using Microsoft::WRL::ComPtr;

struct Luma::Game::GameDeviceData
{
   uint32_t frame = 1;
   // Decided at present for the whole next frame
   bool sr_active = false; // Not with the game's MSAA: the motion vector draws refuse a multisampled scene
   bool smaa = false;
   bool t2x = false;
   float rcas_sharpness = 0.f;
   bool msaa_resolve = false;
   bool hide_ui = false;
   bool jitter = false; // The upscaler drew the last frame: a frame it skips would reach the screen jittered
   bool reset_sr = true;

   bool sr_drawn = false;
   bool filled = false; // The fill wrote this frame's motion vectors
   int t2x_phase = -1; // Chosen when the scene opens, -1 without jitter
   bool t2x_resolved = false;
   bool t2x_history = false; // The previous frame resolved
   bool msaa_resolved = false; // The game resolved a multisampled scene this frame
   bool msaa_active = false; // And in the last one: this frame's coverage draws come before its resolves

   // The canvas TdMotionBlur wrote this frame, for Hide Gameplay UI
   ComPtr<ID3D11Resource> canvas;
   // TdToneMapping's exposure (t3, 1x1, exposure / 64), kept across frames: the MSAA resolves and the upscaler run before this frame's is
   // written
   ComPtr<ID3D11ShaderResourceView> exposure;

   // The scene's last copy (the game's CopyResource of it, or TdDirectionalHaze's target), which the first post pass mostly reads in its
   // place
   ComPtr<ID3D11Resource> last_scene_copy;
   ComPtr<ID3D11RenderTargetView> scene_copy_rtv;
   ComPtr<ID3D11ShaderResourceView> scene_srv; // The fill's view of the scene
   ComPtr<ID3D11Buffer> fill_constants;
   ComPtr<ID3D11BlendState> rgb_blend; // The scene's alpha is the linear depth the post passes read
   // The depth view OpenScene refused (not output sized), reset at present
   ID3D11DepthStencilView* refused_dsv = nullptr;
   Camera camera; // The upscaler's last one
};

namespace {
using Game::DrawResult;
using Game::D3D11::Call;
using Math::uint2;
namespace DB = Resources::Database;
namespace SR = Effects::SR;
namespace MV = Effects::MotionVectors;

// Mirror's Edge (2008, Steam) is x86 UE3 on D3D9: it runs through dgVoodoo (D3D9 -> D3D11), so every hash is a dgVoodoo 2.87.5 (ps_5_0)
// and 2.81.3 (ps_4_0, for Linux) translation, in pairs, mapped offline from the cooked RefShaderCache.
// TdToneMapping is the only grade of the post chain (HDR -> LDR); GammaCorrection replaces it when the "TdTonemapping" system setting is
// off, and ends the menu's 1280x720 scene.
constexpr uint32_t TONEMAP[] = {0x1A760388, 0x602DA054};
constexpr uint32_t GAMMA_CORRECTION[] = {0x0160196C, 0x87D136D3};
// The last scene pass: it writes the canvas the HUD then draws onto
constexpr uint32_t MOTION_BLUR[] = {0x4177BC6E, 0xA99AD9DD};
// It stays in the scene: it adds its haze per pixel from the scene alpha's depth, which keeps the jitter, so after the upscaler
// silhouettes against the sky would alternate between two haze amounts every frame. It keeps the alpha, which the fill reads.
constexpr uint32_t DIRECTIONAL_HAZE[] = {0x19BCE666, 0x9C77EAD7};
// The scene's first post passes: the first one drawn ends the motion vector frame, and the upscaler runs right before it. DOF And Bloom
// Gather (and Max Samples), DOF And Bloom Blend, engine Motion Blur (and Dynamic Velocities Only; off in the shipped chain), Uber Post
// Process Blend (cooked, unused), then TdToneMapping and GammaCorrection, which end a chain without the others.
constexpr uint32_t SCENE_POST[] = {0x2BE8B514, 0x587465D1, 0xB977A1C4, 0x69A1F64A, 0x780BCE69, 0x8B012337, 0x8F95BB29, 0x37EF3D5C, 0xFF77A7B0, 0xE9224963, 0xFC10C0BD, 0x39B803FA, 0x1A760388, 0x602DA054, 0x0160196C, 0x87D136D3};
constexpr uint32_t VIDEO[] = {0xE41621CF, 0x7EBF990A, 0xB19ED21F, 0xC430F4E0};
// Passes drawn onto the post-tonemap canvas, which used to be UNORM: it clamped their output (dgVoodoo drops the SM3 _sat). The Td UI blur
// and alpha passes write the fp16 UI target, which never clamped, so they get no clamp.
// UI drawn straight onto the canvas: Simple Element, Simple Element Gamma (HUD, text), Simple Element Masked Gamma, menu panels
constexpr uint32_t UI_SATURATE[] = {0x088F76F5, 0x889B0C84, 0xD81C8836, 0x3DFF6336, 0xC39EFBF2, 0x5325C38B, 0xACB81A27, 0x6B9A89FF};
// Passes over the scene they read, whose upper clamp would clip it: Td UI Compositing (lerp(scene, UI, UI.a)), pause background blur,
// sniper scope, hurt filter, speed lines
constexpr uint32_t SCENE_BLEND_INPUT[] = {0xA5AC2B70, 0xFB0A84E8, 0x713B6AF9, 0xBFF59A82, 0x946977C0, 0xC982CDCC, 0x70AD2D05, 0x15B360EC, 0x26F03F7F, 0x63D0CA51};

constexpr float CENTIMETERS = 0.01f; // Unreal units in meters

#if DEVELOPMENT
// 0 or 1: settings bind no bool
int32_t MotionVectorsWithoutUpscaler = 0;
int32_t ForceJitter = 0;
int32_t ReactiveMask = 1;
float ReactiveScale = 1.f; // The alpha blended draws' reactivity, scaled (AMD's default 1)
float ReactiveThreshold = 0.5f; // Under it 0, over it 0.9 (AMD's 0.2). 0: the scaled reactivity, capped at 0.9
int32_t SmaaPredication = 1;
float SmaaPredicationTolerance = 0.02f;
int32_t MsaaAverageDepth = 0; // The game's averaged depth in the resolved alpha, for halo A/B
int32_t MsaaCoverage = 1;
#else
constexpr bool MotionVectorsWithoutUpscaler = false;
constexpr bool ForceJitter = false;
constexpr int32_t ReactiveMask = 1;
constexpr float ReactiveScale = 1.f;
constexpr float ReactiveThreshold = 0.5f;
constexpr bool SmaaPredication = true;
constexpr float SmaaPredicationTolerance = 0.02f; // See "Luma_ME_DepthExtract.cs_5_0.hlsl"
constexpr bool MsaaAverageDepth = false;
constexpr bool MsaaCoverage = true;
#endif

// The last frame's, for the settings (the presenting thread's) and the development tools
bool msaa_active_shown = false;
bool sr_active_shown = false;

struct Counters
{
   uint32_t msaa_resolves = 0;
   uint32_t msaa_coverage = 0; // Draws with their alpha to coverage pixel shader
   uint32_t smaa = 0;
   uint32_t smaa_predicated = 0;
   uint32_t smaa_t2x = 0; // SMAA runs that resolved T2x
   uint32_t sr_draws = 0;
};

Counters counters; // This frame's so far
Counters last_counters; // The last complete frame's

// ---- Motion vectors: vc4 (cb4 past dgVoodoo's 20 rows) holds the view projection at c0-c3 in every scene vertex shader (not translated),
// the camera position at c4, the world matrix at c5-c8 (skinned: bones c5-c229, world matrix c230-c233), all row vector matrices. Mass
// Effect (2007), same engine family and wrapper, has the same layout. ----
constexpr uint32_t VIEW_PROJECTION_ROW = MV::Patch::DgVoodoo::OBJECT_ROW_OFFSET;
constexpr size_t VIEW_PROJECTION_OFFSET = VIEW_PROJECTION_ROW * 16;
constexpr size_t MATRIX_SIZE = 4 * 16;
// One camera kind: the layout already requires its first row, and the camera position moves with it, for camera facing vertices
constexpr MV::Camera CAMERAS[] = {{.type = MV::CameraType::ViewProjection, .row = VIEW_PROJECTION_ROW, .rows_read = 1, .row_vectors = true, .camera_rows = 5}};
// The LocalToWorld rows the shaders read
constexpr MV::TieBreakRow TIE_BREAK_ROWS[] = {
   {.row = VIEW_PROJECTION_ROW + 230, .row_vectors = true},
   {.row = VIEW_PROJECTION_ROW + 5, .row_vectors = true},
   {.row = VIEW_PROJECTION_ROW + 10, .row_vectors = true},
   {.row = VIEW_PROJECTION_ROW + 11, .row_vectors = true},
};

std::array<float, 16> ReadViewProjection(const std::vector<uint8_t>& constants)
{
   std::array<float, 16> matrix;
   std::memcpy(matrix.data(), constants.data() + VIEW_PROJECTION_OFFSET, sizeof(matrix));
   return matrix;
}

// The main view's camera: not mirrored (a planar reflection's) and projecting (clip w, each row's 4th value, depends on the position: a
// screen space draw can have an identity one)
bool IsMainViewCamera(const std::vector<uint8_t>& constants)
{
   const auto m = ReadViewProjection(constants);
   return Math::GetDeterminant(m.data()) >= 0.0 && std::abs(double(m[3])) + std::abs(double(m[7])) + std::abs(double(m[11])) >= 0.5;
}

// The fp16 scene, single sample, with a shader resource bind (the fill and the upscaler read it). A multisampled scene is refused here only
// on MSAA's first frame: `msaa_active` then stops this path.
bool AcceptSceneColor(const D3D11_RENDER_TARGET_VIEW_DESC& view, const D3D11_TEXTURE2D_DESC& texture)
{
   return view.Format == DXGI_FORMAT_R16G16B16A16_FLOAT && texture.ArraySize == 1 && texture.SampleDesc.Count == 1 && (texture.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0;
}

// FSR and Luma TAA read the masks the alpha blended draws write. DLSS's current presets and XeSS don't need them.
bool ReactiveMaskUsed(const DeviceData& data)
{
   if (!ReactiveMask || !data.game->sr_active)
      return false;
   const auto provider = SR::GetActiveType(std::get<ID3D11Device*>(data.device));
   return provider == SR::Type::Fsr3 || provider == SR::Type::Fsr4 || provider == SR::Type::LumaTaa;
}

bool CanFill(const DeviceData& data)
{
   return DB::HasShader(std::get<ID3D11Device*>(data.device), "ME_MotionVectorFill"_h);
}

void FillMarkers(ID3D11DeviceContext* context, DeviceData& data);

// MSAA alpha to coverage: the game's own patch
constexpr MV::PixelPatch COVERAGE_PATCH = MV::PixelPatch::Game0;

std::vector<uint8_t> PatchPixelShader(MV::PixelPatch patch, const uint8_t* code, size_t size, std::string* error)
{
   return patch == COVERAGE_PATCH ? MV::Coverage::PatchPixelShader(code, size, error) : std::vector<uint8_t>();
}

constexpr MV::D3D11::Config MOTION_VECTORS = {
   .layout = MV::Patch::DgVoodoo::MakeLayout(VIEW_PROJECTION_ROW),
   .cameras = CAMERAS,
   .tie_break_rows = TIE_BREAK_ROWS,
   .frame_camera = CAMERAS[0],
   .accept_scene_color = AcceptSceneColor,
   .reactive_mask_used = ReactiveMaskUsed,
   .can_fill = CanFill,
   .targets_only = true,
   .patch_pixel_shader = PatchPixelShader,
   .fill_markers_before_blend = FillMarkers,
   .accept_frame_camera = IsMainViewCamera,
   // The paper scraps blown around (VS 0xDA140247) are vertices the CPU rewrites each frame under a fixed LocalToWorld: their motion comes
   // from their previous vertices, read past the second run's resources (t64-t79)
   .previous_vertices_slot = MV::Patch::DgVoodoo::PREVIOUS_RESOURCES_SLOT + MV::Patch::DgVoodoo::RESOURCE_SLOTS,
};

// ---- Helpers ----

ComPtr<ID3D11ShaderResourceView> Input(const Call& call, UINT slot)
{
   ComPtr<ID3D11ShaderResourceView> view;
   call.context->PSGetShaderResources(slot, 1, &view);
   return view;
}

ComPtr<ID3D11RenderTargetView> Target(const Call& call)
{
   ComPtr<ID3D11RenderTargetView> view;
   call.context->OMGetRenderTargets(1, &view, nullptr);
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

auto Texture(ID3D11Device* device, uint64_t key, uint2 size, DXGI_FORMAT format, UINT bind)
{
   return DB::GetTexture(device, key, size.x, size.y, format, D3D11_BIND_SHADER_RESOURCE | bind);
}

uint2 Groups(uint2 size)
{
   return {(size.x + 7) / 8, (size.y + 7) / 8};
}

// One of Luma's compute passes. The outputs are bound before the inputs, which D3D11 would null while they alias a bound UAV, and nothing
// stays bound after it. The caller saves the state.
template <size_t OutputCount, size_t InputCount>
void Dispatch(ID3D11DeviceContext* context, uint64_t shader, const std::array<ID3D11UnorderedAccessView*, OutputCount>& outputs, const std::array<ID3D11ShaderResourceView*, InputCount>& inputs, uint2 groups, const DB::CustomData& custom = {})
{
   constexpr std::array<ID3D11UnorderedAccessView*, OutputCount> NO_OUTPUTS = {};
   constexpr std::array<ID3D11ShaderResourceView*, InputCount> NO_INPUTS = {};
   DB::BindShader(context, shader, custom);
   context->CSSetShaderResources(0, UINT(InputCount), NO_INPUTS.data());
   context->CSSetUnorderedAccessViews(0, UINT(OutputCount), outputs.data(), nullptr);
   context->CSSetShaderResources(0, UINT(InputCount), inputs.data());
   context->Dispatch(groups.x, groups.y, 1);
   context->CSSetUnorderedAccessViews(0, UINT(OutputCount), NO_OUTPUTS.data(), nullptr);
   context->CSSetShaderResources(0, UINT(InputCount), NO_INPUTS.data());
}

// ---- The scene ----

// Opens the scene at the frame's first mesh draw into output sized depth: takes the scene depth, rolls the last frame's camera and objects
// over and picks the jitter the whole scene draws with. Once per present (the HUD and later passes never reopen it).
void OpenScene(const Call& call, MV::D3D11::State& state, ID3D11DepthStencilView* dsv)
{
   auto& game = *call.device_data->game;
   const uint2 depth_size = Size(dsv);
   if (depth_size != call.device_data->GetResolutions().output)
   {
      game.refused_dsv = dsv;
      return;
   }
   // The menu draws its scene twice: first into a 1280x720 viewport of the same output sized targets (then GammaCorrection), then at full
   // size. Only the full size one is the scene.
   UINT viewport_count = 1;
   D3D11_VIEWPORT viewport = {};
   call.context->RSGetViewports(&viewport_count, &viewport);
   if (viewport_count == 0 || viewport.Width != float(depth_size.x) || viewport.Height != float(depth_size.y))
      return;
   // A vertex shader already found not to draw meshes (screen space, no constants)
   {
      const std::shared_lock lock(state.mutex);
      if (const auto known = state.vertex_shaders.find(call.hashes[size_t(ShaderStage::Vertex)]); known != state.vertex_shaders.end() && !known->second.shader)
         return;
   }
   // Planar reflections (SceneCaptureReflectActor: the main menu, Edge_Pt2, Factory_Arena) draw a mirrored view into the scene's own targets
   // before the main view, at their texture's size: the viewport check misses them only when the output has that size. Before the buffer's
   // first copied upload the view is unknown and opens it (the frame's camera is still checked).
   if (ID3D11Buffer* const object_buffer = state.bound_states.object_buffer)
   {
      constexpr size_t END = VIEW_PROJECTION_OFFSET + MATRIX_SIZE;
      const auto constants = state.constants.Snapshot(state.constants.Register(object_buffer), END, END);
      if (constants && constants->size() >= END && !IsMainViewCamera(*constants))
         return;
   }
   game.last_scene_copy.Reset();
   // Halton (2, 3) over the upscaler's phase count, in pixels
   Math::float2 jitter;
   if ((game.sr_active && game.jitter) || ForceJitter)
   {
      const unsigned int phase = game.frame % unsigned(std::max(SR::GetJitterPhases(call.device), 1));
      jitter = {SR::HaltonSequence(phase, 2), SR::HaltonSequence(phase, 3)};
   }
   // SMAA T2x: two phases a quarter pixel off diagonally, only after a resolved frame. The projection moves opposite to the sample offsets
   // (0.25, 0.25) then (-0.25, -0.25) of SMAA.hlsl's subsample indices 1 and 2.
   if (game.t2x && game.t2x_history)
   {
      game.t2x_phase = int(game.frame & 1);
      const float shift = game.t2x_phase == 0 ? -0.25f : 0.25f;
      jitter = {shift, shift};
   }
   if (!MV::D3D11::BeginFrame(state, dsv, depth_size, jitter))
      game.t2x_phase = -1;
}

// The scene's camera, null without one
std::optional<Camera> GetSceneCamera(const MV::D3D11::State& state)
{
   return state.camera ? MakeViewProjectionCamera(ReadViewProjection(*state.camera).data(), /*row_vectors*/ true, CENTIMETERS) : std::nullopt;
}

// The upscalers' depth and the camera motion of the texels no draw wrote, from the scene's alpha, with the reactive masks if
// `write_masks` (see "Luma_ME_MotionVectorFill.cs_5_0.hlsl"). The caller saves the state.
bool FillMotionVectors(ID3D11DeviceContext* context, DeviceData& data, MV::D3D11::State& state, bool write_masks)
{
   auto& game = *data.game;
   auto* const device = std::get<ID3D11Device*>(data.device);
   const auto camera = GetSceneCamera(state);
   if (!camera || !state.scene_color || !state.uav || !state.device_depth_uav || !CanFill(data))
      return false;
   if (Resource(game.scene_srv.Get()) != state.scene_color)
   {
      game.scene_srv.Reset();
      if (FAILED(device->CreateShaderResourceView(state.scene_color.Get(), nullptr, &game.scene_srv)))
         return false;
   }
   constexpr D3D11_BUFFER_DESC CONSTANTS_DESC = {.ByteWidth = sizeof(CB::MotionVectorFillConstants), .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_CONSTANT_BUFFER};
   if (!game.fill_constants && FAILED(device->CreateBuffer(&CONSTANTS_DESC, nullptr, &game.fill_constants)))
      return false;
   CB::MotionVectorFillConstants constants = {
      .jitter_ndc = state.jitter_ndc,
      // Device depth = x + y / view depth, which the scene's alpha has in game units
      .depth_from_view = {camera->view_to_clip[10] / camera->view_to_clip[11], camera->view_to_clip[14] / camera->view_to_clip[11] / CENTIMETERS},
      .reactive_scale = ReactiveScale,
      .reactive_threshold = ReactiveThreshold,
      .reactive_enabled = write_masks ? 1.f : 0.f,
   };
   const auto& reprojection = state.reprojection.m;
   for (size_t row = 0; row < 4; row++)
      constants.reprojection[row] = {float(reprojection[row * 4]), float(reprojection[row * 4 + 1]), float(reprojection[row * 4 + 2]), float(reprojection[row * 4 + 3])};
   context->UpdateSubresource(game.fill_constants.Get(), 0, nullptr, &constants, 0, 0);
   // The scene and the motion vectors may be bound as render targets
   context->OMSetRenderTargets(0, nullptr, nullptr);
   context->CSSetConstantBuffers(0, 1, game.fill_constants.GetAddressOf());
   Dispatch(context, "ME_MotionVectorFill"_h,
      std::array{state.uav.Get(), state.device_depth_uav.Get(), write_masks ? state.reactive_uav.Get() : nullptr, write_masks ? state.transparency_uav.Get() : nullptr},
      std::array{game.scene_srv.Get(), write_masks ? state.reactive_target_srv.Get() : nullptr}, Groups(state.scene_size));
   game.filled = true;
   return true;
}

// The marker texels' camera motion from the opaque scene's depth, before the first blended draw (the end of the scene fills the rest and the
// masks)
void FillMarkers(ID3D11DeviceContext* context, DeviceData& data)
{
   if (auto* const state = MV::D3D11::GetState(context))
      FillMotionVectors(context, data, *state, /*write_masks*/ false);
}

// The upscaler's output back into the scene and, if the post pass reads one, the scene's copy, without its alpha (the linear depth the post
// passes read). Both: a post pass that draws onto the scene and resolves it again would otherwise resolve the jittered scene.
bool CopyBack(const Call& call, const MV::D3D11::State& state, ID3D11ShaderResourceView* output, ID3D11Resource* scene_copy)
{
   auto& game = *call.device_data->game;
   if (!game.rgb_blend)
   {
      D3D11_BLEND_DESC blend = CD3D11_BLEND_DESC(D3D11_DEFAULT);
      blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
      if (FAILED(call.device->CreateBlendState(&blend, &game.rgb_blend)))
         return false;
   }
   if (Resource(game.scene_copy_rtv.Get()).Get() != scene_copy)
   {
      game.scene_copy_rtv.Reset();
      // A view like the scene's: dgVoodoo's are single slice arrays
      D3D11_RENDER_TARGET_VIEW_DESC desc;
      state.scene_rtv->GetDesc(&desc);
      if (scene_copy && (Describe(scene_copy).BindFlags & D3D11_BIND_RENDER_TARGET) != 0)
         call.device->CreateRenderTargetView(scene_copy, &desc, &game.scene_copy_rtv);
   }
   const bool both = game.scene_copy_rtv && DB::HasShader(call.device, "ME_CopyBack"_h);
   // The post pass has the copy bound as an input (the caller restores it)
   constexpr std::array<ID3D11ShaderResourceView*, 8> NO_INPUTS = {};
   if (both)
      call.context->PSSetShaderResources(0, UINT(NO_INPUTS.size()), NO_INPUTS.data());
   if (!Draw::D3D11::DrawFullscreen(call.context, {
                                                     .shaders = {.name = "Upscaler Copy Back", .vertex_shader = "Copy_VS"_h, .pixel_shader = both ? "ME_CopyBack"_h : "Copy_PS"_h},
                                                     .source = output,
                                                     .target = state.scene_rtv.Get(),
                                                     .second_target = both ? game.scene_copy_rtv.Get() : nullptr,
                                                     .blend = game.rgb_blend.Get(),
                                                  }))
      return false;
   if (scene_copy && !both)
      call.context->CopyResource(scene_copy, state.scene_color.Get());
   return true;
}

// DLAA, FSR Native AA, XeSS or Luma TAA on the jittered scene, its depth (from its alpha, see the fill) and the motion vectors. DLSS, FSR and
// XeSS run in Luma-Upscaler.exe (the game is 32 bit), Luma TAA in process. False if it didn't draw: SMAA then does.
bool DrawUpscaler(const Call& call, const MV::D3D11::State& state, ID3D11Resource* scene_copy, bool masks)
{
   auto& game = *call.device_data->game;
   const auto camera = GetSceneCamera(state);
   if (!camera || !state.texture || !state.device_depth || !state.scene_color || !state.scene_rtv)
      return false;
   const auto scene = Describe(state.scene_color.Get());
   const uint2 size = {scene.Width, scene.Height};
   // What the post passes read: the scene's copy (TdDirectionalHaze's hazed one), else the scene
   ID3D11Resource* source = state.scene_color.Get();
   if (const auto copy = Describe(scene_copy); scene_copy && copy.Width == scene.Width && copy.Height == scene.Height && copy.Format == scene.Format)
      source = scene_copy;
   const auto output = Texture(call.device, "me_output"_h, size, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_UNORDERED_ACCESS);
   const auto exposure = Texture(call.device, "me_exposure"_h, {1, 1}, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_UNORDERED_ACCESS);
   // Never an upscaler with its own auto exposure
   if (!output || !exposure || !DB::HasShader(call.device, "ME_Exposure"_h))
      return false;
   Dispatch(call.context, "ME_Exposure"_h, std::array{exposure->uav.Get()}, std::array{game.exposure.Get()}, {1, 1});

   DB::TagResource(call.context, DB::Scene::DEPTH, state.device_depth.Get());
   DB::TagResource(call.context, DB::Scene::MOTION_VECTORS, state.texture.Get());
   DB::TagResource(call.context, DB::Sr::COLOR, source);
   DB::TagResource(call.context, DB::Sr::OUTPUT, output->resource.Get());
   DB::TagResource(call.context, DB::Sr::EXPOSURE, exposure->resource.Get());
   if (masks)
   {
      DB::TagResource(call.context, DB::Sr::REACTIVE, state.reactive.Get());
      DB::TagResource(call.context, DB::Sr::TRANSPARENCY, state.transparency.Get());
   }
   game.camera = *camera;
   game.camera.jitter_pixels = state.jitter;
   game.camera.mvs_scale = {float(size.x), float(size.y)}; // The motion vectors are UV deltas, previous minus current
   call.device_data->SetCamera(game.camera);
   // While the helper process starts there is no upscaler yet: SMAA stays on
   if (!SR::Draw(call.context, {.output_size = size, .render_size = size, .reset = game.reset_sr || output->created}))
      return false;
   return CopyBack(call, state, output->srv.Get(), scene_copy);
}

// Ends the scene at its first post pass: the fill (the last camera motion, the depth, the reactive masks), then the upscaler, both before
// that pass reads the scene
void EndScene(const Call& call, MV::D3D11::State& state)
{
   auto& game = *call.device_data->game;
   state.scene_open = false;
   state.scene_done = true;
   // The scene's last copy, if the pass reads it. A texture matched by description could be another target's copy.
   ComPtr<ID3D11Resource> scene_copy;
   if (game.last_scene_copy)
   {
      std::array<ComPtr<ID3D11ShaderResourceView>, 8> inputs;
      call.context->PSGetShaderResources(0, UINT(inputs.size()), inputs[0].GetAddressOf());
      if (std::ranges::any_of(inputs, [&](const auto& input) { return Resource(input.Get()) == game.last_scene_copy; }))
         scene_copy = game.last_scene_copy;
   }
   MV::D3D11::RestoreGameBindings(state);
   Draw::D3D11::StateStack graphics{.mask = Draw::FULL_GRAPHICS};
   Draw::D3D11::StateStack compute{.mask = Draw::COMPUTE};
   Draw::D3D11::Save(call.context, graphics);
   Draw::D3D11::Save(call.context, compute);
   const bool masks = ReactiveMaskUsed(*call.device_data) && state.reactive_target_srv && MV::D3D11::EnsureReactiveMasks(state, state.scene_size, /*previous*/ false);
   const bool filled = std::exchange(state.fill_pending, false) && FillMotionVectors(call.context, *call.device_data, state, masks);
   // The upscaler's depth comes from the fill
   game.sr_drawn = game.sr_active && filled && DrawUpscaler(call, state, scene_copy.Get(), masks);
   counters.sr_draws += game.sr_drawn;
   Draw::D3D11::Restore(call.context, compute);
   Draw::D3D11::Restore(call.context, graphics);
   // Luma's own passes bound shaders, so Core no longer binds this variant's requests by itself
   Shaders::Variants::D3D11::BindRequestedResources(call.context, call.variant_stages);
}

bool OnCopyResource(ID3D11DeviceContext* context, ID3D11Resource* destination, ID3D11Resource* source)
{
   // dgVoodoo copies a whole surface with it
   if (const auto* const state = MV::D3D11::GetState(context); state && state->scene_open && state->scene_color && state->scene_color.Get() == source)
   {
      ComPtr<ID3D11Device> device;
      context->GetDevice(&device);
      if (auto* const data = Devices::Find(device.Get()); data && data->game)
         data->game->last_scene_copy = destination;
   }
   return false;
}

// ---- MSAA ----

// The weighted resolve reads the samples of the fp16 MSAA scene, which the game (dgVoodoo) only ever resolves and creates without a shader
// resource bind. The bind flag only: dgVoodoo's formats stay as created.
void OnCreateTexture2D(ID3D11Device*, D3D11_TEXTURE2D_DESC1& desc, const D3D11_SUBRESOURCE_DATA*&)
{
   if (desc.SampleDesc.Count > 1 && (desc.BindFlags & D3D11_BIND_RENDER_TARGET) != 0 && (desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || desc.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS))
      desc.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
}

// The game's ResolveSubresource of the fp16 MSAA scene (three a frame, all into the texture the refraction and post passes read). Anything
// else, or a pair that can't be bound, keeps the hardware resolve.
bool OnResolveSubresource(ID3D11DeviceContext* context, ID3D11Resource* destination, UINT destination_subresource, ID3D11Resource* source, UINT source_subresource, DXGI_FORMAT format)
{
   if (format != DXGI_FORMAT_R16G16B16A16_FLOAT || destination_subresource != 0 || source_subresource != 0)
      return false;
   ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   auto* const data = Devices::Find(device.Get());
   if (!data || !data->game)
      return false;
   auto& game = *data->game;
   // MSAA is on in the game (a resolve source is always multisampled), whatever the anti-aliasing picked
   game.msaa_resolved = true;
   if (!game.msaa_resolve)
      return false;
   // Last frame's exposure (none before the first tonemap: a box resolve). Alpha is the linear view depth (sky 65504) the post passes read:
   // the nearest sample's.
   if (!Draw::D3D11::ResolveMSAA(context, {
                                             .pixel_shader = MsaaAverageDepth ? "ME_MSAAResolveAverageDepth"_h : "ME_MSAAResolve"_h,
                                             .source = source,
                                             .target = destination,
                                             .format = format,
                                             .exposure = game.exposure.Get(),
                                          }))
      return false;
   counters.msaa_resolves++;
   return true;
}

// At 4x and up (2x gives a coarser edge than the alpha test): a masked material's draw into the multisampled scene with its alpha to
// coverage version. False if it isn't one.
bool DrawWithCoverage(const Call& call, MV::D3D11::State& state)
{
   const uint32_t pixel_shader = call.hashes[size_t(ShaderStage::Pixel)];
   if (!call.draw || pixel_shader == 0)
      return false;
   // The view's dimension rejects most draws with MSAA on (the UI, post) before any resource query
   const auto target = Target(call);
   D3D11_RENDER_TARGET_VIEW_DESC view = {};
   if (target)
      target->GetDesc(&view);
   if (view.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2DMS && view.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY)
      return false;
   if (Describe(Resource(target.Get()).Get()).SampleDesc.Count < 4)
      return false;
   ID3D11PixelShader* const coverage_shader = MV::D3D11::GetPatchedPixelShader(state, pixel_shader, COVERAGE_PATCH);
   if (!coverage_shader)
      return false;
   ComPtr<ID3D11PixelShader> game_shader;
   call.context->PSGetShader(&game_shader, nullptr, nullptr);
   call.context->PSSetShader(coverage_shader, nullptr, 0);
   Draw::RunOriginal(call);
   call.context->PSSetShader(game_shader.Get(), nullptr, 0);
   counters.msaa_coverage++;
   return true;
}

// ---- Anti-aliasing after the tonemap ----

// SharpU keeps the triangular areas for patterns 3 and 12 (1.0's SMAA_SMOOTH_U_SHAPES 0). Edge detection works on the gamma code, the
// neighborhood blending filters in linear light.
constexpr Effects::SMAA::Options SMAA_OPTIONS = {.area_texture = Effects::SMAA::AreaTexture::SharpU, .gamma_encoded = true};

// SMAA's predication from the linear depth in the alpha of the scene the tonemap read, which maps 1:1 only at the same size. Null, for a
// plain ULTRA, when an input is missing. The caller saves the state.
ComPtr<ID3D11ShaderResourceView> DrawPredication(const Call& call, ID3D11ShaderResourceView* scene, uint2 size)
{
   if (!SmaaPredication || !scene || Size(scene) != size || !DB::HasShader(call.device, "ME_DepthExtract"_h))
      return {};
   const auto edges = Texture(call.device, "me_predication"_h, size, DXGI_FORMAT_R16_FLOAT, D3D11_BIND_UNORDERED_ACCESS);
   if (!edges)
      return {};
   Dispatch(call.context, "ME_DepthExtract"_h, std::array{edges->uav.Get()}, std::array{scene}, Groups(size), {.custom_data_3 = SmaaPredicationTolerance});
   return edges->srv;
}

// SMAA (or T2x) and RCAS on the tonemap's output (gamma encoded, before TdMotionBlur and the HUD, so the UI is never antialiased), only RCAS
// once an upscaler drew: a snapshot of the target, then the last pass writes the target.
void AntiAlias(const Call& call, ID3D11RenderTargetView* target, ID3D11ShaderResourceView* scene)
{
   auto& game = *call.device_data->game;
   const auto target_texture = Resource(target);
   const uint2 size = Size(target);
   D3D11_RENDER_TARGET_VIEW_DESC view;
   target->GetDesc(&view);
   const auto snapshot = Texture(call.device, "me_snapshot"_h, size, view.Format, 0);
   if (!snapshot)
      return;
   call.context->CopyResource(snapshot->resource.Get(), target_texture.Get());
   if (game.sr_drawn)
   {
      Effects::RCAS::D3D11::Draw(call.context, snapshot->srv.Get(), target, game.rcas_sharpness);
      return;
   }
   // The target can stay bound: SMAA and RCAS bind it themselves, and sample only the snapshot
   const auto predication = DrawPredication(call, scene, size);
   const auto smaa_output = game.rcas_sharpness > 0.f ? Texture(call.device, "me_smaa"_h, size, view.Format, D3D11_BIND_RENDER_TARGET) : std::nullopt;
   ID3D11RenderTargetView* const output = smaa_output ? smaa_output->rtv.Get() : target;
   // T2x needs this frame's motion vectors, at the target's size. Without them this frame is 1x and the next one doesn't jitter.
   const auto* const state = MV::D3D11::GetState(call.context);
   if (game.t2x && game.filled && state && state->srv && Size(state->srv.Get()) == size)
   {
      game.t2x_resolved = Effects::SMAA::D3D11::DrawT2x(call.context, snapshot->srv.Get(), output,
         {.velocity = state->srv.Get(), .subsample = float(game.t2x_phase + 1), .history_valid = game.t2x_history}, SMAA_OPTIONS, nullptr, predication.Get());
   }
   const bool drawn = game.t2x_resolved || Effects::SMAA::D3D11::Draw(call.context, snapshot->srv.Get(), output, SMAA_OPTIONS, nullptr, predication.Get());
   counters.smaa += drawn;
   counters.smaa_predicated += drawn && predication;
   counters.smaa_t2x += game.t2x_resolved;
   if (drawn && smaa_output)
      Effects::RCAS::D3D11::Draw(call.context, smaa_output->srv.Get(), target, game.rcas_sharpness);
}

DrawResult Tonemap(const Call& call)
{
   auto& game = *call.device_data->game;
   call.device_data->MarkPass(PassMarker::MainPostProcessing);
   game.exposure = Input(call, 3);
   if (game.sr_drawn ? game.rcas_sharpness <= 0.f : !game.smaa)
      return DrawResult::None;
   const auto target = Target(call);
   const auto scene = Input(call, 0); // Linear depth in the alpha
   if (!target)
      return DrawResult::None;
   Shaders::Variants::D3D11::BindRequestedResources(call.context, call.variant_stages);
   Draw::RunOriginal(call);
   Draw::D3D11::StateStack graphics{.mask = Draw::FULL_GRAPHICS};
   Draw::D3D11::StateStack compute{.mask = Draw::COMPUTE};
   Draw::D3D11::Save(call.context, graphics);
   Draw::D3D11::Save(call.context, compute);
   AntiAlias(call, target.Get(), scene.Get());
   Draw::D3D11::Restore(call.context, compute);
   Draw::D3D11::Restore(call.context, graphics);
   return DrawResult::Replaced;
}

#if DEVELOPMENT
// Each pixel shader drawn after TdToneMapping (UI and LDR overlays) logged once, to find the ones the clamp lists miss. Not after
// GammaCorrection: the menu's 1280x720 scene ends in it before the main scene.
void LogPostTonemapShader(uint32_t hash)
{
   static std::unordered_set<uint32_t> seen;
   if (hash != 0 && seen.insert(hash).second)
      Log::Info("Mirror's Edge: post-tonemap PS 0x{:08X} ({})", hash, std::ranges::contains(UI_SATURATE, hash) ? "saturated" : (std::ranges::contains(SCENE_BLEND_INPUT, hash) ? "blend input" : "UNCLAMPED"));
}
#endif

// ---- Events ----

// Every draw of the frame, in the order the 1.0 mod handled them: one callback rather than on_shader_draw's, which would take the pass
// hashes away from the scene's, the coverage's and Hide Gameplay UI's
DrawResult OnDraw(const Call& call)
{
   auto* const state = MV::D3D11::GetState(call.context); // Null for a deferred context
   if (!state)
      return DrawResult::None;
   auto& game = *call.device_data->game;
   const uint32_t pixel_shader = call.hashes[size_t(ShaderStage::Pixel)];
   if (std::ranges::contains(MOTION_BLUR, pixel_shader))
      game.canvas = Resource(Target(call).Get());
   // The HUD, menus and overlays: the later draws into any view of the canvas
   else if (game.hide_ui && game.canvas && call.draw && Resource(Target(call).Get()) == game.canvas)
      return DrawResult::Skip;

   if (game.msaa_resolve && MsaaCoverage && game.msaa_active && DrawWithCoverage(call, *state))
      return DrawResult::Replaced;

   if (state->active)
   {
      const bool mesh_draw = call.draw && call.hashes[size_t(ShaderStage::Vertex)] != 0;
      // It writes the hazed scene into another texture (from the scene's copy), which the post passes read instead
      if (state->scene_open && std::ranges::contains(DIRECTIONAL_HAZE, pixel_shader))
         game.last_scene_copy = Resource(Target(call).Get());
      if (!state->scene_done && std::ranges::contains(SCENE_POST, pixel_shader))
      {
         if (state->scene_open)
            EndScene(call, *state);
      }
      // Until the scene opens only the depth view matters (the shadow maps and the menu's 1280x720 pass come first)
      else if (!state->scene_done && !state->scene_open && mesh_draw)
      {
         ComPtr<ID3D11DepthStencilView> dsv;
         call.context->OMGetRenderTargets(0, nullptr, &dsv);
         if (dsv && dsv.Get() != game.refused_dsv)
            OpenScene(call, *state, dsv.Get());
      }
      if (state->scene_open && mesh_draw)
         return MV::D3D11::DrawScene(*state, call);
   }
   MV::D3D11::RestoreGameShaders(*state);

   if (std::ranges::contains(TONEMAP, pixel_shader))
      return Tonemap(call);
   if (std::ranges::contains(GAMMA_CORRECTION, pixel_shader))
      call.device_data->MarkPass(PassMarker::MainPostProcessing);
#if DEVELOPMENT
   else if (call.device_data->HasPass(uint64_t(TONEMAP[0])) || (game.canvas && call.draw))
      LogPostTonemapShader(pixel_shader);
#endif
   return DrawResult::None;
}

void OnInitSwapchain(DeviceData& data, IDXGISwapChain*, bool)
{
   auto& game = *data.game;
   game.canvas.Reset();
   game.exposure.Reset();
   game.last_scene_copy.Reset();
   game.scene_copy_rtv.Reset();
   game.scene_srv.Reset();
   game.t2x_resolved = false;
   game.t2x_history = false;
   game.reset_sr = true;
   if (auto* const state = MV::D3D11::GetState(std::get<ID3D11Device*>(data.device)))
      MV::D3D11::ReleaseSceneResources(*state);
}

void OnPresent(DeviceData& data, IDXGISwapChain*)
{
   auto& game = *data.game;
   auto* const device = std::get<ID3D11Device*>(data.device);
   const bool enabled = Settings::IsEnabled();
   // Holding them would keep the game's targets alive across a resize
   game.canvas.Reset();
   game.last_scene_copy.Reset();
   game.refused_dsv = nullptr;

   const bool msaa_was_active = game.msaa_active;
   game.msaa_active = std::exchange(game.msaa_resolved, false);
   if (game.msaa_active && !msaa_was_active)
      Log::Warning("Mirror's Edge: the game's MSAA is on: DLAA, FSR, XeSS, Luma TAA and SMAA T2x stay off until Anti-Aliasing is off in the game's display settings");
   game.msaa_resolve = enabled && Settings::Get<bool>("MSAAResolveEnable");
   game.smaa = enabled && Settings::Get<bool>("SMAAEnable");
   game.rcas_sharpness = enabled ? Settings::Get<float>("RCASSharpness") : 0.f;
   game.hide_ui = enabled && Settings::Get<bool>("HideGameplayUI");

   // The history restarts after any frame the upscaler didn't draw (menus, loading, just picked, its helper starting)
   game.jitter = std::exchange(game.sr_drawn, false);
   game.reset_sr = !game.jitter;
   game.sr_active = enabled && SR::IsActive() && !game.msaa_active;
   // SMAA T2x runs on the upscalers' motion vectors and gives way to an upscaler
   game.t2x = game.smaa && !game.sr_active && !game.msaa_active && Settings::Get<bool>("SMAAT2x");
   game.t2x_history = std::exchange(game.t2x_resolved, false) && game.t2x;
   game.t2x_phase = -1;
   game.filled = false;
   // The upscaler's mip bias only on frames it antialiases
   Resources::Samplers::SetLodBias(data.device, game.sr_active && game.jitter ? std::nullopt : std::optional(0.f));
   const bool motion_vectors = game.sr_active || game.t2x || (MotionVectorsWithoutUpscaler && !game.msaa_active);
   if (!motion_vectors)
   {
      game.scene_srv.Reset();
      game.scene_copy_rtv.Reset();
   }
   if (auto* const state = MV::D3D11::GetState(device))
      MV::D3D11::EndFrame(*state, motion_vectors);

   msaa_active_shown = game.msaa_active;
   sr_active_shown = game.sr_active;
   last_counters = std::exchange(counters, {});
   ++game.frame;
}

std::optional<std::vector<uint8_t>> ClampUI(ShaderStage stage, uint32_t hash, std::span<const uint8_t> code, std::span<const uint8_t>)
{
   using Shaders::Patching::OutputClamp;
   if (stage != ShaderStage::Pixel)
      return std::nullopt;
   if (std::ranges::contains(UI_SATURATE, hash))
      return Shaders::Patching::ClampOutput0(code);
   if (std::ranges::contains(SCENE_BLEND_INPUT, hash))
      return Shaders::Patching::ClampOutput0(code, OutputClamp::BlendInput);
   return std::nullopt;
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
      .key = "MSAAResolveEnable",
      .label = "Luma MSAA Enable",
      .tooltip = "Replaces the game's MSAA with an HDR-aware one (smoother edges on bright lights, sky, foliage and fences; requires Anti-Aliasing enabled in the game's display settings; not used with DLSS/FSR/XeSS or Luma TAA).",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = true,
      .live = true,
   },
   {
      .key = "SMAAEnable",
      .label = "SMAA Enable",
      .tooltip = "Adds SMAA anti-aliasing on top of the game's own (most noticeable with Anti-Aliasing off in the game's display settings; not used with DLSS/FSR/XeSS or Luma TAA).",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = true,
      .live = true,
   },
   {
      .key = "SMAAT2x",
      .label = "SMAA T2x",
      .tooltip = "Smoother edges and less shimmering, by blending each frame with the previous one.\nCan look slightly softer in motion. Not used with DLSS/FSR/XeSS, Luma TAA or the game's MSAA (Anti-Aliasing in the game's display settings).",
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
   },
   {
      .key = "MSAACoverage",
      .label = "MSAA Alpha to Coverage",
      .tooltip = "The masked materials' part of Luma MSAA. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&MsaaCoverage},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "MSAAAverageDepth",
      .label = "MSAA Average Depth",
      .tooltip = "The game's averaged depth in the resolved alpha, for halo A/B. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = false,
      .source = Binding{&MsaaAverageDepth},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "MVEnable",
      .label = "MV Enable",
      .tooltip = "Draws the scene with the motion vector shaders without an upscaler. The image must not change. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = false,
      .source = Binding{&MotionVectorsWithoutUpscaler},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "MVForceJitter",
      .label = "MV Force Jitter",
      .tooltip = "The projection jitter without an upscaler. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = false,
      .source = Binding{&ForceJitter},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "ReactiveMask",
      .label = "Reactive Mask",
      .tooltip = "FSR's and Luma TAA's reactive and transparency & composition masks from the alpha blended draws. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&ReactiveMask},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "ReactiveScale",
      .label = "Reactive Scale",
      .tooltip = "The blended draws' reactivity, scaled. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = 1.f,
      .range = Range{0.f, 4.f},
      .format = "%.2f",
      .source = Binding{&ReactiveScale},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "ReactiveThreshold",
      .label = "Reactive Threshold",
      .tooltip = "Scaled reactivity under it is 0, over it 0.9. 0: the scaled reactivity itself. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = 0.5f,
      .range = Range{0.f, 1.f},
      .format = "%.2f",
      .source = Binding{&ReactiveThreshold},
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
      .key = "HighlightsDesaturation",
      .label = "Highlights Desaturation",
      .tooltip = "How far the brightest sources fade to neutral white, HDR only (0 = keep color at any brightness).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 0.f,
      .range = Range{0.f, 1.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.HighlightsDesaturation},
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
      .key = "BloomIntensity",
      .label = "Bloom Intensity",
      .tooltip = "Bloom strength (1 = vanilla, 0 = none).",
      .category = "Bloom",
      .game_table = "Bloom",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.BloomIntensity},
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
      .save_value = KeepDefault, // A stuck "on" would look like a broken HUD
   },
};

using Reason = std::optional<std::string>;

Reason MsaaResolveDisabled()
{
   return msaa_active_shown ? Reason() : "Enable Anti-Aliasing in the game's display settings.";
}

Reason SmaaDisabled()
{
   return sr_active_shown ? "Super Resolution replaces SMAA." : Reason();
}

Reason T2xDisabled()
{
   if (sr_active_shown)
      return "Super Resolution replaces SMAA T2x.";
   if (msaa_active_shown)
      return "Needs Anti-Aliasing off in the game's display settings.";
   return Settings::Get<bool>("SMAAEnable") ? Reason() : "Enable SMAA first.";
}

Reason SharpnessDisabled()
{
   return Settings::Get<bool>("SMAAEnable") || sr_active_shown ? Reason() : "Needs SMAA or Super Resolution.";
}

Reason VideoBoostDisabled()
{
   return Settings::Get<bool>("VideoAutoHDREnable") ? Reason() : "Enable Video AutoHDR first.";
}

const Settings::Compatibility::Rule RULES[] = {
   {.id = "me_msaa", .setting = "MSAAResolveEnable", .check = MsaaResolveDisabled},
   {.id = "me_smaa", .setting = "SMAAEnable", .check = SmaaDisabled},
   {.id = "me_t2x", .setting = "SMAAT2x", .check = T2xDisabled},
   {.id = "me_rcas", .setting = "RCASSharpness", .check = SharpnessDisabled},
   {.id = "me_video", .setting = "VideoAutoHDRBoost", .check = VideoBoostDisabled},
};

void DrawSettings(DeviceData& data)
{
   if (data.game->msaa_active)
      UI::Widgets::Banner(UI::Widgets::Tone::Warning, "MSAA is on: DLAA, FSR, XeSS, Luma TAA and SMAA T2x need Anti-Aliasing off in the game's display settings.");
}

#if DEVELOPMENT
void DrawDevelopment(DeviceData& data)
{
   const auto& game = *data.game;
   UI::Widgets::Property("Last frame", std::format("SR {}, T2x history {}, MSAA {}", game.jitter, game.t2x_history, game.msaa_active));
   UI::Widgets::Property("Camera", std::format("FOV {:.3f}, near {:.4f} m, far {:.1f} m", game.camera.vert_fov, game.camera.near_plane, game.camera.far_plane));
   if (const auto* const state = MV::D3D11::GetState(std::get<ID3D11Device*>(data.device)))
   {
      const auto& stats = state->last_stats;
      UI::Widgets::Property("Motion vectors", std::format("draws {}, matched {}, jitter only {}, camera only {}, reactive {}", stats.motion_vector_draws, stats.matched, stats.jitter_draws, stats.camera_only, stats.reactive_draws));
   }
}
#endif

constexpr std::string_view DESCRIPTION =
   "Luma for \"Mirror's Edge\" is developed by DristoforColumb and is open source and free.\n"
   "It adds HDR, DLAA, FSR 3/4 or XeSS native anti-aliasing or Luma TAA, SMAA (with T2x) and an HDR-aware MSAA with alpha to coverage, plus 16x anisotropic filtering.\n"
   "It runs through dgVoodoo2 (DirectX 9 -> 11).\n"
   "DLSS, FSR and XeSS require Luma-Upscaler.exe next to the game's exe (Luma TAA doesn't).\n"
   "Do NOT run another HDR mod (e.g. RenoDX) alongside it.\n"
   "Thanks to the Luma team and contributors.\n"
   "If you enjoy it, consider donating.";
constexpr std::string_view CREDITS[] = {"DristoforColumb", "RenoDX (HDR tonemap method)", "MacLeod-Boynton hue emulation (RenoDX)", "SMAA (Iryoku)", "AMD FidelityFX (RCAS + FSR)", "NVIDIA NGX (DLSS)", "Intel XeSS", "dgVoodoo2 by Dege (DirectX 9 -> 11 wrapper, required)"};
constexpr Game::Link LINKS[] = {{"Buy DristoforColumb a Coffee on ko-fi", "https://ko-fi.com/dristoforcolumb"}, {"Join our \"HDR Den\" Discord", "https://discord.gg/J9fM3EVuEZ"}, {"Contribute on Github", "https://github.com/Filoppi/Luma-Framework"}};
} // namespace

void Luma::Game::Init()
{
   SetInfo({.version = "2.0.0", .description = DESCRIPTION, .credits = CREDITS, .links = LINKS});
   Settings::Register(SETTINGS);
   Settings::Compatibility::Register(RULES);
   // Paper white is the user's, not the OS reference level
   Settings::SetDefault(Display::Keys::LINK_OS_WHITE_LEVEL, false);

   using Define = std::pair<std::string_view, std::string_view>;
   constexpr std::string_view RESOLVE_FILE = "Core/Luma_MSAAResolve_PS.hlsl";
   constexpr Define RESOLVE[] = {{"MSAA_RESOLVE_EXPOSURE", "1"}, {"MSAA_RESOLVE_EXPOSURE_SCALE", "64.0"}, {"MSAA_RESOLVE_ALPHA_MIN", "1"}};
   Shaders::Files::AddCustom({.name = "ME_MSAAResolve", .file = RESOLVE_FILE, .target = "ps_5_0", .defines = RESOLVE});
#if DEVELOPMENT
   Shaders::Files::AddCustom({.name = "ME_MSAAResolveAverageDepth", .file = RESOLVE_FILE, .target = "ps_5_0", .defines = std::span(RESOLVE).first(2)});
#endif
   Effects::SMAA::SetFeatures({.morphological_edges = true, .edgeness_predication = true, .t2x = true, .t2x_uv_velocity = true});

   SetOptions({
      // dgVoodoo's translated shaders use b3 (its state) and b4 (the D3D9 constants)
      .cbuffers = {.settings_slot = 13, .data_slot = 12},
      .smaa = true,
      // AF16x, as in the other UE3 dgVoodoo mods. The trilinear samplers too, for the upscalers' mip bias.
      .samplers = {.upgrade = true, .force_upgrade_linear = true},
      .chains = {.mode = Resources::Chains::Mode::Direct},
      .patching = {.patch_sync = ClampUI},
      .swapchain = {.mode = Display::Swapchain::Mode::Mirror, .hdr_output = Display::Swapchain::OutputMode::ScRgb, .borderless = true, .upgrade_buffer = true},
      // The canvas stays in gamma space: the HUD blends onto it right after TdMotionBlur. The tonemap pre-scales by game / UI paper white
      // (UI draw type 2).
      .composition = {.post_process_space = 0, .early_display_encoding = false, .vanilla_encoding = 1, .gamma_correction = 1, .gamut_mapping = 1, .ui_draw_type = 2},
      .sr = {.enable = true, .hdr = true, .inverted_depth = false, .mvs_jittered = false, .auto_exposure = false},
      .device_data = GameDeviceDataType::Of<GameDeviceData>(),
      .supported_apis = {Api::D3D11},
   });
   // The scene is already fp16 (alpha = linear depth) and TdToneMapping writes fp16 too; TdMotionBlur and the HUD then draw into the
   // r8g8b8a8_typeless canvas that is copied to the swapchain, the only HDR clip. A mirror: changing a dgVoodoo resource's creation format
   // breaks its bookkeeping (black screen). The A16B16G16R16 UNORM exposure and bloom buffers stay UNORM: their passes rely on its [0, 1]
   // clamp. No1Px: the wrapper binds 1x1 placeholders in unused sampler slots, which pass the aspect filter.
   using Resources::Upgrade::SizeFilters;
   Resources::Upgrade::SetRules({
      .method = Resources::Upgrade::Method::Mirror,
      .formats = {DXGI_FORMAT_R8G8B8A8_TYPELESS},
      .size_filters = SizeFilters::SwapchainResolution | SizeFilters::SwapchainAspectRatio | SizeFilters::No1Px,
   });
   for (const auto name : {"me_output", "me_exposure", "me_snapshot", "me_smaa", "me_predication"})
      Resources::Database::RegisterRuntimeTexture(name);

   Events events = {.on_init_swapchain = OnInitSwapchain, .on_present = OnPresent, .on_draw_settings = DrawSettings};
#if DEVELOPMENT
   events.on_draw_development = DrawDevelopment;
#endif
   D3D11::Events d3d11_events = {
      .on_create_texture_2d = OnCreateTexture2D,
      .on_copy_resource = OnCopyResource,
      .on_resolve_subresource = OnResolveSubresource,
      .on_draw_or_dispatch = OnDraw,
   };
   Effects::MotionVectors::D3D11::AddEvents(events, d3d11_events, MOTION_VECTORS);
   SetEvents(events);
   SetEvents(d3d11_events);

   Trace::RegisterCounter("msaa_resolves", &last_counters.msaa_resolves);
   Trace::RegisterCounter("msaa_coverage", &last_counters.msaa_coverage);
   Trace::RegisterCounter("smaa", &last_counters.smaa);
   Trace::RegisterCounter("smaa_predicated", &last_counters.smaa_predicated);
   Trace::RegisterCounter("smaa.t2x_resolved", &last_counters.smaa_t2x);
   Trace::RegisterCounter("sr_draws", &last_counters.sr_draws);
#if DEVELOPMENT
   static constexpr struct
   {
      std::string_view name;
      std::array<uint32_t, 2> hashes;
   } NAMES[] = {
      {"Td Directional Haze", {0x19BCE666, 0x9C77EAD7}},
      {"DOF And Bloom Gather", {0x2BE8B514, 0x587465D1}},
      {"DOF And Bloom Gather (Max Samples)", {0xB977A1C4, 0x69A1F64A}},
      {"DOF And Bloom Blend", {0x780BCE69, 0x8B012337}},
      {"Td Tone Map Exposure", {0x25752EDB, 0x9F2AF349}},
      {"Td Tone Mapping", {0x1A760388, 0x602DA054}},
      {"Gamma Correction", {0x0160196C, 0x87D136D3}},
      {"Uber Post Process Blend", {0xFC10C0BD, 0x39B803FA}},
      {"Motion Blur", {0x8F95BB29, 0x37EF3D5C}},
      {"Motion Blur (Dynamic Velocities Only)", {0xFF77A7B0, 0xE9224963}},
      {"Td Motion Blur", {0x4177BC6E, 0xA99AD9DD}},
      {"Td Contrast Setting", {0xC1095A48, 0x8FC13045}},
      {"Td Interpolate", {0x50D42156, 0xA9884E2F}},
      {"Td Clear", {0xBA7480CD, 0x75EB6E89}},
      {"Distortion Apply Screen", {0xF66C72BC, 0xB414DB90}},
      {"Td UI Compositing", {0xA5AC2B70, 0xFB0A84E8}},
      {"Td UI Blur Effect", {0x92F6FB51, 0x49DB6B1C}},
      {"Td UI Blur Gather", {0xE93BE915, 0xA288BD8B}},
      {"Td UI Blur Gather (Max Samples)", {0xC58A89A8, 0xC086B17E}},
      {"Td UI Approximate Alpha", {0xF8554FA4, 0x643DB945}},
      {"Simple Element", {0x088F76F5, 0x889B0C84}},
      {"Simple Element Gamma", {0xD81C8836, 0x3DFF6336}},
      {"Simple Element Masked Gamma", {0xC39EFBF2, 0x5325C38B}},
      {"Bink YCrCb To RGB", {0xE41621CF, 0x7EBF990A}},
      {"Bink YCrCb To RGB (Alpha)", {0xB19ED21F, 0xC430F4E0}},
      {"Ambient Occlusion (High Quality)", {0x39D9728E, 0xAB839F6F}},
      {"Ambient Occlusion (Low Quality)", {0x63885863, 0xC8D0904C}},
      {"AO Apply", {0xF53BEC3C, 0x2BD8E1EC}},
      {"AO History Update", {0x24BBD0BD, 0xB8DAA094}},
      {"Downsample Depth", {0x9A32CD46, 0x3A3184FB}},
   };

   for (const auto& [name, hashes] : NAMES)
      Shaders::Database::SetDebugName(name, hashes);
#endif
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
