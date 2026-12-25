#include "Luma.hpp"
#include "Effects/Bloom/Vulkan/VulkanBloom.hpp"
#include "Effects/RCAS/Vulkan/VulkanRcas.hpp"
#include "Effects/SMAA/Vulkan/VulkanSmaa.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Shaders/ShaderOutputClamp.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"
#include "ShaderKeys.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace Luma;

// Borderlands 2 (2012, Steam) is x86 UE3 on D3D9: it runs through DXVK, whose d3d9.dll loads Luma as the game folder's vulkan-1.dll.

struct Luma::Game::GameDeviceData
{
   std::atomic<float> bloom_threshold = -1.f; // The area's, from the game's bright pass. Negative until its first one.
   VkImage graded = VK_NULL_HANDLE; // What the tonemap drew to, until the end of the frame
   VkImage scene = VK_NULL_HANDLE; // What the last tonemap read
};

namespace {
namespace DB = Resources::Database;
using Game::DrawResult;
using Game::Vulkan::Call;

float luma_bloom_enable = 1.f;
int32_t hide_gameplay_ui = 0;
int32_t smaa_enable = 1;
float rcas_sharpness = 0.f;
#if DEVELOPMENT
int32_t smaa_predication = 1;
float smaa_predication_tolerance = 0.02f;
#else
constexpr bool smaa_predication = true;
constexpr float smaa_predication_tolerance = 0.02f; // Of the view depth
#endif

// Upgraded, the target no longer clamps what is drawn onto it after the tonemap
std::optional<std::vector<uint8_t>> ClampUI(ShaderStage stage, uint32_t hash, std::span<const uint8_t> code, std::span<const uint8_t>)
{
   if (stage != ShaderStage::Pixel || Shaders::GetKeyHash(hash) != ShaderKeys::UI_EMISSIVE.hash)
      return std::nullopt;
   return Shaders::Patching::ClampOutput0(code);
}

// Of the shaders the module replaces: not the movies
const std::vector<uint32_t>& GetTonemaps()
{
   static const std::vector<uint32_t> tonemaps = [] {
      std::vector<uint32_t> hashes;
      for (const ShaderKeys::Shader& shader : ShaderKeys::REPLACED)
      {
         if (shader.name.starts_with("Tonemap"))
            hashes.push_back(shader.hash);
      }
      return hashes;
   }();
   return tonemaps;
}

// ---- Bloom ----

constexpr uint32_t BLOOM_BRIGHT_PASS[] = {ShaderKeys::BLOOM_BRIGHT_PASS.hash};
constexpr uint32_t FXAA[] = {ShaderKeys::FXAA.hash};
constexpr float BLOOM_SIGMAS[] = {1.5f, 2.f, 2.f, 2.f, 1.f, 1.f}; // The wider middle is a soft halo

// Its threshold is the area's own: 0.5 to 1.3 were seen
DrawResult ReadBloomThreshold(const Call& call)
{
   constexpr uint32_t REGISTERS[] = {8, 9}; // GatherParams, BloomScaleAndThreshold
   std::array<float, 4> constants[std::size(REGISTERS)] = {};
   static std::atomic<uint32_t> misses = 0;
   if (!DB::Vulkan::ReadDxvkConstants(call.command_buffer, ShaderStage::Pixel, call.hashes[size_t(ShaderStage::Pixel)], REGISTERS, constants))
   {
      // The first ones are read some frames later
      if (++misses == 120)
         Log::Warning("Borderlands 2: the bloom's threshold can't be read, Luma's keeps its default");
   }
   else if (constants[0][0] == 4.f && constants[1][1] > 0.f && constants[1][1] < 100.f)
      call.device_data->game->bloom_threshold = constants[1][1];
   else if (static std::atomic<bool> warned = false; !warned.exchange(true))
      Log::Warning("Borderlands 2: the bloom's scale {} and threshold {} aren't as expected, Luma's keeps the last one", constants[0][0], constants[1][1]);
   return DrawResult::None;
}

// Core's pyramid from `scene`, which the tonemap reads and which it then has in place of the game's bloom: that one is clamped, and a quarter of the
// resolution. Without it the tonemap draws the game's.
void DrawBloom(const Call& call, const DB::Vulkan::Image& scene)
{
   if (luma_bloom_enable == 0.f)
      return;
   const VkExtent3D size = scene.GetSize();
   // Fireflies end here: only an upscaler has a history to hide them
   const auto source = DB::GetTexture(call.device, "bl2_bloom_source"_h, size.width, size.height, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT);
   if (!source || !Draw::KarisAverage(call.command_buffer, scene, *source))
      return;
   const float threshold = call.device_data->game->bloom_threshold;
   DB::Vulkan::Image bloom;
   if (Effects::Bloom::Vulkan::GeneratePyramid(call.command_buffer, *source, bloom,
          {.mip_count = uint32_t(std::size(BLOOM_SIGMAS)),
             .sigmas = BLOOM_SIGMAS,
             .threshold = threshold > 0.f ? threshold : 1.f,
             .prefilter_shader = "BL2_BloomPrefilter"_h}))
      DB::TagResource(call.command_buffer, "bl2_bloom"_h, bloom);
}

// ---- Anti-aliasing ----

// SMAA's predication from the view depth in the scene's alpha, which maps 1:1 only at the same size. Null, for a plain ULTRA, without it.
DB::Vulkan::Image DrawPredication(const Call& call, const DB::Vulkan::Image& scene, VkExtent3D size)
{
   const VkExtent3D scene_size = scene.GetSize();
   if (!smaa_predication || scene_size.width != size.width || scene_size.height != size.height)
      return {};
   const auto edges = DB::GetTexture(call.device, "bl2_predication"_h, size.width, size.height, VK_FORMAT_R16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT);
   if (!edges || !Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "BL2_DepthExtract"_h, .custom = {.custom_data_3 = smaa_predication_tolerance}, .inputs = {.sources = {&scene, 1}}, .outputs = {*edges}, .groups = {(size.width + 7) / 8, (size.height + 7) / 8, 1}}))
      return {};
   return *edges;
}

