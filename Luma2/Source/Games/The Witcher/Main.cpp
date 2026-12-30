#include "D3D9StateFilter.hpp"
#include "GammaRamp.hpp"
#include "Luma.hpp"
#include "OutputClamp.hpp"
#include "VertexShaderRegisters.hpp"

#include "DeviceData/ViewProjectionCamera.hpp"
#include "Display/D3D11/D3D12SwapchainProxy.hpp"
#include "Display/DXGI/DXGISwapchain.hpp"
#include "Draw/Draw.hpp"
#include "Effects/Bloom/D3D11/D3D11Bloom.hpp"
#include "Effects/FrameGeneration/FrameGeneration.hpp"
#include "Effects/MotionVectors/D3D11/D3D11MotionVectors.hpp"
#include "Effects/MotionVectors/MotionVectorCoverage.hpp"
#include "Effects/RCAS/D3D11/D3D11Rcas.hpp"
#include "Effects/SMAA/D3D11/D3D11Smaa.hpp"
#include "Effects/SuperResolution/D3D11/D3D11SuperResolution.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D11/D3D11Mirrors.hpp"
#include "Resources/D3D11/D3D11ResourceAllocator.hpp"
#include "Shaders/D3D11/D3D11Variants.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "System/WindowPolicy.hpp"
#include "Trace/Trace.hpp"
#include "UI/UI.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"
#include "Utils/Hash.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <span>
#include <utility>
#include <vector>
#include <wrl/client.h>

using namespace Luma;
using Microsoft::WRL::ComPtr;

// The frame's scene, from its first mesh draw into output sized depth to its first post pass
struct Scene
{
   bool open = false;
   bool done = false;
   ComPtr<ID3D11Resource> depth;
   ComPtr<ID3D11RenderTargetView> target; // The canvas
   // The canvas copies the first post pass reads (dgVoodoo's StretchRect blits into the effect's own textures, before it; Depth Of Field
   // reads two): the upscaler's (or SMAA's) output goes there too
   std::vector<ComPtr<ID3D11Resource>> copies;
};

struct Luma::Game::GameDeviceData
{
   uint32_t frame = 1;
   // Decided at present for the whole next frame
   bool sr_active = false; // Not with the game's MSAA: the motion vector draws refuse a multisampled scene
   bool smaa = false;
   bool t2x = false;
   float rcas_sharpness = 0.f;
   bool msaa_resolve = false;
   bool luma_bloom = false;
   bool hide_ui = false;
   bool fg_active = false; // Frame generation wants the scene's depth and motion vectors. Not with the game's MSAA, as `sr_active`.
   bool jitter = false; // The upscaler drew the last frame: a frame it skips would reach the screen jittered
   bool reset_sr = true;
   bool track_scene = false; // Something runs at the scene's end

   Scene scene;
   bool msaa = false; // The last output sized depth drawn with is multisampled (kept through frames without one)
   bool sr_drawn = false;
   int t2x_phase = -1; // Chosen when the scene opens, -1 without jitter
   bool t2x_resolved = false;
   bool t2x_history = false; // The previous frame resolved

   // A game draw with the output sized depth bound: the world, if the GUI's depth clear comes after it (the main menu's GUI draws with that
   // depth too, after the clear)
   bool world_drawn = false;
   // CGuiMan::Render's depth clear came after the world: the display map runs at the next draw into the canvas
   bool display_map_pending = false;
   // The display map ran: what draws after it is GUI, and the frame's end only keeps it in range
   bool display_mapped = false;
   bool fg_inputs = false; // This frame has the generator's depth, motion vectors and camera
   bool ui_started = false; // The GUI's first draw came
   bool glow_drawn = false; // ColorGlow ran, which the main menu doesn't have
   ComPtr<ID3D11Resource> gui_canvas; // What the display map ran on: the GUI's target
   bool blit_drawn = false; // dgVoodoo presented with its blit, whose replacement finished the frame

   ComPtr<ID3D11ShaderResourceView> bloom; // Luma Bloom's output, drawn at the brightpass and bound at the glow composite
   // The view of the scene depth: of the resource itself if it's shader readable, else of a copy of it taken before each use
   ComPtr<ID3D11Texture2D> depth_copy;
   ComPtr<ID3D11ShaderResourceView> depth_srv;
   ComPtr<ID3D11Resource> depth_srv_source; // The scene depth `depth_srv` was made for
   ComPtr<ID3D11Buffer> fill_constants;
   // The scene keeps its alpha: additive blends leave values above 1 there, which the post passes read
   ComPtr<ID3D11BlendState> rgb_blend;
   // The depth view OpenScene refused (not output sized), reset at present
   ID3D11DepthStencilView* refused_dsv = nullptr;
   // Presents since each group of `IDLE_TEXTURES` was used
   std::array<uint32_t, 3> idle_frames = {};
   std::optional<Camera> camera; // The upscaler's last one, for frames without one (FSR errors on a 0 FOV)
};