// On the tonemap's output, before the HUD: a snapshot of the target, then the last pass writes the target
void AntiAlias(const Call& call, const DB::Vulkan::Image& scene, const DB::Vulkan::Image& target)
{
   constexpr Effects::SMAA::Options SMAA_OPTIONS = {.area_texture = Effects::SMAA::AreaTexture::SharpU, .gamma_encoded = true};
   const VkExtent3D size = target.GetSize();
   const auto get = [&](uint64_t name) { return DB::GetTexture(call.device, name, size.width, size.height, target.format, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT); };
   const auto snapshot = get("bl2_snapshot"_h);
   if (!snapshot || !Draw::Copy(call.command_buffer, target, *snapshot))
      return;
   DB::Vulkan::Image image = *snapshot;
   if (smaa_enable)
   {
      const auto smaa = rcas_sharpness > 0.f ? get("bl2_smaa"_h) : std::nullopt;
      if (Effects::SMAA::Vulkan::Draw(call.command_buffer, image, smaa ? *smaa : target, SMAA_OPTIONS, {}, DrawPredication(call, scene, size)) && smaa)
         image = *smaa;
   }
   if (rcas_sharpness > 0.f)
      Effects::RCAS::Vulkan::Draw(call.command_buffer, image, target, rcas_sharpness);
}

// The game's, which reads the scene before the tonemap does and whose output nothing reads
DrawResult SkipFXAA(const Call& call)
{
   if (!smaa_enable || !DB::HasShader(call.device, "SMAA_Edge_PS"_h))
      return DrawResult::None;
   const DB::Vulkan::Image source = DB::Vulkan::FindDxvkImage(call.command_buffer, ShaderStage::Pixel, call.hashes[size_t(ShaderStage::Pixel)], 0);
   return source && source.image == call.device_data->game->scene ? DrawResult::Skip : DrawResult::None;
}

// ---- UI ----

// Not saved: a stuck "on" would look like a broken HUD
Settings::Value KeepDefault(const Settings::Setting& setting, const Settings::Value&)
{
   return setting.default_value;
}

bool IsAlphaBlended(const Tracking::Vulkan::CommandBuffer::State& state)
{
   const Tracking::Vulkan::Pipeline& pipeline = *state.pipelines[0];
   const auto& targets = std::ranges::contains(pipeline.dynamic, VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT) ? state.blend.targets : pipeline.blend.targets;
   return !targets.empty() && targets[0].blendEnable;
}

// After the tonemap the HUD is all that is alpha blended or drawn onto the tonemap's target. What it draws to textures of its own comes before.
DrawResult HideUI(const Call& call)
{
   auto& game = *call.device_data->game;
   if (game.graded == VK_NULL_HANDLE || !call.draw)
      return DrawResult::None;
   const auto* dispatch = Hooks::Vulkan::FindDeviceCached(call.command_buffer);
   const auto* recorded = dispatch ? Tracking::Vulkan::FindCommandBuffer(*dispatch, call.command_buffer) : nullptr;
   const auto target = recorded && !recorded->state.targets.colors.empty() ? recorded->state.targets.colors[0].view : nullptr;
   if (!target || !target->image)
      return DrawResult::None;
   // DXVK's own draw at the end of the frame. The present itself is on another thread.
   if (target->image->swapchain != VK_NULL_HANDLE)
      game.graded = VK_NULL_HANDLE;
   const uint32_t key = Shaders::GetKeyHash(call.hashes[size_t(ShaderStage::Pixel)]);
   // DXVK's copies have no key
   if (!hide_gameplay_ui || game.graded == VK_NULL_HANDLE || key == 0 || key == ShaderKeys::FXAA.hash || std::ranges::contains(GetTonemaps(), key))
      return DrawResult::None;
   return IsAlphaBlended(recorded->state) || target->image->handle == game.graded ? DrawResult::Skip : DrawResult::None;
}

DrawResult Tonemap(const Call& call)
{
   const DB::Vulkan::Image target = DB::Vulkan::FindBoundTarget(call.command_buffer, 0);
   const DB::Vulkan::Image scene = DB::Vulkan::FindDxvkImage(call.command_buffer, ShaderStage::Pixel, call.hashes[size_t(ShaderStage::Pixel)], 0);
   call.device_data->game->graded = target.image;
   call.device_data->game->scene = scene.image;
   if (!scene)
      return DrawResult::None;
   DrawBloom(call, scene);
   if (!target || (!smaa_enable && rcas_sharpness <= 0.f))
      return DrawResult::None;
   Draw::RunOriginal(call);
   AntiAlias(call, scene, target);
   return DrawResult::Replaced;
}

using Resources::LumaCBuffers::cb_luma_global_settings;
using Settings::Range;
using Settings::Sources::Binding;

const Settings::Setting SETTINGS[] = {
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
      .key = "SMAAEnable",
      .label = "SMAA Enable",
      .tooltip = "Replaces the game's FXAA with SMAA (works with the game's Anti-aliasing setting on or off).",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = true,
      .source = Binding{&smaa_enable},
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
      .source = Binding{&rcas_sharpness},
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
      .source = Binding{&smaa_predication},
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
      .source = Binding{&smaa_predication_tolerance},
      .live = true,
   },
#endif
   {
      .key = "LumaBloomEnable",
      .label = "Luma Bloom Enable",
      .tooltip = "Replaces the game's bloom with a wider, softer HDR bloom.",
      .category = "Bloom",
      .game_table = "Bloom",
      .default_value = true,
      .source = Binding{&luma_bloom_enable},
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
      .key = "VignetteIntensity",
      .label = "Vignette Intensity",
      .tooltip = "Vignette strength (1 = vanilla, 0 = none).",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = 1.f,
      .range = Range{0.f, 1.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.VignetteIntensity},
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
      .source = Binding{&hide_gameplay_ui},
      .live = true,
      .save_value = KeepDefault,
   },
};

const Settings::Compatibility::Rule RULES[] = {
   {.id = "bl2_bloom", .setting = "BloomIntensity", .check = [] { return luma_bloom_enable != 0.f ? std::optional<std::string>() : "Enable Luma Bloom first."; }},
   {.id = "bl2_video", .setting = "VideoAutoHDRBoost", .check = [] { return Settings::Get<bool>("VideoAutoHDREnable") ? std::optional<std::string>() : "Enable Video AutoHDR first."; }},
};

constexpr std::string_view DESCRIPTION =
   "Luma for \"Borderlands 2\" is developed by DristoforColumb and is open source and free.\n"
   "It adds HDR, SMAA anti-aliasing and a new bloom, plus 16x anisotropic filtering.\n"
   "It runs through DXVK (DirectX 9 -> Vulkan).\n"
   "Do NOT run another HDR mod (e.g. RenoDX) alongside it.\n"
   "Thanks to the Luma team and contributors.\n"
   "If you enjoy it, consider donating.";