namespace {
using Game::DrawResult;
using Game::GameDeviceData;
using Game::D3D11::Call;
using Math::uint2;
namespace DB = Resources::Database;
namespace SR = Effects::SR;
namespace MV = Effects::MotionVectors;
namespace FG = Effects::FG;

// The Witcher Enhanced Edition is x86 Aurora on D3D9: it runs through dgVoodoo (D3D9 -> D3D11), so every hash is a dgVoodoo 2.87.x (ps_5_0)
// and 2.81.3 (ps_4_0, for Linux) translation, in pairs, precomputed offline for every .bfx blob. The game has no tonemap, motion vectors
// or jitter of its own.
struct Pass
{
   std::string_view name;
   std::array<uint32_t, 2> hashes;
};

// The scene's first full screen post passes (Lua "fullscreenfx.luc" effects; no material draws with them): the upscaler runs right before
// the first one. Hashes shared with materials (pass_fx 0x0BCB25C1, colorfill/zdepth 0xA1D2337D) and the mid-scene ones (shadow_blur_fx,
// shadows_fx) aren't here. A frame without post passes ends at the scene depth's clear before the UI (see OnClearDepthStencilView). One
// still open at the present is only GUI (see DropScene).
constexpr Pass SCENE_POST[] = {
   {"Brightpass (ColorGlow)", {0x61CDDC46, 0xE8A076ED}},
   {"Glow (ColorGlow)", {0x54F4B86D, 0xCFC5BB0A}},
   {"White Balance", {0xD1FDE9E9, 0x6974CDB7}},
   {"Depth Of Field", {0xCA9E344E, 0x0A85AF36}},
   {"Gauss Blur", {0x4849C51A, 0xA5AEBDA4}}, // The depth of field blurs read the scene before "Depth Of Field" (ColorGlow runs it after the brightpass)
   {"Critical", {0x50FD3FE1, 0x8410A6B3}},
   {"Critical Wounds", {0x6E9147B5, 0xC68DE01D}},
   {"Combine", {0xC01126F7, 0xB4FD4526}},
   {"Color Saturation", {0x5FF3FE91, 0xDF1905DE}},
   {"Sharpen", {0x5F248BF2, 0x4C66CBA7}},
   {"Desaturate", {0xFD2B943E, 0x9ECB68B8}},
   {"Bright Combine", {0x91918250, 0x5CA8D71D}},
   {"Brightness Combine", {0x6A9F9020, 0xA35EF554}},
   {"Brightness", {0xE1CDC3DD, 0x1C60B29F}},
   {"Contrast", {0x631B0782, 0x3D468B17}},
   {"Dark Vision", {0x1A254A59, 0x4FFE63B7}},
   {"Drunk", {0x3FC6FC68, 0xF5DDCB54}},
   {"Night Vision", {0x4A7EB438, 0xA76743CB}},
   {"Night Vision (Simple)", {0xAC41E55F, 0x799E380A}},
   {"Radial Blur", {0x98CC7D53, 0xE2B07905}},
   {"Toxic", {0xE9F54A6E, 0x70C03501}},
   {"Underwater", {0x06D874F0, 0xD7BFB176}},
   {"Grayscale", {0xD0F29A4D, 0xC3E9671F}},
   {"Inverse", {0x6053C355, 0x64BFD62F}},
   {"Blind", {0x8E401E4C, 0x9F2D45E6}},
   {"Glow Color Filter", {0x8B80BE48, 0x0D816226}},
   {"Wobble", {0x43CE8048, 0x9EFFE20C}},
};
// dgVoodoo's present blit (one hash on both builds)
constexpr uint32_t PRESENT_BLIT = 0x880A17D3;
// ColorGlow, the game's bloom chain. The brightpass reads the fp16 scene copy "full" at t0 and its cb4 c2.w is the area's threshold, which
// "Luma_Witcher_BloomPrefilter.hlsl" reads while the pyramid is drawn there; the glow composite adds it.
constexpr std::array<uint32_t, 2> GLOW_BRIGHTPASS = SCENE_POST[0].hashes;
constexpr std::array<uint32_t, 2> GLOW_COMPOSITE = SCENE_POST[1].hashes;
constexpr uint32_t VIDEO[] = {0x72C37F0F, 0x6955CA90}; // Bink: not GUI
constexpr uint32_t UI_MODEL = 0xEECADC4F; // A lit material (the HUD's medallion), replaced by "UIModel_0xEECADC4F.ps_5_0.hlsl"

// Luma Bloom's output for the glow composite replacement, clear of its t0/t1
constexpr UINT LUMA_BLOOM_SLOT = 6;
// Fitted offline to the vanilla blur's impulse response: the 3rd level alone, an anti-aliased downsample to 1/8 res and a Gaussian there
// (sigma ~14.5 px vs vanilla's ~13.9). The game's blur offsets are 4 / screen res, a fixed radius in pixels at any resolution, so the
// pyramid follows the scene size to keep it.
constexpr float BLOOM_SIGMAS[] = {1.5f, 1.f, 3.5f};

#if DEVELOPMENT
// 0 or 1: settings bind no bool
int32_t MotionVectorsWithoutUpscaler = 0;
int32_t ForceJitter = 0;
int32_t ReactiveMask = 1;
float ReactiveScale = 1.f; // The additive draws' reactivity, scaled (AMD's default 1)
float ReactiveThreshold = 0.5f; // The alpha blended draws': under it 0, over it 0.9 (AMD's 0.2)
int32_t SmaaPredication = 1;
float SmaaPredicationTolerance = 0.02f; // A fraction of view depth
int32_t SmaaPredicationView = 0; // The predication mask instead of the antialiased scene
int32_t MsaaCoverage = 1;
#else
constexpr bool MotionVectorsWithoutUpscaler = false;
constexpr bool ForceJitter = false;
constexpr int32_t ReactiveMask = 1;
constexpr float ReactiveScale = 1.f;
constexpr float ReactiveThreshold = 0.5f;
constexpr bool SmaaPredication = true;
constexpr float SmaaPredicationTolerance = 0.02f;
constexpr bool SmaaPredicationView = false;
constexpr bool MsaaCoverage = true;
#endif

// The last frame's, for the settings (the presenting thread's) and the development tools
bool msaa_shown = false;
bool sr_active_shown = false;
#if DEVELOPMENT
float near_plane_shown = 0.f; // The camera's, in meters
float far_plane_shown = 0.f;
#endif

struct Counters
{
   uint32_t msaa_resolves = 0;
   uint32_t msaa_coverage = 0; // Draws with their alpha to coverage pixel shader
   uint32_t smaa = 0;
   uint32_t smaa_predicated = 0;
   uint32_t smaa_t2x = 0; // SMAA runs that resolved T2x
   uint32_t sr_draws = 0;
   uint32_t scene_copies = 0;
   uint32_t ended_by = 0; // The post pass the scene ended at, 1 for its depth's clear
   uint32_t blooms = 0;
   uint32_t ui_clears = 0;
   uint32_t display_maps = 0;
   uint32_t finished_frames = 0; // Copied by dgVoodoo, finished at present
   uint32_t hidden_ui_draws = 0;
   uint32_t gui_clamps = 0; // GUI draws with their output clamped to [0, 1]
   uint32_t ui_starts = 0; // Frames whose image without the GUI was drawn for the generator
   uint32_t replayed_blits = 0; // The same of frames without a GUI, from the finished one
   uint32_t camera = 0; // The scene had a camera of its own
   uint32_t depth_copied = 0;
};

Counters counters; // This frame's so far
Counters last_counters; // The last complete frame's

// ---- Motion vectors: D3DX assigns the vc4 registers per effect, so no row filters the vertex shaders that project with the camera. Each
// one's matrices come from "VertexShaderRegisters.hpp" by its hash, all column vectors. No translated vertex shader declares a resource. ----
constexpr uint32_t OBJECT_ROW = MV::Patch::DgVoodoo::OBJECT_ROW_OFFSET;
constexpr size_t MATRIX_SIZE = 4 * 16;
// The frame's view projection, which no draw reads alone: TakeFrameCamera builds it and keeps it at D3D9 c256, past the 256 constants a
// D3D9 vertex shader can read (the game's highest is c90)
constexpr MV::Camera FRAME_CAMERA = {.type = MV::CameraType::ViewProjection, .row = OBJECT_ROW + 256};
constexpr size_t FRAME_CAMERA_OFFSET = FRAME_CAMERA.row * 16;

using MV::D3D11::Matrix44D;

// `rows` of 4 (3 for an affine matrix)
Matrix44D ReadMatrix(const std::vector<uint8_t>& constants, size_t offset, size_t rows = 4)
{
   std::array<float, 16> values;
   std::memcpy(values.data(), constants.data() + offset, rows * 16);
   Matrix44D matrix;
   std::copy_n(values.begin(), rows * 4, matrix.m.begin());
   return matrix;
}

// The view projection a draw's world view projection holds: product * inverse(world)
Matrix44D RemoveWorld(const std::vector<uint8_t>& constants, size_t product_offset, size_t world_offset)
{
   return ReadMatrix(constants, product_offset) * ReadMatrix(constants, world_offset, 3).GetInverted();
}

const VertexShaderRegisters::Entry* FindRegisters(uint32_t hash)
{
   const auto* const entry = std::ranges::lower_bound(VertexShaderRegisters::ENTRIES, hash, {}, &VertexShaderRegisters::Entry::hash);
   return entry != std::end(VertexShaderRegisters::ENTRIES) && entry->hash == hash ? entry : nullptr;
}

// A world view projection takes the world as its tie-break, else the product itself; a view and a projection (the _default___ family)
// take the world. False for a shader without either.
bool FindShaderMatrices(const uint8_t* code, size_t code_size, MV::Camera* camera, MV::TieBreakRow* tie_break)
{
   using VertexShaderRegisters::NONE;
   const auto* const registers = FindRegisters(Utils::Hash::CRC32({code, code_size}));
   if (!registers)
      return false;
   const auto row = [](uint8_t reg) { return OBJECT_ROW + reg; };
   if (registers->world_view_projection != NONE)
   {
      *camera = {.type = MV::CameraType::WorldViewProjection, .row = row(registers->world_view_projection)};
      *tie_break = {.row = row(registers->world != NONE ? registers->world : registers->world_view_projection)};
      return true;
   }
   if (registers->view == NONE || registers->projection == NONE)
      return false;
   *camera = {.type = MV::CameraType::ViewAndProjection, .row = row(registers->view), .projection_row = row(registers->projection)};
   *tie_break = {.row = registers->world != NONE ? row(registers->world) : 0};
   return true;
}

// Drawn with the frame's camera: product * inverse(world) within a relative 1e-4 of the frame's view projection (each draw's is derived
// from its own matrices). Not the sky, which has its own projection, nor a shader without a world matrix (its tie-break is its product).
bool DrawnWithFrameCamera(const std::vector<uint8_t>& constants, const MV::D3D11::PatchedVertexShader& shader, const std::vector<uint8_t>& frame_camera)
{
   if (shader.translation_offset == shader.camera_offset)
      return false;
   const Matrix44D view_projection = RemoveWorld(constants, shader.camera_offset, shader.translation_offset);
   const Matrix44D frame_view_projection = ReadMatrix(frame_camera, FRAME_CAMERA_OFFSET);
   double largest = 0.0;
   double difference = 0.0;
   for (size_t i = 0; i < 16; i++)
   {
      largest = std::max(largest, std::abs(frame_view_projection.m[i]));
      difference = std::max(difference, std::abs(frame_view_projection.m[i] - view_projection.m[i]));
   }
   return difference <= largest * 1e-4;
}

// The canvas' fp16 mirror. Filtered by the resource, not the view (dgVoodoo binds single slice array views).
bool AcceptSceneColor(const D3D11_RENDER_TARGET_VIEW_DESC& view, const D3D11_TEXTURE2D_DESC& texture)
{
   return view.Format == DXGI_FORMAT_R16G16B16A16_FLOAT && texture.ArraySize == 1 && texture.SampleDesc.Count == 1;
}

// The upscalers that read the reactive mask: FSR, Luma TAA and XeSS (its responsive pixel mask; DLSS's current presets ignore it)
bool ReactiveMaskUsed(const DeviceData& data)
{
   if (!ReactiveMask || !data.game->sr_active)
      return false;
   const auto provider = SR::GetActiveType(std::get<ID3D11Device*>(data.device));
   return provider == SR::Type::Fsr3 || provider == SR::Type::Fsr4 || provider == SR::Type::LumaTaa || provider == SR::Type::XeSS;
}

bool CanFill(const DeviceData& data)
{
   return DB::HasShader(std::get<ID3D11Device*>(data.device), "Witcher_MotionVectorFill"_h);
}

// MSAA alpha to coverage on dgVoodoo's fixed function alpha test (Aurora's alpha tested materials, ALPHATESTENABLE): the game's own patch
constexpr MV::PixelPatch COVERAGE_PATCH = MV::PixelPatch::Game0;
// The vanilla canvas' [0, 1] clamp for the GUI's draws after the HDR display map (the inventory's hero is drawn with world materials, whose
// highlights would land above UI Paper White), alone and with the coverage
constexpr MV::PixelPatch GUI_PATCH = MV::PixelPatch::Game1;
constexpr MV::PixelPatch GUI_COVERAGE_PATCH = MV::PixelPatch::Game2;

std::vector<uint8_t> PatchPixelShader(MV::PixelPatch patch, const uint8_t* code, size_t size, std::string* error)
{
   if (patch == GUI_PATCH)
      return OutputClamp::PatchSaturate({code, size}, error);
   if (patch != COVERAGE_PATCH && patch != GUI_COVERAGE_PATCH)
      return {};
   std::vector<uint8_t> coverage = MV::Coverage::PatchPixelShader(code, size, error, 0.f, /*alpha_ref*/ true);
   return patch == COVERAGE_PATCH || coverage.empty() ? coverage : OutputClamp::PatchSaturate(coverage, error);
}

// ---- Helpers ----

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

bool IsPass(std::span<const uint32_t> hashes, uint32_t hash)
{
   return std::ranges::contains(hashes, hash);
}

// Writes only the color
ID3D11BlendState* GetRgbBlend(DeviceData& data)
{
   auto& blend_state = data.game->rgb_blend;
   if (!blend_state)
   {
      D3D11_BLEND_DESC blend = CD3D11_BLEND_DESC(D3D11_DEFAULT);
      blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
      std::get<ID3D11Device*>(data.device)->CreateBlendState(&blend, &blend_state);
   }
   return blend_state.Get();
}

bool CopyToScene(ID3D11DeviceContext* context, DeviceData& data, ID3D11ShaderResourceView* source, bool alpha)
{
   ID3D11BlendState* const blend = alpha ? nullptr : GetRgbBlend(data);
   return (alpha || blend) && Draw::D3D11::DrawFullscreen(context, {
                                                                      .shaders = {.name = "Scene Copy Back", .vertex_shader = "Copy_VS"_h, .pixel_shader = "Copy_PS"_h},
                                                                      .source = source,
                                                                      .target = data.game->scene.target.Get(),
                                                                      .blend = blend,
                                                                   });
}

// Copies `source` into the single sampled `destination` of its size. With the game's MSAA (`source` multisampled) CopyResource fails
// silently: a resolve, as `format`, Luma MSAA's weighted one if it can (as the game's resolves).
void CopyOrResolve(ID3D11DeviceContext* context, const DeviceData& data, ID3D11Resource* destination, ID3D11Resource* source, DXGI_FORMAT format)
{
   if (Describe(source).SampleDesc.Count <= 1)
      context->CopyResource(destination, source);
   else if (!data.game->msaa_resolve || !Draw::D3D11::ResolveMSAA(context, {.pixel_shader = "Witcher_MSAAResolve"_h, .source = source, .target = destination, .format = format}))
      context->ResolveSubresource(destination, 0, source, 0, format);
}

// A copy of what `target` views (resolved with the game's MSAA), for a pass that writes it
std::optional<DB::D3D11::Texture> Snapshot(ID3D11DeviceContext* context, const DeviceData& data, ID3D11RenderTargetView* target)
{
   D3D11_RENDER_TARGET_VIEW_DESC view;
   target->GetDesc(&view);
   const auto snapshot = Texture(std::get<ID3D11Device*>(data.device), "witcher_snapshot"_h, Size(target), view.Format, D3D11_BIND_RENDER_TARGET);
   if (snapshot)
      CopyOrResolve(context, data, snapshot->resource.Get(), Resource(target).Get(), view.Format);
   return snapshot;
}

// ---- The scene ----

// Opens the scene at the frame's first mesh draw into output sized depth (the half resolution water reflection draws before it): takes the
// scene depth, rolls the last frame's camera and objects over and picks the jitter the whole scene draws with. Once per present (the HUD
// and later passes never reopen it). Without motion vectors too (no jitter), for the scene's end.
void OpenScene(const Call& call, MV::D3D11::State& state, ID3D11DepthStencilView* dsv)
{
   auto& game = *call.device_data->game;
   const uint2 depth_size = Size(dsv);
   if (depth_size != call.device_data->GetResolutions().output)
   {
      game.refused_dsv = dsv;
      return;
   }
   if (state.active)
   {
      // A vertex shader already found not to draw meshes (screen space, no constants)
      const std::shared_lock lock(state.mutex);
      if (const auto known = state.vertex_shaders.find(call.hashes[size_t(ShaderStage::Vertex)]); known != state.vertex_shaders.end() && !known->second.shader)
         return;
   }
   game.scene.open = true;
   game.scene.depth = Resource(dsv);
   if (!state.active)
      return;
   // Halton (2, 3) over the upscaler's phase count, in pixels
   Math::float2 jitter;
   if (((game.sr_active && game.jitter) || ForceJitter) && !game.msaa)
   {
      const unsigned int phase = game.frame % unsigned(std::max(SR::GetJitterPhases(call.device), 1));
      jitter = {SR::HaltonSequence(phase, 2), SR::HaltonSequence(phase, 3)};
   }
   // SMAA T2x: two phases a quarter pixel off diagonally, only after a resolved frame. The projection moves opposite to the sample offsets
   // (0.25, 0.25) then (-0.25, -0.25) of SMAA.hlsl's subsample indices 1 and 2.
   if (game.t2x_history && !game.msaa)
   {
      game.t2x_phase = int(game.frame & 1);
      const float shift = game.t2x_phase == 0 ? -0.25f : 0.25f;
      jitter = {shift, shift};
   }
   if (!MV::D3D11::BeginFrame(state, dsv, depth_size, jitter))
      game.t2x_phase = -1;
}

// The frame's camera, which no draw reads alone: the view projection of the scene's first draw writing the scene depth with a perspective
// (the sky draws without depth writes, maybe with its own projection; a screen space draw's identity or orthographic one would feed the
// fill and FSR), from its vc4: world view projection * inverse(world), or projection * view (the _default___ family multiplies them in the
// shader). Before its motion vector draw.
void TakeFrameCamera(const Call& call, MV::D3D11::State& state, ID3D11DepthStencilView* dsv)
{
   using VertexShaderRegisters::NONE;
   if (state.camera || !dsv || !state.bound_states.object_buffer || !state.bound_states.DepthWritten() || Resource(dsv) != state.depth)
      return;
   const auto* const registers = FindRegisters(call.hashes[size_t(ShaderStage::Vertex)]);
   const std::vector<uint8_t>* const constants = state.constants.Latest(state.constants.Register(state.bound_states.object_buffer));
   if (!registers || !constants)
      return;
   const auto offset = [](uint8_t reg) { return size_t(OBJECT_ROW + reg) * 16; };
   const auto has = [&](uint8_t reg) { return reg != NONE && constants->size() >= offset(reg) + MATRIX_SIZE; };
   Matrix44D view_projection;
   if (has(registers->world_view_projection) && has(registers->world))
      view_projection = RemoveWorld(*constants, offset(registers->world_view_projection), offset(registers->world));
   else if (registers->world_view_projection == NONE && has(registers->view) && has(registers->projection))
      view_projection = ReadMatrix(*constants, offset(registers->projection)) * ReadMatrix(*constants, offset(registers->view));
   else
      return;
   // Clip w is row 3
   const auto& m = view_projection.m;
   if (!(std::abs(m[12]) + std::abs(m[13]) + std::abs(m[14]) >= 0.5))
      return;
   std::array<float, 16> matrix;
   std::ranges::transform(m, matrix.begin(), [](double value) { return float(value); });
   auto camera = std::make_shared<std::vector<uint8_t>>(FRAME_CAMERA_OFFSET + MATRIX_SIZE);
   std::memcpy(camera->data() + FRAME_CAMERA_OFFSET, matrix.data(), sizeof(matrix));
   MV::D3D11::SetFrameCamera(state, std::move(camera));
}

// The shader readable view of the scene depth (`depth_srv`): of the depth itself, or of a copy of it, taken now. Null without one (MSAA).
void UpdateDepthView(ID3D11DeviceContext* context, DeviceData& data)
{
   auto& game = *data.game;
   auto* const device = std::get<ID3D11Device*>(data.device);
   ID3D11Resource* const depth = game.scene.depth.Get();
   if (game.depth_srv_source != game.scene.depth)
   {
      game.depth_srv.Reset();
      game.depth_copy.Reset();
      game.depth_srv_source = depth;
      D3D11_TEXTURE2D_DESC desc = Describe(depth);
      if (Utils::Format::DXGI::IsTypeless(desc.Format) && desc.SampleDesc.Count == 1)
      {
         ID3D11Resource* readable = depth;
         if ((desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0)
         {
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.MiscFlags = 0;
            desc.CPUAccessFlags = 0;
            desc.Usage = D3D11_USAGE_DEFAULT;
            device->CreateTexture2D(&desc, nullptr, &game.depth_copy);
            readable = game.depth_copy.Get();
         }
         const CD3D11_SHADER_RESOURCE_VIEW_DESC view(D3D11_SRV_DIMENSION_TEXTURE2D, Utils::Format::DXGI::GetDepthReadFormat(desc.Format, /*stencil*/ false), 0, 1);
         if (readable)
            device->CreateShaderResourceView(readable, &view, &game.depth_srv);
      }
   }
   if (game.depth_copy && game.depth_srv)
   {
      context->CopyResource(game.depth_copy.Get(), depth);
      counters.depth_copied++;
   }
}

// The upscalers' depth and the camera motion of the texels no draw wrote, from the scene depth's view (UpdateDepthView), with the reactive
// masks if `write_masks` (see "Luma_Witcher_MotionVectorFill.cs_5_0.hlsl"). The caller saves the state.
bool FillMotionVectors(ID3D11DeviceContext* context, DeviceData& data, MV::D3D11::State& state, bool write_masks)
{
   auto& game = *data.game;
   if (!game.depth_srv || !state.uav || !state.device_depth_uav || !CanFill(data))
      return false;
   constexpr D3D11_BUFFER_DESC CONSTANTS_DESC = {.ByteWidth = sizeof(CB::MotionVectorFillConstants), .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_CONSTANT_BUFFER};
   if (!game.fill_constants && FAILED(std::get<ID3D11Device*>(data.device)->CreateBuffer(&CONSTANTS_DESC, nullptr, &game.fill_constants)))
      return false;
   CB::MotionVectorFillConstants constants = {
      .jitter_ndc = state.jitter_ndc,
      .reactive_scale = ReactiveScale,
      .reactive_threshold = ReactiveThreshold,
      .reactive_enabled = write_masks ? 1.f : 0.f,
   };
   // No frame camera (no perspective scene draw wrote depth): zero camera motion
   const auto reprojection = state.camera ? state.reprojection.m : Matrix44D().m;
   for (size_t row = 0; row < 4; row++)
      constants.reprojection[row] = {float(reprojection[row * 4]), float(reprojection[row * 4 + 1]), float(reprojection[row * 4 + 2]), float(reprojection[row * 4 + 3])};
   context->UpdateSubresource(game.fill_constants.Get(), 0, nullptr, &constants, 0, 0);
   // The depth and the motion vectors may be bound as targets (an SRV of a bound depth reads as null)
   context->OMSetRenderTargets(0, nullptr, nullptr);
   context->CSSetConstantBuffers(0, 1, game.fill_constants.GetAddressOf());
   Dispatch(context, "Witcher_MotionVectorFill"_h,
      std::array{state.uav.Get(), state.device_depth_uav.Get(), write_masks ? state.reactive_uav.Get() : nullptr, write_masks ? state.transparency_uav.Get() : nullptr},
      std::array{game.depth_srv.Get(), write_masks ? state.reactive_target_srv.Get() : nullptr}, Groups(state.scene_size));
   return true;
}

void FillMarkers(ID3D11DeviceContext* context, DeviceData& data)
{
   if (auto* const state = MV::D3D11::GetState(context))
   {
      UpdateDepthView(context, data);
      FillMotionVectors(context, data, *state, /*write_masks*/ false);
   }
}

constexpr MV::D3D11::Config MOTION_VECTORS = {
   .layout = MV::Patch::DgVoodoo::MakeLayout(),
   // With depth of field on, the "RenderWithDepth" techniques add the CoC at o1 to every material of the scene
   .game_target_count = 4,
   .frame_camera = FRAME_CAMERA,
   .accept_scene_color = AcceptSceneColor,
   .reactive_mask_used = ReactiveMaskUsed,
   .can_fill = CanFill,
   .targets_only = true,
   .mask_targets_only = false,
   .patch_pixel_shader = PatchPixelShader,
   .patches_replacement = [](uint32_t hash) { return hash == UI_MODEL; },
   // Nearly every material draw blends (see `unmasked_depth_writes`): the texels no draw wrote get their camera motion before the first
   // one blends over the fill's marker
   .fill_markers_before_blend = FillMarkers,
   // The unmatched alpha blended draws without depth writes (particles, smoke: their vertices are rewritten every frame) have the camera
   // motion only, not their own
   .mask_unmatched_blended = ReactiveMaskUsed,
   // Aurora draws its opaque materials alpha blended (SRC_ALPHA / INV_SRC_ALPHA, alpha 1) with depth writes, and its lights' additive
   // second wave (SRC_ALPHA / ONE) too: not reactive. Its translucents (glass, water, smoke) write no depth. The fog
   // is in the materials, and "volfog" blends ONE / INV_SRC_ALPHA: no fog writes the masks.
   .unmasked_depth_writes = true,
   .find_shader_matrices = FindShaderMatrices,
   .drawn_with_frame_camera = DrawnWithFrameCamera,
};

// The upscaler's and the frame generation's depth (the fill's copy), motion vectors and camera. False without a camera yet.
bool TagMotionInputs(ID3D11DeviceContext* context, DeviceData& data, const MV::D3D11::State& state)
{
   auto& game = *data.game;
   if (!state.texture || !state.device_depth)
      return false;
   if (state.camera)
   {
      // The game's units are meters
      const Matrix44D view_projection = ReadMatrix(*state.camera, FRAME_CAMERA_OFFSET);
      if (const auto camera = MakeViewProjectionCamera(view_projection.m.data(), /*row_vectors*/ false, 1.0))
      {
         game.camera = camera;
         counters.camera++;
      }
   }
   if (!game.camera)
      return false;
   game.camera->jitter_pixels = state.jitter;
   game.camera->mvs_scale = {float(state.scene_size.x), float(state.scene_size.y)}; // The motion vectors are UV deltas, previous minus current
   game.camera->camera_cut = !state.previous_camera;
   const Matrix44D reprojection = (state.camera ? state.reprojection : Matrix44D()).GetTransposed(); // For row vectors
   const Matrix44D inverse = reprojection.GetInverted();
   if (std::ranges::all_of(inverse.m, [](double value) { return std::isfinite(value); }))
   {
      std::ranges::transform(reprojection.m, game.camera->clip_to_prev_clip, [](double value) { return float(value); });
      std::ranges::transform(inverse.m, game.camera->prev_clip_to_clip, [](double value) { return float(value); });
   }
   data.SetCamera(*game.camera);
   DB::TagResource(context, DB::Scene::DEPTH, state.device_depth.Get());
   DB::TagResource(context, DB::Scene::MOTION_VECTORS, state.texture.Get());
   return true;
}

// DLAA, FSR Native AA, XeSS or Luma TAA on the jittered scene, its depth (the fill's copy) and the motion vectors; the result goes back into
// the scene's color. DLSS, FSR and XeSS run in Luma-Upscaler.exe (the game is 32 bit), Luma TAA in process. False if it didn't draw: SMAA
// then does. `masks`: the fill wrote this scene's masks.
bool DrawUpscaler(ID3D11DeviceContext* context, DeviceData& data, const MV::D3D11::State& state, bool masks)
{
   auto& game = *data.game;
   auto* const device = std::get<ID3D11Device*>(data.device);
   const uint2 size = Size(game.scene.target.Get());
   const auto output = Texture(device, "witcher_output"_h, size, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_UNORDERED_ACCESS);
   const auto exposure_texture = Texture(device, "witcher_exposure"_h, {1, 1}, DXGI_FORMAT_R32_FLOAT, 0);
   if (!output || !exposure_texture)
      return false;
   // The real exposure, never the upscalers' auto exposure. The game has no eye adaptation and the canvas is already exposed (1 = paper
   // white), so it's the grade's Exposure, which the display map applies in linear after the upscaler, here in the canvas' gamma 2.2
   // encoding the upscaler sees. Not 0, which FSR divides by.
   const auto& settings = Resources::LumaCBuffers::cb_luma_global_settings.GameSettings;
   const float exposure = settings.HDRTonemap >= 1.f ? std::pow(std::max(settings.Exposure, 0.01f), 1.f / 2.2f) : 1.f;
   context->UpdateSubresource(exposure_texture->resource.Get(), 0, nullptr, &exposure, sizeof(exposure), 0);

   DB::TagResource(context, DB::Sr::COLOR, Resource(game.scene.target.Get()).Get());
   DB::TagResource(context, DB::Sr::OUTPUT, output->resource.Get());
   DB::TagResource(context, DB::Sr::EXPOSURE, exposure_texture->resource.Get());
   // XeSS takes its responsive pixel mask from context creation on, so every draw then passes one (last scene's if the fill skipped this
   // one's)
   if (masks || (state.reactive && ReactiveMaskUsed(data) && SR::GetActiveType(device) == SR::Type::XeSS))
      DB::TagResource(context, DB::Sr::REACTIVE, state.reactive.Get());
   if (masks)
      DB::TagResource(context, DB::Sr::TRANSPARENCY, state.transparency.Get());
   // While the helper process starts there is no upscaler yet: SMAA stays on
   return SR::Draw(context, {.output_size = size, .render_size = size, .reset = game.reset_sr || output->created}) && CopyToScene(context, data, output->srv.Get(), /*alpha*/ false);
}

// SharpU keeps the triangular areas for patterns 3 and 12. Edge detection works on the gamma code, the
// neighborhood blending filters in linear light.
constexpr Effects::SMAA::Options SMAA_OPTIONS = {.area_texture = Effects::SMAA::AreaTexture::SharpU, .gamma_encoded = true};

// SMAA ULTRA on the scene (the post passes then see it antialiased, the UI draws after), predicated by the scene depth's edges. With T2x
// and this frame's motion vectors (`filled`: the fill wrote them), it resolves with the previous frame; without them this frame is 1x and the
// next one doesn't jitter.
bool DrawSMAA(ID3D11DeviceContext* context, DeviceData& data, bool filled)
{
   auto& game = *data.game;
   auto* const device = std::get<ID3D11Device*>(data.device);
   ID3D11RenderTargetView* const target = game.scene.target.Get();
   const uint2 size = Size(target);
   const auto snapshot = Snapshot(context, data, target);
   if (!snapshot)
      return false;
   // Null, for a plain ULTRA, when an input is missing
   ComPtr<ID3D11ShaderResourceView> predication;
   if (SmaaPredication && game.depth_srv && Size(game.depth_srv.Get()) == size && DB::HasShader(device, "Witcher_DepthEdges"_h))
   {
      if (const auto edges = Texture(device, "witcher_predication"_h, size, DXGI_FORMAT_R16_FLOAT, D3D11_BIND_UNORDERED_ACCESS))
      {
         Dispatch(context, "Witcher_DepthEdges"_h, std::array{edges->uav.Get()}, std::array{game.depth_srv.Get()}, Groups(size), {.custom_data_3 = SmaaPredicationTolerance});
         predication = edges->srv;
      }
   }
   if (SmaaPredicationView && predication)
      return CopyToScene(context, data, predication.Get(), /*alpha*/ true);

   const auto* const state = MV::D3D11::GetState(context);
   const bool t2x = game.t2x && filled && state && state->srv && Size(state->srv.Get()) == size;
   // T2x's resolve writes no alpha of the scene's, and SMAA draws only into single sampled targets
   const bool multisampled = Describe(Resource(target).Get()).SampleDesc.Count > 1;
   const auto output = t2x || multisampled ? Texture(device, "witcher_smaa"_h, size, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET) : std::nullopt;
   if (t2x && output)
   {
      game.t2x_resolved = Effects::SMAA::D3D11::DrawT2x(context, snapshot->srv.Get(), output->rtv.Get(),
                             {.velocity = state->srv.Get(), .subsample = float(game.t2x_phase + 1), .history_valid = game.t2x_history}, SMAA_OPTIONS, nullptr, predication.Get()) &&
         CopyToScene(context, data, output->srv.Get(), /*alpha*/ false);
   }
   bool drawn = game.t2x_resolved;
   if (!drawn && !multisampled)
      drawn = Effects::SMAA::D3D11::Draw(context, snapshot->srv.Get(), target, SMAA_OPTIONS, nullptr, predication.Get());
   else if (!drawn && output)
      drawn = Effects::SMAA::D3D11::Draw(context, snapshot->srv.Get(), output->rtv.Get(), SMAA_OPTIONS, nullptr, predication.Get()) && CopyToScene(context, data, output->srv.Get(), /*alpha*/ true);
   counters.smaa += drawn;
   counters.smaa_predicated += drawn && predication;
   counters.smaa_t2x += game.t2x_resolved;
   return drawn;
}

// A scene still open at the present is the main menu's GUI (a world has the GUI's depth clear after it): no upscaler, SMAA or RCAS on it.
// Before a state save: the scene draws left the motion vector module's bindings.
void DropScene(DeviceData& data, MV::D3D11::State& state)
{
   auto& game = *data.game;
   if (!game.scene.open)
      return;
   counters.ended_by = PRESENT_BLIT;
   game.scene.open = false;
   game.scene.done = true;
   state.scene_open = false;
   state.scene_done = true;
   state.fill_pending = false;
   MV::D3D11::RestoreGameBindings(state);
}

// Ends the scene at its first post pass (or the depth clear before the UI), before that pass reads the scene: the fill (the last camera
// motion, the depth, the reactive masks), then the upscaler; SMAA if the upscaler didn't draw; RCAS
void EndScene(ID3D11DeviceContext* context, DeviceData& data, MV::D3D11::State& state)
{
   auto& game = *data.game;
   game.scene.open = false;
   game.scene.done = true;
   state.scene_open = false;
   state.scene_done = true;
   if (state.active)
      game.scene.target = state.scene_rtv;
   const bool fill = std::exchange(state.fill_pending, false); // After a motion vector draw, else nothing to fill or upscale
   if ((!fill && !game.smaa) || !game.scene.target)
      return;
   MV::D3D11::RestoreGameBindings(state);
   Draw::D3D11::StateStack graphics{.mask = Draw::FULL_GRAPHICS};
   Draw::D3D11::StateStack compute{.mask = Draw::COMPUTE};
   Draw::D3D11::Save(context, graphics);
   Draw::D3D11::Save(context, compute);
   // The scene and its depth are bound, and its copies as inputs
   constexpr std::array<ID3D11ShaderResourceView*, 8> NO_INPUTS = {};
   context->PSSetShaderResources(0, UINT(NO_INPUTS.size()), NO_INPUTS.data());
   context->OMSetRenderTargets(0, nullptr, nullptr);
   UpdateDepthView(context, data);
   const bool masks = ReactiveMaskUsed(data) && state.reactive_target_srv && MV::D3D11::EnsureReactiveMasks(state, state.scene_size, /*previous*/ false);
   const bool filled = fill && FillMotionVectors(context, data, state, masks);
   // The depth comes from the fill
   const bool tagged = (game.sr_active || game.fg_active) && filled && TagMotionInputs(context, data, state);
   game.fg_inputs = game.fg_active && tagged;
   game.sr_drawn = game.sr_active && tagged && DrawUpscaler(context, data, state, masks);
   counters.sr_draws += game.sr_drawn;
   if (game.sr_drawn || (game.smaa && DrawSMAA(context, data, filled)))
   {
      ID3D11RenderTargetView* const target = game.scene.target.Get();
      // From a snapshot, as RCAS writes the target
      if (game.rcas_sharpness > 0.f)
         if (const auto snapshot = Snapshot(context, data, target))
            Effects::RCAS::D3D11::Draw(context, snapshot->srv.Get(), target, game.rcas_sharpness);
      D3D11_RENDER_TARGET_VIEW_DESC view;
      target->GetDesc(&view);
      context->OMSetRenderTargets(0, nullptr, nullptr);
      for (const auto& copy : game.scene.copies)
         CopyOrResolve(context, data, copy.Get(), Resource(target).Get(), view.Format);
   }
   Draw::D3D11::Restore(context, compute);
   Draw::D3D11::Restore(context, graphics);
}

// The canvas copies among a post pass's textures: same size and format as the scene
void FindSceneCopies(const Call& call, const MV::D3D11::State& state)
{
   auto& scene = call.device_data->game->scene;
   const auto canvas = Resource(state.active ? state.scene_rtv.Get() : scene.target.Get());
   if (!canvas)
      return;
   const auto canvas_desc = Describe(canvas.Get());
   std::array<ComPtr<ID3D11ShaderResourceView>, 8> inputs;
   call.context->PSGetShaderResources(0, UINT(inputs.size()), inputs[0].GetAddressOf());
   for (const auto& input : inputs)
   {
      const auto resource = Resource(input.Get());
      const auto desc = Describe(resource.Get());
      if (resource && resource != canvas && desc.Width == canvas_desc.Width && desc.Height == canvas_desc.Height && desc.Format == canvas_desc.Format && desc.ArraySize == 1 && desc.SampleDesc.Count == 1)
         scene.copies.push_back(resource);
   }
   counters.scene_copies = uint32_t(scene.copies.size());
}

// ---- UI ----

// "FinishCanvas" of `source` into `target`, which can be the same
bool DrawFinish(ID3D11DeviceContext* context, const DeviceData& data, ID3D11RenderTargetView* source, ID3D11RenderTargetView* target)
{
   context->OMSetRenderTargets(0, nullptr, nullptr);
   const auto snapshot = Snapshot(context, data, source);
   return snapshot && Draw::D3D11::DrawFullscreen(context, {
                                                              .shaders = {.name = "Finish Frame", .vertex_shader = "Copy_VS"_h, .pixel_shader = "Witcher_FinishFrame"_h},
                                                              .source = snapshot->srv.Get(),
                                                              .target = target,
                                                           });
}

// The generator's image without the UI, like the frame `target` views
std::optional<DB::D3D11::Texture> GetHudless(const DeviceData& data, ID3D11RenderTargetView* target)
{
   D3D11_RENDER_TARGET_VIEW_DESC view;
   target->GetDesc(&view);
   return Texture(std::get<ID3D11Device*>(data.device), DB::Fg::HUDLESS, Size(target), view.Format, D3D11_BIND_RENDER_TARGET);
}

// Before the GUI's first draw: the display mapped canvas, through what the end of the frame does to it. With `display_mapped` set, or it
// would be mapped twice.
void DrawHudless(const Call& call, ID3D11RenderTargetView* canvas)
{
   const auto hudless = GetHudless(*call.device_data, canvas);
   if (!hudless)
      return;
   Draw::D3D11::StateStack graphics{.mask = Draw::FULL_GRAPHICS};
   Draw::D3D11::Save(call.context, graphics);
   if (DrawFinish(call.context, *call.device_data, canvas, hudless->rtv.Get()))
   {
      DB::TagResource(call.context, DB::Fg::HUDLESS);
      counters.ui_starts++;
   }
   Draw::D3D11::Restore(call.context, graphics);
   Shaders::Variants::D3D11::BindRequestedResources(call.context, call.variant_stages);
}

// UI draw type 2: the HDR display map in place on the canvas where the GUI starts, from a copy of it ("Luma_Witcher_DisplayMap.ps_5_0.hlsl",
// pre-scaled by Game/UI paper white). The GUI then blends onto the mapped scene as vanilla, and the end of the frame only keeps it in range.
bool DrawDisplayMap(const Call& call, ID3D11RenderTargetView* canvas)
{
   if (!DB::HasShader(call.device, "Witcher_DisplayMap"_h))
      return false;
   call.device_data->MarkPass(PassMarker::MainPostProcessing);
   Draw::D3D11::StateStack graphics{.mask = Draw::FULL_GRAPHICS};
   Draw::D3D11::Save(call.context, graphics);
   call.context->OMSetRenderTargets(0, nullptr, nullptr);
   const auto snapshot = Snapshot(call.context, *call.device_data, canvas);
   const bool drawn = snapshot && Draw::D3D11::DrawFullscreen(call.context, {
                                                                               .shaders = {.name = "Display Map", .vertex_shader = "Copy_VS"_h, .pixel_shader = "Witcher_DisplayMap"_h},
                                                                               .source = snapshot->srv.Get(),
                                                                               .target = canvas,
                                                                            });
   Draw::D3D11::Restore(call.context, graphics);
   // Luma's own passes bound shaders, so Core no longer binds this variant's requests by itself
   Shaders::Variants::D3D11::BindRequestedResources(call.context, call.variant_stages);
   counters.display_maps += drawn;
   return drawn;
}

// The world, then the display map at the first draw into the canvas after the GUI's depth clear, then only GUI up to the present
// (replaced shaders too: the HUD medallion, Bink). True to skip the draw (Hide Gameplay UI: the pause menu and inventory too, the world
// behind them; videos stay).
bool TrackUI(const Call& call)
{
   auto& game = *call.device_data->game;
   const uint32_t pixel_shader = call.hashes[size_t(ShaderStage::Pixel)];
   game.blit_drawn |= pixel_shader == PRESENT_BLIT;
   if (pixel_shader == PRESENT_BLIT || !call.draw)
      return false;
   if (!game.world_drawn)
   {
      ComPtr<ID3D11DepthStencilView> dsv;
      call.context->OMGetRenderTargets(0, nullptr, &dsv);
      game.world_drawn = dsv && Size(dsv.Get()) == call.device_data->GetResolutions().output;
      if (game.world_drawn)
      {
         // Here rather than in OpenScene, which only runs with something to do at the scene's end: the settings show it in any case. This
         // frame's OpenScene comes after it, `sr_active` and `t2x` follow it from the next present.
         D3D11_DEPTH_STENCIL_VIEW_DESC view;
         dsv->GetDesc(&view);
         const bool msaa = view.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMS || view.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY;
         if (!std::exchange(game.msaa, msaa) && msaa)
            Log::Warning("The Witcher: the game's MSAA is on: DLAA, FSR, XeSS, Luma TAA and SMAA T2x stay off until Anti-aliasing is off in the game's options");
      }
      return false;
   }
   const bool hide = game.hide_ui && !IsPass(VIDEO, pixel_shader);
   if (!game.display_map_pending && !(hide && game.display_mapped))
      return false;
   const auto target = Target(call);
   if (!target || Size(target.Get()) != call.device_data->GetResolutions().output)
      return false;
   if (std::exchange(game.display_map_pending, false))
   {
      game.ui_started = true;
      game.display_mapped = DrawDisplayMap(call, target.Get());
      game.gui_canvas = Resource(target.Get());
      if (game.display_mapped && game.fg_inputs)
         DrawHudless(call, target.Get());
   }
   const bool skip = hide && game.display_mapped;
   counters.hidden_ui_draws += skip;
   return skip;
}

// dgVoodoo only blits (PRESENT_BLIT) into a back buffer of another format than its canvas. The game's own keeps its format (the upgrade is
// a mirror), so dgVoodoo copies or resolves the canvas into it, and what the blit's replacement does runs here, in place: "FinishCanvas".
void FinishFrame(DeviceData& data, IDXGISwapChain* swapchain)
{
   auto& game = *data.game;
   auto* const device = std::get<ID3D11Device*>(data.device);
   ComPtr<ID3D11Texture2D> buffer;
   if (const auto game_buffer = Display::Swapchain::DXGI::GetGameBuffer(swapchain); !game_buffer || FAILED(game_buffer.As(&buffer)))
      return;
   ID3D11Resource* const frame = Resources::Mirrors::GetEffectiveResource(buffer.Get());
   ComPtr<ID3D11RenderTargetView> target;
   if (FAILED(device->CreateRenderTargetView(frame, nullptr, &target)))
      return;
   ComPtr<ID3D11DeviceContext> context;
   device->GetImmediateContext(&context);
   if (auto* const state = MV::D3D11::GetState(device))
      DropScene(data, *state);
   Draw::D3D11::StateStack graphics{.mask = Draw::FULL_GRAPHICS};
   Draw::D3D11::Save(context.Get(), graphics);
   const bool finished = DrawFinish(context.Get(), data, target.Get(), target.Get());
   counters.finished_frames += finished;
   Draw::D3D11::Restore(context.Get(), graphics);
   // Without a GUI the finished frame is right as it is. With one that couldn't be kept apart, it has the GUI by now.
   if (finished && game.fg_inputs && !game.ui_started)
   {
      if (const auto hudless = GetHudless(data, target.Get()))
      {
         context->CopyResource(hudless->resource.Get(), frame);
         DB::TagResource(context.Get(), DB::Fg::HUDLESS);
         counters.replayed_blits++;
      }
   }
}

// CGuiMan::Render (0x9BA730) starts with a depth only clear to 1 of the canvas depth: after the world, everything up to the present is
// GUI, 3D GUI models included (they draw with that depth). Frames without post passes: the scene ends at any clear of its depth (the 3D HUD
// medallion draws with it).
bool OnClearDepthStencilView(ID3D11DeviceContext* context, ID3D11DepthStencilView* view, UINT flags, FLOAT depth, UINT8)
{
   auto* const state = MV::D3D11::GetState(context); // Null for a deferred context
   if (!state || (flags & D3D11_CLEAR_DEPTH) == 0 || !Settings::IsEnabled())
      return false;
   auto* const data = Devices::Find(state->device);
   if (!data || !data->game)
      return false;
   auto& game = *data->game;
   if (game.world_drawn && !game.display_mapped && (flags & D3D11_CLEAR_STENCIL) == 0 && depth == 1.f && Size(view) == data->GetResolutions().output)
   {
      game.display_map_pending = true;
      counters.ui_clears++;
   }
   if (game.scene.open && Resource(view) == game.scene.depth)
   {
      counters.ended_by = 1;
      EndScene(context, *data, *state);
   }
   return false;
}

// ---- MSAA ----

// The weighted resolve reads the samples of dgVoodoo's multisampled back buffer (the canvas), created without a shader resource bind (its
// fp16 mirror copies the description). The bind flag only: the formats stay as created.
void OnCreateTexture2D(ID3D11Device*, D3D11_TEXTURE2D_DESC1& desc, const D3D11_SUBRESOURCE_DATA*&)
{
   if (desc.SampleDesc.Count > 1 && (desc.BindFlags & D3D11_BIND_RENDER_TARGET) != 0 && (desc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS || desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM))
      desc.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
}

// dgVoodoo's resolves of the multisampled fp16 canvas (StretchRect into the post passes' textures; `destination` and `source` are the
// mirrors) with Core's weighted resolve, on the samples as they are (gamma encoded, 1 = paper white: no exposure). Alpha (values above 1
// the post passes read) keeps the hardware resolve's average. A pair it can't bind keeps the hardware resolve.
bool OnResolveSubresource(ID3D11DeviceContext* context, ID3D11Resource* destination, UINT destination_subresource, ID3D11Resource* source, UINT source_subresource, DXGI_FORMAT)
{
   auto* const state = MV::D3D11::GetState(context);
   auto* const data = state ? Devices::Find(state->device) : nullptr;
   if (!data || !data->game || !data->game->msaa_resolve || destination_subresource != 0 || source_subresource != 0)
      return false;
   if (Describe(source).Format != DXGI_FORMAT_R16G16B16A16_FLOAT || Describe(destination).Format != DXGI_FORMAT_R16G16B16A16_FLOAT)
      return false;
   if (!Draw::D3D11::ResolveMSAA(context, {.pixel_shader = "Witcher_MSAAResolve"_h, .source = source, .target = destination, .format = DXGI_FORMAT_R16G16B16A16_FLOAT}))
      return false;
   counters.msaa_resolves++;
   return true;
}

// The draw with `pixel_shader` in place of the game's
void DrawPatched(const Call& call, ID3D11PixelShader* pixel_shader)
{
   ComPtr<ID3D11PixelShader> game_shader;
   call.context->PSGetShader(&game_shader, nullptr, nullptr);
   call.context->PSSetShader(pixel_shader, nullptr, 0);
   Draw::RunOriginal(call);
   call.context->PSSetShader(game_shader.Get(), nullptr, 0);
}

// A GUI draw onto the canvas after the HDR display map needs the clamp. Not one into another target, and SDR clips the finished frame.
bool ClampsGui(const Call& call)
{
   const auto& game = *call.device_data->game;
   return game.display_mapped && Resources::LumaCBuffers::cb_luma_global_settings.DisplayMode == 1 && Resource(Target(call).Get()) == game.gui_canvas;
}

// At 4x and up (2x gives a coarser edge than the alpha test): the alpha tested materials (foliage, hair, fences) into the multisampled
// scene with their alpha to coverage version. Only with depth writes: the translucents may alpha test to skip invisible texels. False if
// it isn't one.
bool DrawWithCoverage(const Call& call, MV::D3D11::State& state)
{
   const uint32_t pixel_shader = call.hashes[size_t(ShaderStage::Pixel)];
   if (!call.draw || pixel_shader == 0 || pixel_shader == UI_MODEL || !state.bound_states.DepthWritten())
      return false;
   // The target first: most draws need no shader lookup
   const auto target = Target(call);
   D3D11_RENDER_TARGET_VIEW_DESC view = {};
   if (target)
      target->GetDesc(&view);
   if (view.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2DMS && view.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY)
      return false;
   if (Describe(Resource(target.Get()).Get()).SampleDesc.Count < 4)
      return false;
   ID3D11PixelShader* const coverage_shader = MV::D3D11::GetPatchedPixelShader(state, pixel_shader, ClampsGui(call) ? GUI_COVERAGE_PATCH : COVERAGE_PATCH);
   if (!coverage_shader)
      return false;
   DrawPatched(call, coverage_shader);
   counters.msaa_coverage++;
   return true;
}

// ---- Bloom ----

// The pyramid from the brightpass's fp16 scene copy, after EndScene put the upscaled scene in it. The brightpass's cb4 stays bound for the
// threshold.
void DrawLumaBloom(const Call& call)
{
   auto& game = *call.device_data->game;
   game.bloom.Reset();
   ComPtr<ID3D11ShaderResourceView> view;
   call.context->PSGetShaderResources(0, 1, &view);
   ComPtr<ID3D11Texture2D> scene;
   if (const auto input = Resource(view.Get()); !input || FAILED(input.As(&scene)))
      return;
   const auto desc = Describe(scene.Get());
   const auto source = Texture(call.device, "witcher_bloom_source"_h, {desc.Width, desc.Height}, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_UNORDERED_ACCESS);
   // Karis average first, so fireflies die spatially. On the gamma encoded copy, as the vanilla chain blurs.
   if (!source || !Draw::KarisAverage(call.context, scene.Get(), source->resource.Get()))
      return;
   Effects::Bloom::D3D11::GeneratePyramid(call.context, source->srv.Get(), &game.bloom,
      {.mip_count = uint32_t(std::size(BLOOM_SIGMAS)), .sigmas = BLOOM_SIGMAS, .prefilter_shader = "Witcher_BloomPrefilter"_h, .output_level = uint32_t(std::size(BLOOM_SIGMAS)) - 1});
   counters.blooms += game.bloom != nullptr;
   Shaders::Variants::D3D11::BindRequestedResources(call.context, call.variant_stages);
}

// ---- Events ----

// Every draw of the frame. One callback rather than on_shader_draw's, which would take the pass hashes away from the scene's and Hide
// Gameplay UI's
DrawResult OnDraw(const Call& call)
{
   auto* const state = MV::D3D11::GetState(call.context); // Null for a deferred context
   if (!state)
      return DrawResult::None;
   auto& game = *call.device_data->game;
   if (TrackUI(call))
      return DrawResult::Skip;

   const uint32_t pixel_shader = call.hashes[size_t(ShaderStage::Pixel)];
   if (game.track_scene && !game.scene.done)
   {
      if (pixel_shader == PRESENT_BLIT)
      {
         DropScene(*call.device_data, *state);
      }
      else if (std::ranges::any_of(SCENE_POST, [&](const Pass& pass) { return IsPass(pass.hashes, pixel_shader); }))
      {
         if (game.scene.open)
         {
            counters.ended_by = pixel_shader;
            FindSceneCopies(call, *state);
            EndScene(call.context, *call.device_data, *state);
            Shaders::Variants::D3D11::BindRequestedResources(call.context, call.variant_stages);
         }
      }
      else if (call.draw && call.hashes[size_t(ShaderStage::Vertex)] != 0 && !IsPass(VIDEO, pixel_shader))
      {
         ComPtr<ID3D11RenderTargetView> target;
         ComPtr<ID3D11DepthStencilView> dsv;
         // Only while something below reads them: most draws come after
         if (!game.scene.open || (state->active ? !state->camera : !game.scene.target))
            call.context->OMGetRenderTargets(1, &target, &dsv);
         // Not from the GUI's draws, after its depth clear
         if (!game.scene.open && !game.display_map_pending && !game.ui_started && dsv && dsv.Get() != game.refused_dsv)
            OpenScene(call, *state, dsv.Get());
         if (game.scene.open && state->active)
         {
            TakeFrameCamera(call, *state, dsv.Get());
            return MV::D3D11::DrawScene(*state, call);
         }
         // Without motion vectors the scene target is the one drawn with the scene depth (the motion vector draws check theirs)
         if (game.scene.open && !game.scene.target && target && dsv && Resource(dsv.Get()) == game.scene.depth && Size(target.Get()) == call.device_data->GetResolutions().output)
            game.scene.target = target;
      }
   }
   MV::D3D11::RestoreGameShaders(*state);

   if (game.msaa_resolve && MsaaCoverage && game.msaa && DrawWithCoverage(call, *state))
      return DrawResult::Replaced;

   // The medallion's replacement clamps itself, and a video's highlights stay
   if (call.draw && pixel_shader != PRESENT_BLIT && pixel_shader != UI_MODEL && !IsPass(VIDEO, pixel_shader) && ClampsGui(call))
   {
      if (ID3D11PixelShader* const clamped_shader = MV::D3D11::GetPatchedPixelShader(*state, pixel_shader, GUI_PATCH))
      {
         DrawPatched(call, clamped_shader);
         counters.gui_clamps++;
         return DrawResult::Replaced;
      }
   }

   if (game.luma_bloom && IsPass(GLOW_BRIGHTPASS, pixel_shader))
      DrawLumaBloom(call);
   // Bound every time, null included (the composite gates on LumaBloomEnable): a stale slot samples garbage
   else if (IsPass(GLOW_COMPOSITE, pixel_shader))
   {
      game.glow_drawn = true;
      call.context->PSSetShaderResources(LUMA_BLOOM_SLOT, 1, game.bloom.GetAddressOf());
   }
   return DrawResult::None;
}

void UpdateInstanceData(CB::LumaInstanceData& data, const GameDeviceData* game, const Resolutions&)
{
   data.GameData.DisplayMapped = game && game->display_mapped ? 1.f : 0.f;
   // Not `world_drawn`: the main menu's GUI draws with the canvas depth too, but no depth clear follows them, and it has no glow
   data.GameData.HasWorld = game && (game->display_map_pending || game->ui_started || game->glow_drawn) ? 1.f : 0.f;
}

void ReleaseDepthView(GameDeviceData& game)
{
   game.depth_srv.Reset();
   game.depth_copy.Reset();
   game.depth_srv_source.Reset();
}

// What stayed unused for a while goes (x86 address space), created again at its next use
constexpr uint32_t IDLE_RELEASE_FRAMES = 300;

// SMAA, its T2x, frame generation
constexpr std::array<std::array<uint64_t, 5>, 3> IDLE_TEXTURES = {{
   {"smaa_edges"_h, "smaa_weights"_h, "smaa_mask"_h, "witcher_smaa"_h, "witcher_predication"_h},
   {"smaa_t2x_a"_h, "smaa_t2x_b"_h},
   {DB::Fg::HUDLESS},
}};
// The pyramid's three levels, each with the one between its two passes (Bloom.cpp "Plan")
constexpr uint64_t BLOOM_TEXTURES[] = {"witcher_bloom_source"_h, "bloom_level_0"_h, "bloom_level_1"_h, "bloom_level_2"_h, "bloom_level_14"_h, "bloom_level_15"_h, "bloom_level_16"_h};
constexpr uint64_t UPSCALER_TEXTURES[] = {"witcher_output"_h, "witcher_exposure"_h};

void ReleaseTextures(ID3D11Device* device, std::span<const uint64_t> textures)
{
   for (const uint64_t texture : textures)
      if (texture)
         Resources::Allocator::D3D11::Release(device, texture);
}

void ReleaseIdleTextures(ID3D11Device* device, GameDeviceData& game)
{
   const std::array used = {counters.smaa != 0, counters.smaa_t2x != 0, game.fg_inputs};
   for (size_t group = 0; group < used.size(); group++)
   {
      if (used[group])
         game.idle_frames[group] = 0;
      else if (game.idle_frames[group]++ == IDLE_RELEASE_FRAMES)
         ReleaseTextures(device, IDLE_TEXTURES[group]);
   }
}

void OnInitSwapchain(DeviceData& data, IDXGISwapChain* swapchain, bool)
{
   auto& game = *data.game;
   game.scene = {};
   game.bloom.Reset();
   game.gui_canvas.Reset();
   ReleaseDepthView(game);
   game.t2x_resolved = false;
   game.t2x_history = false;
   game.reset_sr = true;
   if (auto* const state = MV::D3D11::GetState(std::get<ID3D11Device*>(data.device)))
      MV::D3D11::ReleaseSceneResources(*state);
   // Core makes the window borderless only when the game asks for exclusive fullscreen; the game's windowed mode (registry "FullScreen" 0)
   // keeps its title bar. With frame generation the swapchain is on Luma's hidden window, which would cover the game's and take its focus:
   // the game then sleeps for a second per frame.
   DXGI_SWAP_CHAIN_DESC desc;
   if (swapchain && Settings::IsEnabled() && Settings::Get(Display::Keys::SWAPCHAIN_FULLSCREEN) == 0 && SUCCEEDED(swapchain->GetDesc(&desc)))
      System::Window::MakeBorderless(Display::D3D11::D3D12SwapchainProxy::GetGameWindow(desc.OutputWindow));
}

void OnPresent(DeviceData& data, IDXGISwapChain* swapchain)
{
   auto& game = *data.game;
   auto* const device = std::get<ID3D11Device*>(data.device);
   // The game's D3D9 device exists by its first present, which runs on its render thread
   static bool first_present = true;
   if (std::exchange(first_present, false))
   {
      GammaRamp::ResetLeftover();
      if (!D3D9StateFilter::Install())
         Log::Warning("The Witcher: the D3D9 state filter is off: the game's D3D9 device wasn't found (another witcher.exe build?) or hooking it failed");
   }
   D3D9StateFilter::EndFrame();
   if (!std::exchange(game.blit_drawn, false) && swapchain && Settings::IsEnabled())
      FinishFrame(data, swapchain);
   // Published with the settings at the end of this present
   auto& settings = Resources::LumaCBuffers::cb_luma_global_settings.GameSettings;
   settings.GammaRampExponent = GammaRamp::GetGameExponent();

   const bool enabled = Settings::IsEnabled();
   game.msaa_resolve = enabled && Settings::Get<bool>("MSAAResolveEnable");
   game.smaa = enabled && Settings::Get<bool>("SMAAEnable");
   game.rcas_sharpness = enabled ? Settings::Get<float>("RCASSharpness") : 0.f;
   if (std::exchange(game.luma_bloom, enabled && settings.LumaBloomEnable > 0.5f) && !game.luma_bloom)
      ReleaseTextures(device, BLOOM_TEXTURES);
   game.hide_ui = enabled && Settings::Get<bool>("HideGameplayUI");
   game.bloom.Reset();

   // The history restarts after any frame the upscaler didn't draw (menus, loading, just picked, its helper starting)
   game.jitter = std::exchange(game.sr_drawn, false);
   game.reset_sr = !game.jitter;
   if (std::exchange(game.sr_active, enabled && SR::IsActive() && !game.msaa) && !game.sr_active)
      ReleaseTextures(device, UPSCALER_TEXTURES);
   game.fg_active = enabled && FG::ShouldGenerate() && !game.msaa;
   // SMAA T2x runs on the upscalers' motion vectors and gives way to an upscaler
   game.t2x = game.smaa && !game.sr_active && !game.msaa && Settings::Get<bool>("SMAAT2x");
   game.t2x_history = std::exchange(game.t2x_resolved, false) && game.t2x;
   game.t2x_phase = -1;
   const bool motion_vectors = game.sr_active || game.fg_active || game.t2x || (enabled && MotionVectorsWithoutUpscaler && !game.msaa);
   game.track_scene = motion_vectors || game.smaa || game.msaa_resolve;
   if (auto* const state = MV::D3D11::GetState(device))
   {
      const bool was_active = state->active;
      MV::D3D11::EndFrame(*state, motion_vectors);
      if (was_active && !state->active)
         MV::D3D11::ReleaseSceneResources(*state);
   }
   ReleaseIdleTextures(device, game);
   if (!game.track_scene)
      ReleaseDepthView(game);

   // A scene no post pass ended ends here
   game.scene = {};
   game.refused_dsv = nullptr;
   game.world_drawn = false;
   game.display_map_pending = false;
   game.display_mapped = false;
   game.fg_inputs = false;
   game.ui_started = false;
   game.glow_drawn = false;
   game.gui_canvas.Reset();

   msaa_shown = game.msaa;
   sr_active_shown = game.sr_active;
#if DEVELOPMENT
   near_plane_shown = game.camera ? game.camera->near_plane : 0.f;
   far_plane_shown = game.camera ? game.camera->far_plane : 0.f;
#endif
   last_counters = std::exchange(counters, {});
   ++game.frame;
}

std::optional<std::vector<uint8_t>> ClampOutputs(ShaderStage stage, uint32_t hash, std::span<const uint8_t> code, std::span<const uint8_t> container)
{
   return stage == ShaderStage::Pixel ? OutputClamp::Patch(code, container, hash) : std::nullopt;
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
      .tooltip = "Replaces the game's MSAA with an HDR-aware one (smoother edges on bright lights, foliage and fences; requires Anti-aliasing enabled in the game's options; not used with DLSS/FSR/XeSS or Luma TAA).",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = true,
      .live = true,
   },
   {
      .key = "SMAAEnable",
      .label = "SMAA Enable",
      .tooltip = "Adds SMAA anti-aliasing on top of the game's own MSAA (or alone with it off; not used with DLSS/FSR/XeSS or Luma TAA).",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = true,
      .live = true,
   },
   {
      .key = "SMAAT2x",
      .label = "SMAA T2x",
      .tooltip = "Smoother edges and less shimmering, by blending each frame with the previous one.\nCan look slightly softer in motion. Not used with DLSS/FSR/XeSS, Luma TAA or the game's MSAA (Anti-aliasing in the game's options).",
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
      .key = "SMAAPredicationDebugView",
      .label = "SMAA Predication Debug View",
      .tooltip = "Show the predication mask (red) instead of the scene.\nWant: black on flat surfaces, red across silhouettes. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = false,
      .source = Binding{&SmaaPredicationView},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "MSAACoverage",
      .label = "MSAA Alpha to Coverage",
      .tooltip = "The alpha tested materials' part of Luma MSAA. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&MsaaCoverage},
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
      .tooltip = "FSR's, Luma TAA's and XeSS's reactive masks from the alpha blended draws. Not saved.",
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
      .tooltip = "The additive draws' reactivity, scaled, capped at 0.9. Not saved.",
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
      .tooltip = "The non-additive draws' alpha under it is 0, over it 0.9 (AMD's binary mask; AMD 0.2). Not saved.",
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
      .key = "LumaBloomEnable",
      .label = "Luma Bloom Enable",
      .tooltip = "Replaces the game's bloom with a higher resolution one (the same look, without its blocky, flickering glow).",
      .category = "Bloom",
      .game_table = "Bloom",
      .default_value = true,
      .source = Binding{&cb_luma_global_settings.GameSettings.LumaBloomEnable},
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
#if DEVELOPMENT
   {
      .key = "D3D9StateFilter",
      .label = "D3D9 State Filter",
      .tooltip = "Drops redundant D3D9 state calls before dgVoodoo. Not saved.",
      .category = "Effects",
      .game_table = "Effects",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&D3D9StateFilter::Enabled},
      .live = true,
      .save_value = KeepDefault,
   },
#endif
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
   return msaa_shown ? Reason() : "Enable Anti-aliasing in the game's options.";
}

Reason SmaaDisabled()
{
   return sr_active_shown ? "Super Resolution replaces SMAA." : Reason();
}

Reason T2xDisabled()
{
   if (sr_active_shown)
      return "Super Resolution replaces SMAA T2x.";
   if (msaa_shown)
      return "Needs Anti-aliasing off in the game's options.";
   return Settings::Get<bool>("SMAAEnable") ? Reason() : "Enable SMAA first.";
}

Reason SharpnessDisabled()
{
   return Settings::Get<bool>("SMAAEnable") || sr_active_shown ? Reason() : "Needs SMAA or Super Resolution.";
}

Reason BloomIntensityDisabled()
{
   return Settings::Get<bool>("LumaBloomEnable") ? Reason() : "Enable Luma Bloom first.";
}

Reason VideoBoostDisabled()
{
   return Settings::Get<bool>("VideoAutoHDREnable") ? Reason() : "Enable Video AutoHDR first.";
}

const Settings::Compatibility::Rule RULES[] = {
   {.id = "witcher_msaa", .setting = "MSAAResolveEnable", .check = MsaaResolveDisabled},
   {.id = "witcher_smaa", .setting = "SMAAEnable", .check = SmaaDisabled},
   {.id = "witcher_t2x", .setting = "SMAAT2x", .check = T2xDisabled},
   {.id = "witcher_rcas", .setting = "RCASSharpness", .check = SharpnessDisabled},
   {.id = "witcher_bloom", .setting = "BloomIntensity", .check = BloomIntensityDisabled},
   {.id = "witcher_video", .setting = "VideoAutoHDRBoost", .check = VideoBoostDisabled},
};

void DrawSettings(DeviceData& data)
{
   if (data.game->msaa)
      UI::Widgets::Banner(UI::Widgets::Tone::Warning, "MSAA is on: DLAA, FSR, XeSS, Luma TAA, SMAA T2x and frame generation need Anti-aliasing off in the game's options.");
   if (UI::Widgets::Button("Reset Gamma Ramp"))
      GammaRamp::ResetDesktop();
}

#if DEVELOPMENT
void DrawDevelopment(DeviceData& data)
{
   const auto& game = *data.game;
   UI::Widgets::Property("Last frame", std::format("SR {}, T2x history {}, MSAA {}, scene ended by 0x{:08X}, copies {}", game.jitter, game.t2x_history, game.msaa, last_counters.ended_by, last_counters.scene_copies));
   if (game.camera)
      UI::Widgets::Property("Camera", std::format("FOV {:.3f}, near {:.4f} m, far {:.1f} m", game.camera->vert_fov, game.camera->near_plane, game.camera->far_plane));
   if (const auto* const state = MV::D3D11::GetState(std::get<ID3D11Device*>(data.device)))
   {
      const auto& stats = state->last_stats;
      UI::Widgets::Property("Motion vectors", std::format("draws {}, matched {}, camera only {}, other camera {}, uncopied {}, jitter only {}, reactive {}", stats.motion_vector_draws, stats.matched, stats.camera_only, stats.other_camera, stats.uncopied, stats.jitter_draws, stats.reactive_draws));
   }
   const auto calls = D3D9StateFilter::GetTotals();
   UI::Widgets::Property("D3D9 state calls", std::format("forwarded {}, dropped {}", calls.forwarded, calls.dropped));
   UI::Widgets::Property("Gamma ramp", std::format("exponent {:.3f}, swallowed {}", GammaRamp::GetGameExponent(), GammaRamp::Swallowed));
}
#endif

constexpr std::string_view DESCRIPTION =
   "Luma for \"The Witcher Enhanced Edition\" is developed by DristoforColumb and is open source and free.\n"
   "It adds HDR, HDR bloom, DLAA, FSR 3/4, XeSS or Luma TAA, SMAA anti-aliasing (with T2x), an HDR-aware MSAA with alpha to coverage and frame generation (FSR or DLSS).\n"
   "It runs through dgVoodoo2 (DirectX 9 -> 11).\n"
   "DLSS, FSR, XeSS and frame generation require Luma-Upscaler.exe next to the game's exe (Luma TAA doesn't).\n"
   "Do NOT run another HDR mod (e.g. RenoDX) alongside it.\n"
   "Thanks to the Luma team and contributors.\n"
   "If you enjoy it, consider donating.";
constexpr std::string_view CREDITS[] = {"DristoforColumb", "RenoDX (HDR tonemap method)", "SMAA (Iryoku)", "AMD FidelityFX (RCAS + FSR)", "NVIDIA NGX (DLSS)", "Intel XeSS", "dgVoodoo2 by Dege (DirectX 9 -> 11 wrapper, required)"};
constexpr Game::Link LINKS[] = {{"Buy DristoforColumb a Coffee on ko-fi", "https://ko-fi.com/dristoforcolumb"}, {"Join our \"HDR Den\" Discord", "https://discord.gg/J9fM3EVuEZ"}, {"Contribute on Github", "https://github.com/Filoppi/Luma-Framework"}};
} // namespace