constexpr std::string_view CREDITS[] = {"DristoforColumb", "RenoDX (HDR tonemap method)", "DXVK (DirectX 9 -> Vulkan, required)"};
constexpr Game::Link LINKS[] = {{"Buy DristoforColumb a Coffee on ko-fi", "https://ko-fi.com/dristoforcolumb"}, {"Join our \"HDR Den\" Discord", "https://discord.gg/J9fM3EVuEZ"}, {"Contribute on Github", "https://github.com/Filoppi/Luma-Framework"}};
} // namespace

void Luma::Game::Init()
{
   SetInfo({.name = "Borderlands 2", .version = "2.0.0", .description = DESCRIPTION, .credits = CREDITS, .links = LINKS, .state = DevelopmentState::WorkInProgress});
   Settings::Register(SETTINGS);
   Settings::Compatibility::Register(RULES);
   // Paper white is the user's, not the OS reference level
   Settings::SetDefault(Display::Keys::LINK_OS_WHITE_LEVEL, false);

   for (const ShaderKeys::Shader& shader : ShaderKeys::REPLACED)
      Shaders::Files::AddRedirect(shader.name, shader.GetHashes());

   Shaders::Files::AddCustom({.name = "BL2_BloomPrefilter", .file = "Luma_BL2_BloomPrefilter.hlsl", .target = "ps_5_0", .entry = "bloom_prefilter_ps"});
   Shaders::Files::AddCustom({.name = "BL2_DepthExtract", .file = "Luma_BL2_DepthExtract.hlsl", .target = "cs_5_0"});
   for (const auto name : {"bl2_bloom", "bl2_bloom_source", "bl2_predication", "bl2_snapshot", "bl2_smaa"})
      DB::RegisterRuntimeTexture(name, DB::Invalidation::SwapchainResize | DB::Invalidation::RenderResolutionChange | DB::Invalidation::Idle);

   Effects::SMAA::SetFeatures({.morphological_edges = true, .edgeness_predication = true});
   SetOptions({
      .bindings = {.read_buffers = true}, // The bright pass's constants
      .smaa = true,
      .bloom = true,
      .samplers = {.upgrade = true},
      .chains = {.mode = Resources::Chains::Mode::Direct},
      .patching = {.patch_sync = ClampUI},
      .swapchain = {.upgrade_buffer = true},
      // The canvas stays in gamma space: the HUD blends onto it after the tonemap, which pre-scales by game / UI paper white (UI draw type 2)
      .composition = {.post_process_space = 0, .early_display_encoding = false, .vanilla_encoding = 1, .gamma_correction = 1, .gamut_mapping = 1, .ui_draw_type = 2},
      .device_data = GameDeviceDataType::Of<GameDeviceData>(),
      // A message box would take the game's mouse
      .notifications = {.silent_asserts = true},
      .supported_apis = {Api::Vulkan},
   });
   // The scene is already fp16. The tonemap and the HUD write an 8 bit target that is copied to the swapchain, the only HDR clip. The bloom's
   // RGBA16 UNORM targets stay: its passes rely on their clamp. DXVK gives each 8 bit render target sRGB views, used or not.
   using Resources::Upgrade::SizeFilters;
   Resources::Upgrade::SetRules({
      .formats = {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM},
      .srgb_views = true,
      // The game stays within 16:9 on other displays, unless its aspect ratio is unlocked
      .size_filters = SizeFilters::SwapchainResolution | SizeFilters::SwapchainAspectRatio | SizeFilters::CustomAspectRatio | SizeFilters::No1Px,
   });

   SetEvents(Vulkan::Events{.on_shader_draw = {{BLOOM_BRIGHT_PASS, ReadBloomThreshold}, {FXAA, SkipFXAA}, {GetTonemaps(), Tonemap}}, .on_draw_or_dispatch = HideUI});

#if DEVELOPMENT
   for (const ShaderKeys::Shader& shader : ShaderKeys::REPLACED)
      Shaders::Database::SetDebugName(shader.name, shader.GetHashes());
   for (const ShaderKeys::Shader& shader : ShaderKeys::NAMED)
      Shaders::Database::SetDebugName(shader.name, shader.GetHashes());
   Shaders::Database::SetDebugName(ShaderKeys::UI_EMISSIVE.name, ShaderKeys::UI_EMISSIVE.GetHashes());
#endif
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