void Luma::Game::Init()
{
   // Unreleased: HDR and the gamma slider still need their in-game validation
   SetInfo({.version = "2.0.0", .description = DESCRIPTION, .credits = CREDITS, .links = LINKS, .state = DevelopmentState::WorkInProgress});
   Settings::Register(SETTINGS);
   Settings::Compatibility::Register(RULES);
   // Paper white is the user's, not the OS reference level
   Settings::SetDefault(Display::Keys::LINK_OS_WHITE_LEVEL, false);
   cb_luma_global_settings.GameSettings.GammaRampExponent = GammaRamp::GetGameExponent();
   GammaRamp::DeclareHook();

   Shaders::Files::AddCustom({.name = "Witcher_MSAAResolve", .file = "Core/Luma_MSAAResolve_PS.hlsl", .target = "ps_5_0"});
   Shaders::Files::AddCustom({.name = "Witcher_BloomPrefilter", .file = "Luma_Witcher_BloomPrefilter.hlsl", .target = "ps_5_0", .entry = "bloom_prefilter_ps"});
   Effects::SMAA::SetFeatures({.morphological_edges = true, .edgeness_predication = true, .t2x = true, .t2x_uv_velocity = true});

   SetOptions({
      // dgVoodoo's translated shaders use b3 (its state) and b4 (the D3D9 constants)
      .cbuffers = {.settings_slot = 13, .data_slot = 12, .update_luma_instance_data = UpdateInstanceData},
      .smaa = true,
      .bloom = true,
      .chains = {.mode = Resources::Chains::Mode::Direct},
      .patching = {.patch_sync = ClampOutputs},
      .swapchain = {.mode = Display::Swapchain::Mode::Mirror, .hdr_output = Display::Swapchain::OutputMode::ScRgb, .borderless = true, .upgrade_buffer = true},
      // The canvas stays gamma encoded (1 = paper white) up to the present. The display map runs where the GUI starts, pre-scaled by
      // game / UI paper white (UI draw type 2); frames without a world are mapped whole at the present ("FinishFrame"), at game paper white.
      .composition = {.post_process_space = 0, .early_display_encoding = false, .vanilla_encoding = 1, .gamma_correction = 1, .gamut_mapping = 1, .ui_draw_type = 2},
      .sr = {.enable = true, .hdr = true, .inverted_depth = false, .mvs_jittered = false, .auto_exposure = false},
      .fg = {.enable = true},
      .device_data = GameDeviceDataType::Of<GameDeviceData>(),
      .supported_apis = {Api::D3D11},
   });
   // dgVoodoo's D3D9 back buffer surface (the canvas) and the post effects' copies. A mirror: changing a dgVoodoo resource's creation format
   // breaks its bookkeeping. No1Px: the wrapper fills unused SRV slots with 1x1 placeholders, which pass the aspect filter.
   using Resources::Upgrade::SizeFilters;
   Resources::Upgrade::SetRules({
      .method = Resources::Upgrade::Method::Mirror,
      .formats = {DXGI_FORMAT_R8G8B8A8_TYPELESS},
      .size_filters = SizeFilters::SwapchainResolution | SizeFilters::SwapchainAspectRatio | SizeFilters::No1Px,
   });
   for (const auto name : {"witcher_output", "witcher_exposure", "witcher_snapshot", "witcher_smaa", "witcher_predication", "witcher_bloom_source"})
      Resources::Database::RegisterRuntimeTexture(name);

   Events events = {.on_init_swapchain = OnInitSwapchain, .on_present = OnPresent, .on_draw_settings = DrawSettings};
#if DEVELOPMENT
   events.on_draw_development = DrawDevelopment;
#endif
   D3D11::Events d3d11_events = {
      .on_create_texture_2d = OnCreateTexture2D,
      .on_resolve_subresource = OnResolveSubresource,
      .on_clear_depth_stencil_view = OnClearDepthStencilView,
      .on_draw_or_dispatch = OnDraw,
   };
   Effects::MotionVectors::D3D11::AddEvents(events, d3d11_events, MOTION_VECTORS);
   SetEvents(events);
   SetEvents(d3d11_events);

   Trace::RegisterCounter("msaa.resolves", &last_counters.msaa_resolves);
   Trace::RegisterCounter("msaa.coverage", &last_counters.msaa_coverage);
   Trace::RegisterCounter("scene.smaa", &last_counters.smaa);
   Trace::RegisterCounter("scene.smaa_predication", &last_counters.smaa_predicated);
   Trace::RegisterCounter("smaa.t2x_resolved", &last_counters.smaa_t2x);
   Trace::RegisterCounter("sr_draws", &last_counters.sr_draws);
   Trace::RegisterCounter("scene.copies", &last_counters.scene_copies);
   Trace::RegisterCounter("scene.ended_by", &last_counters.ended_by);
   Trace::RegisterCounter("luma_blooms", &last_counters.blooms);
   Trace::RegisterCounter("ui.clears", &last_counters.ui_clears);
   Trace::RegisterCounter("ui.display_maps", &last_counters.display_maps);
   Trace::RegisterCounter("ui.finished_frames", &last_counters.finished_frames);
   Trace::RegisterCounter("ui.hidden_draws", &last_counters.hidden_ui_draws);
   Trace::RegisterCounter("ui.clamped_draws", &last_counters.gui_clamps);
   Trace::RegisterCounter("fg.ui_starts", &last_counters.ui_starts);
   Trace::RegisterCounter("fg.replayed_blits", &last_counters.replayed_blits);
   Trace::RegisterCounter("scene.camera", &last_counters.camera);
   Trace::RegisterCounter("scene.depth_copied", &last_counters.depth_copied);
#if DEVELOPMENT
   Trace::RegisterValue("sr.near_plane", [] { return double(near_plane_shown); });
   Trace::RegisterValue("sr.far_plane", [] { return double(far_plane_shown); });
   Trace::RegisterCounter("gamma.swallowed", &GammaRamp::Swallowed);
   D3D9StateFilter::RegisterCounters();
   for (const Pass& pass : SCENE_POST)
      Shaders::Database::SetDebugName(pass.name, pass.hashes);
   Shaders::Database::SetDebugName("Present Blit", std::array{PRESENT_BLIT});
   Shaders::Database::SetDebugName("Bink Y'CbCr To R'G'B'", VIDEO);
   Shaders::Database::SetDebugName("Volumetric Fog Composite", std::array{0x237D7672u, 0xBCEFF364u});
#endif
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
