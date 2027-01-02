#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "Luma.hpp"
#include "Steps.hpp"
#include "Draw/Vulkan/VulkanDrawObjects.hpp"
#include "Effects/SuperResolution/LumaTaa.hpp"
#include "Effects/SuperResolution/SuperResolutionKeys.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanSuperResolution.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Hooks/Vulkan/VulkanRequirements.hpp"
#include "Resources/ResourceAllocator.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "System/Modules.hpp"

// A Luma for the test's apps (VulkanSrTest.cpp): gives its TAA draw to super resolution, with the images and the camera of a game's module
using namespace Luma;
using Game::DrawResult;
using Resources::Database::Vulkan::Image;
namespace Database = Resources::Database;
namespace SR = Effects::SR;

namespace {
constexpr std::array EXPOSURES = {0.5f, 32.f}; // The right one of the scene, and another
constexpr float PRE_EXPOSURE = 4.f; // Of Step::PreExposure's scene
constexpr float SRGB_PRE_EXPOSURE = 1.f / 16.f; // Of Step::Srgb's
constexpr Math::uint2 DYNAMIC_MIN = {640, 360};

// Static, as Game::Vulkan::ShaderDraw needs them
std::array<uint32_t, 1> scene_hash, taa_hash, compute_taa_hash;

// As the app draws it
struct Frame
{
   Math::float2 jitter;
   bool reset = false;
   Math::uint2 render_size = {640, 360}; // What the scene fills of its images
};

Frame frame;

// Of Step::Dynamic. DynamicTest.hpp has others.
struct
{
   Math::uint2 max = {960, 540};
   int32_t preset = 0;
} dynamic;

std::string errors;
Step step = Step::Off;
int fsr_refusals = 0; // Before the step
uint32_t scenes = 0, upscaled = 0, refused = 0;
uint32_t lost = 0; // The draws before another provider takes over
VkDevice device = VK_NULL_HANDLE;

std::optional<SR::Provider> chosen; // The run's
bool is_ready = false; // LumaSrTestReady's: until then no provider is chosen
int32_t fsr4_model = 0;

// Auto without a name
SR::Provider FindProvider(std::string_view name)
{
   for (size_t i = 0; i < SR::TYPE_COUNT; i++)
   {
      for (size_t j = 0; j < size_t(SR::Provider::Count); j++)
      {
         if (SR::GetTypeName(SR::Type(i)) == name && SR::MatchesProvider(SR::Provider(j), SR::Type(i)))
            return SR::Provider(j);
      }
   }
   return SR::Provider::Auto;
}

// What the run is for: LUMA_TEST_PROVIDER and LUMA_TEST_FSR4_MODEL
void ReadChosen()
{
   char name[32] = {}, model[4] = {};
   GetEnvironmentVariableA("LUMA_TEST_PROVIDER", name, DWORD(std::size(name)));
   GetEnvironmentVariableA("LUMA_TEST_FSR4_MODEL", model, DWORD(std::size(model)));
   chosen = FindProvider(name);
   fsr4_model = std::atoi(model);
}

// Of RefusingFsr.cpp, 0 without it
int GetFsrRefusals()
{
   const auto get = reinterpret_cast<int (*)()>(GetProcAddress(GetModuleHandleW(L"amd_fidelityfx_upscaler_vk.dll"), "TestGetRefusals"));
   return get ? get() : 0;
}

bool Expect(bool condition, std::string_view what)
{
   if (!condition && !errors.contains(what))
      errors += std::format("{}\n", what);
   return condition;
}

// Whose textures are of Core's allocator, unlike those of the vendors' libraries
bool HasTextures(std::string_view prefix)
{
   return std::ranges::any_of(Resources::Allocator::GetTextures(), [&](const std::string& name) { return name.starts_with(prefix); }, &Resources::Allocator::TextureInfo::name);
}

bool HasLumaTaaTextures()
{
   return HasTextures("Luma TAA");
}

uint32_t HashFile(const wchar_t* name)
{
   std::ifstream file(System::Modules::GetPath(nullptr).parent_path() / name, std::ios::binary);
   const std::vector<char> code((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
   return code.empty() ? 0 : Utils::Hash::CRC32({reinterpret_cast<const uint8_t*>(code.data()), code.size()});
}

DrawResult OnScene(const Game::Vulkan::Call& call)
{
   scenes++;
   // Before the images are tagged: a new size makes the database forget them
   Expect(bool(Database::TagBoundTarget(call.command_buffer, 0, Database::Sr::COLOR)), "the scene's color");
   const Math::uint2 size = frame.render_size;
   const Camera camera = {.jitter_pixels = frame.jitter,
      .mvs_scale = {float(size.x), float(size.y)},
      .vert_fov = 1.f,
      .near_plane = 0.1f,
      .far_plane = 1000.f,
      .camera_cut = frame.reset};
   call.device_data->SetRenderRange(step == Step::Dynamic ? std::optional(RenderSizeRange{DYNAMIC_MIN, dynamic.max}) : std::nullopt);
   call.device_data->SetRenderResolution(size, &camera);
   Expect(bool(Database::TagBoundTarget(call.command_buffer, 1, Database::Scene::MOTION_VECTORS)), "the scene's motion vectors");
   Expect(bool(Database::TagBoundDepth(call.command_buffer, Database::Scene::DEPTH)), "the scene's depth");
   return DrawResult::None;
}

// What the step gives beyond the images, and asks for
SR::DrawOverrides GetOverrides(VkCommandBuffer commands)
{
   if (step == Step::Reactive || step == Step::Transparency)
   {
      static const std::vector<uint8_t> FULL(640 * 360, 255);
      const auto mask = Database::GetTexture(device, "sr_test_mask"_h, {.width = 640, .height = 360, .format = VK_FORMAT_R8_UNORM, .data = std::as_bytes(std::span(FULL))});
      if (Expect(mask.has_value(), "the mask"))
         Database::TagResource(commands, step == Step::Reactive ? Database::Sr::REACTIVE : Database::Sr::TRANSPARENCY, *mask);
   }
   if (step == Step::Format)
   {
      const auto mask = Database::GetTexture(device, "sr_test_format"_h, {.width = 640, .height = 360, .format = VK_FORMAT_R16G16_UNORM});
      if (Expect(mask.has_value(), "the mask of another format"))
         Database::TagResource(commands, Database::Sr::TRANSPARENCY, *mask);
   }
   if (step == Step::Nested)
   {
      // Their second mips are the right ones
      const auto tag = [&]<typename T>(uint64_t entry, uint64_t texture, Math::uint2 size, VkFormat format, T wrong, T right) {
         std::vector<T> texels(size_t(size.x) * size.y * 4, wrong);
         texels.resize(texels.size() + size_t(size.x) * size.y, right);
         auto image = Database::GetTexture(device, texture, {.width = size.x * 2, .height = size.y * 2, .mips = 2, .format = format, .data = std::as_bytes(std::span(texels))});
         if (!Expect(image.has_value(), "a texture with mips"))
            return;
         image->range.baseMipLevel = 1;
         image->range.levelCount = 1;
         Database::TagResource(commands, entry, *image);
      };
      tag(Database::Sr::TRANSPARENCY, "sr_test_mip_mask"_h, {640, 360}, VK_FORMAT_R8_UNORM, uint8_t(0), uint8_t(255));
      tag(Database::Sr::REACTIVE, "sr_test_mip_reactive"_h, {640, 360}, VK_FORMAT_R8_UNORM, uint8_t(255), uint8_t(0));
      tag(Database::Sr::EXPOSURE, "sr_test_mip_exposure"_h, {1, 1}, VK_FORMAT_R32_SFLOAT, EXPOSURES[1], EXPOSURES[0]);
   }
   SR::DrawOverrides overrides;
   if (step == Step::Sharpened)
      overrides.user_sharpness = 1.f;
   if (step == Step::PreExposure)
      overrides.pre_exposure = PRE_EXPOSURE;
   if (step == Step::Srgb)
      overrides.pre_exposure = SRGB_PRE_EXPOSURE;
   if (step == Step::AutoExposure)
      overrides.auto_exposure = true;
   overrides.ignores_alpha = step == Step::Release;
   if (step == Step::Region)
      overrides.output_size = Math::uint2{960, 540};
   return overrides;
}

SR::Type small_drawer = SR::Type::None; // Who drew an output below the render resolution in the helper, once DLSS was refused for it

thread_local bool is_drawing = false; // Super resolution, in the game's thread
PFN_vkCreateComputePipelines create_pipelines = nullptr;

// Luma's own passes: a driver can take a few 100 ms for one, which a draw must not wait for
VkResult VKAPI_CALL CreatePipelines(VkDevice owner, VkPipelineCache cache, uint32_t count, const VkComputePipelineCreateInfo* infos, const VkAllocationCallbacks* allocator, VkPipeline* pipelines)
{
   Expect(!is_drawing, "a draw makes a pipeline: the frame waits for the driver");
   return create_pipelines(owner, cache, count, infos, allocator, pipelines);
}

// Images super resolution can't use: the draw stays the game's, and the log says why once
void TryRefusals(DeviceData& data, VkCommandBuffer commands, const Image& color, const Image& output)
{
   const auto volume = Database::GetTexture(device, "sr_test_volume"_h, {.width = 8, .height = 8, .depth = 8, .format = VK_FORMAT_R16G16B16A16_SFLOAT});
   const auto small_output = Database::GetTexture(device, "sr_test_small"_h, 64, 64, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT);
   if (!Expect(volume && small_output, "the textures of the refusals"))
      return;
   Database::TagResource(commands, Database::Sr::COLOR, *volume);
   Expect(!SR::Draw(commands), "a color in 3D");
   Database::TagResource(commands, Database::Sr::COLOR, color);
   Database::TagResource(commands, Database::Sr::OUTPUT, *small_output);
   Expect(!SR::Draw(commands), "an output that is too small");
   Database::TagResource(commands, Database::Sr::OUTPUT, Database::FindResource(device, Database::Scene::DEPTH));
   Expect(!SR::Draw(commands, {.output_size = Math::uint2{640, 360}}), "an output that can't be written");
   Database::TagResource(commands, Database::Sr::OUTPUT, output);
   // Only the two that say so themselves. Also with none active: once Luma TAA has refused, as the choice or in the picked DLSS's place, the helper's own answer
   // can still come, and only another draw like it passes that on.
   const SR::Type active = SR::GetActiveType(device);
   const SR::Provider picked = SR::GetProvider();
   const bool is_answer_due = active == SR::Type::None && (picked == SR::Provider::Dlss || (HAS_HELPER && picked == SR::Provider::LumaTaa));
   if (active == SR::Type::Dlss || active == SR::Type::LumaTaa || is_answer_due)
   {
      // Once the helper has said no, another provider that it prepared for that size may draw it
      const bool drew = SR::Draw(commands, {.output_size = Math::uint2{320, 180}});
      const SR::Type drawer = SR::GetActiveType(device);
      Expect(!drew || (HAS_HELPER && drawer != SR::Type::Dlss && drawer != SR::Type::LumaTaa), "an output below the render resolution");
      if (drew)
         small_drawer = drawer;
   }
   if (SR::GetActiveType(device) == SR::Type::LumaTaa)
   {
      data.SetRenderRange(RenderSizeRange{{640, 360}, {640, 360}});
      Expect(!SR::Draw(commands, {.render_size = Math::uint2{320, 180}}), "a render resolution outside the range");
      data.SetRenderRange(std::nullopt);
   }
   Expect(!SR::Draw(commands, {.output_size = Math::uint2{16, 16}}), "an output below the provider's size");
}

DrawResult OnTaa(const Game::Vulkan::Call& call)
{
   const VkCommandBuffer commands = call.command_buffer;
   const bool dispatches = step == Step::Compute;
   const Image color = Database::TagBoundImage(commands, dispatches ? ShaderStage::Compute : ShaderStage::Pixel, 0, 0, Database::Sr::COLOR);
   const Image output = dispatches ? Database::TagBoundImage(commands, ShaderStage::Compute, 0, 2, Database::Sr::OUTPUT) : Database::TagBoundTarget(commands, 0, Database::Sr::OUTPUT);
   if (!Expect(color && output, "the TAA's images"))
      return DrawResult::None;
   // As a view that shaders read, which has no stencil
   Image depth = Database::FindResource(device, Database::Scene::DEPTH);
   depth.range.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
   if (dispatches)
   {
      // They were tagged in the scene's pass, on another command buffer: where that left them
      depth.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
      Image motion = Database::FindResource(device, Database::Scene::MOTION_VECTORS);
      motion.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      Database::TagResource(commands, Database::Scene::MOTION_VECTORS, motion);
   }
   Database::TagResource(commands, Database::Scene::DEPTH, depth);
   if (step != Step::NoExposure)
   {
      const bool other = step == Step::OtherExposure;
      const auto exposure = Database::GetTexture(device, other ? "sr_test_other_exposure"_h : "sr_test_exposure"_h,
         {.width = 1, .height = 1, .format = VK_FORMAT_R32_SFLOAT, .data = std::as_bytes(std::span(&EXPOSURES[other], 1))});
      if (Expect(exposure.has_value(), "the exposure"))
         Database::TagResource(commands, Database::Sr::EXPOSURE, *exposure);
   }
   if (step == Step::Shared)
   {
      Database::TagResource(commands, Database::Sr::REACTIVE, output);
      Database::TagResource(commands, Database::Sr::TRANSPARENCY, color);
   }
   if (dispatches)
   {
      Database::TagResource(commands, Database::Sr::OUTPUT, color);
      Expect(!SR::Draw(commands, {.output_size = Math::uint2{640, 360}}), "a color target as the output of a queue without graphics");
      Database::TagResource(commands, Database::Sr::OUTPUT, output);
   }
   const bool can_draw = step != Step::Refusals && step != Step::Query && SR::GetActiveType(device) != SR::Type::None;
   if (step == Step::Refusals)
      TryRefusals(*call.device_data, commands, color, output);
   if (step == Step::Upscale && can_draw)
   {
      // It's only marked as lost: the next draw is upscaled again
      const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
      dispatch->is_lost = true;
      Expect(!SR::Draw(commands), "a draw on a lost device");
      dispatch->is_lost = false;
   }
   const SR::DrawOverrides overrides = GetOverrides(commands);
   is_drawing = HAS_HELPER; // The Vulkan upscalers make their own
   const bool drew = step != Step::Refusals && SR::Draw(commands, overrides);
   is_drawing = false;
   (drew ? upscaled : refused)++;
   const bool can_refuse = HasVariable("LUMA_TEST_REFUSING") || (step == Step::Format && !HAS_HELPER && SR::GetTypeName(SR::GetActiveType(device)).starts_with("FSR"));
   if (!drew && can_draw && can_refuse)
      lost++;
   else
      Expect(drew == can_draw, drew ? "a draw that had to stay the game's" : "a draw that had to be upscaled");
   return drew ? DrawResult::Replaced : DrawResult::None;
}
} // namespace

extern "C" __declspec(dllexport) bool LumaSrTestReady()
{
   // Every provider was asked once
   const SR::RuntimeInfo info = SR::GetRuntimeInfo();
   constexpr std::array SHADERS = {
      "Copy_VS"_h, "Copy_PS"_h, "Copy_CS"_h, "LumaTAA_Low"_h, "LumaTAA_Medium"_h, "LumaTAA_High"_h, "LumaTAA_LowUpscale"_h, "LumaTAA_MediumUpscale"_h, "LumaTAA_HighUpscale"_h,
      "LumaTAA_LowDynamic"_h, "LumaTAA_MediumDynamic"_h, "LumaTAA_HighDynamic"_h};
   if (HAS_HELPER && !std::ranges::all_of(std::array{"SRBridgeSeed_CS"_h, "CopyDepth_CS"_h}, [](uint64_t shader) { return device && Database::HasShader(device, shader); }))
      return false;
   const bool has_luma_taa = info.backends[size_t(SR::Type::LumaTaa)].supported;
   if (!device || !std::ranges::all_of(std::span(SHADERS).first(has_luma_taa ? SHADERS.size() : 3), [](uint64_t shader) { return Database::HasShader(device, shader); }) ||
      !info.backends[size_t(SR::Type::Dlss)].initialized)
      return false;
   if (!has_luma_taa)
      return is_ready = true;
   // The draws must not find one that a worker still makes: the game's own frame would be in the history
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   const auto count_pipelines = [&](uint32_t quality) {
      return std::ranges::count_if(SR::LumaTaa::GetShaderHashes(quality), [&](uint64_t shader) { return Draw::Vulkan::PreparePipeline(*dispatch, shader, true); });
   };
   // Core asks for none without a provider
   static bool asked = false;
   if (!std::exchange(asked, true))
   {
      create_pipelines = std::exchange(dispatch->functions.CreateComputePipelines, &CreatePipelines);
      Expect(count_pipelines(0) + count_pipelines(1) + count_pipelines(2) == 0, "pipelines are there at once: the frame has waited for the driver, or they were made while no provider is chosen");
   }
   is_ready = count_pipelines(0) + count_pipelines(1) + count_pipelines(2) == 9;
   return is_ready;
}

extern "C" __declspec(dllexport) void LumaSrTestStep(int value, int part)
{
   static int last_part = -1;
   const bool repeats = part == std::exchange(last_part, part) && step == Step(value); // The app counts from here again
   step = Step(value);
   scenes = upscaled = refused = lost = 0;
   fsr_refusals = GetFsrRefusals();
   // NVIDIA's guide: J and K read the exposure, the others always make their own, and differ a little after a reset
   Settings::Set(SR::Keys::SR_DLSS_PRESET, (step >= Step::Cut && step <= Step::NoExposure) || step == Step::PlainDepth || step == Step::Nested ? 4 : (step == Step::Dynamic ? dynamic.preset : 0));
   using enum SR::Provider;
   if (!chosen)
      ReadChosen();
   // FSR 4's own run also goes through its models, the last one of which only AMD's cards have
   const bool switches_models = step == Step::Switch && *chosen == Fsr4;
   const std::array switched = switches_models ? std::array{None, Dlss, Fsr4, Fsr4, Fsr4, Fsr3, Fsr4, *chosen} : std::array{None, Dlss, XeSS, LumaTaa, Fsr4, Fsr3, None, *chosen};
   constexpr std::array MODELS = {0, 0, 2, 3, 4, 0, 1};
   const size_t index = size_t(part) % switched.size();
   Settings::Set(SR::Keys::SR_FSR4_MODEL, switches_models && index < MODELS.size() ? MODELS[index] : fsr4_model);
   // The app presents RELEASE_FRAMES and more in the parts 0 and 2, and less in 1
   static SR::Type own = SR::Type::None;
   if (step == Step::Release && !repeats)
   {
      const bool has_textures = HasLumaTaaTextures();
      if (part == 0)
         own = SR::GetActiveType(device);
      else if (part == 1)
      {
         Expect(has_textures == (own != SR::Type::None && own != SR::Type::LumaTaa), "Luma TAA's textures after a while with another provider, or with itself");
         Expect(!HasTextures("SR output"), "the output's stand-in after a while without use");
      }
      else
         Expect(has_textures == (own != SR::Type::None), "Luma TAA's textures right after the switch");
   }
   char quality[4] = {};
   if (GetEnvironmentVariableA("LUMA_TEST_QUALITY", quality, DWORD(std::size(quality))) != 0)
      Settings::Set(SR::Keys::SR_LUMA_TAA_QUALITY, std::atoi(quality));
   Settings::Set(Settings::Core::ENABLED, step != Step::Off);
   SR::Provider provider = step == Step::Switch ? switched[index] : *chosen;
   if (step == Step::None || !is_ready)
      provider = None;
   else if (step == Step::Release && part == 0)
      provider = own == SR::Type::LumaTaa ? None : LumaTaa;
   else if (step == Step::Refusals && HAS_HELPER && chosen == Auto && SR::GetRuntimeInfo().backends[size_t(SR::Type::Dlss)].supported)
      provider = Dlss; // Auto goes on to others while the helper still owes DLSS's refusal
   Settings::Set(SR::Keys::SR_PROVIDER, int32_t(provider));
}

// The card says that it hasn't the feature, which the device is then made without. Before the device.
extern "C" __declspec(dllexport) void LumaSrTestHideSeparateLayouts(VkInstance instance)
{
   static PFN_vkGetPhysicalDeviceFeatures2 driver = nullptr;
   Hooks::Vulkan::InstanceDispatch& dispatch = *Hooks::Vulkan::FindInstance(instance);
   driver = dispatch.get_physical_device_features2;
   dispatch.get_physical_device_features2 = [](VkPhysicalDevice physical_device, VkPhysicalDeviceFeatures2* features) {
      driver(physical_device, features);
      for (auto* structure = static_cast<VkBaseOutStructure*>(features->pNext); structure; structure = structure->pNext)
      {
         if (structure->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SEPARATE_DEPTH_STENCIL_LAYOUTS_FEATURES)
            reinterpret_cast<VkPhysicalDeviceSeparateDepthStencilLayoutsFeatures*>(structure)->separateDepthStencilLayouts = VK_FALSE;
         else if (structure->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES)
            reinterpret_cast<VkPhysicalDeviceVulkan12Features*>(structure)->separateDepthStencilLayouts = VK_FALSE;
      }
   };
}

// Another than the run's, for the next step
extern "C" __declspec(dllexport) void LumaSrTestChoose(const char* provider, int model)
{
   chosen = std::string_view(provider) == "None" ? SR::Provider::None : FindProvider(provider);
   fsr4_model = model;
}

// The next Step::Dynamic
extern "C" __declspec(dllexport) void LumaSrTestDynamic(uint32_t max_width, uint32_t max_height, int preset)
{
   dynamic = {.max = {max_width, max_height}, .preset = preset};
}

// How the frame's samples are moved (the image moves the other way), and its render resolution
extern "C" __declspec(dllexport) void LumaSrTestFrame(float jitter_x, float jitter_y, bool cut, uint32_t width, uint32_t height)
{
   frame = {.jitter = {-jitter_x, -jitter_y}, .reset = cut, .render_size = {width, height}};
}

// The one that works now. Another than the user's choice where that refused.
extern "C" __declspec(dllexport) const char* LumaSrTestProvider()
{
   return SR::GetTypeName(SR::GetActiveType(device)).data();
}

// Whether another provider draws until the 64 bit helper has the chosen one prepared for the step
extern "C" __declspec(dllexport) bool LumaSrTestPreparing()
{
   const SR::RuntimeInfo info = SR::GetRuntimeInfo();
   const SR::Type wanted = SR::GetWantedType(info.provider, info.backends);
   // None is wanted while all refuse, but the helper may still owe its own refusal
   if (step == Step::Refusals && std::ranges::any_of(info.backends, &SR::Capabilities::preparing))
      return true;
   return step != Step::Off && step != Step::Query && wanted != SR::Type::None && !info.backends[size_t(wanted)].prepared;
}

// Why DLSS isn't there, or that it's being prepared
extern "C" __declspec(dllexport) const char* LumaSrTestStatus()
{
   static std::string status;
   const SR::RuntimeInfo info = SR::GetRuntimeInfo();
   status = info.backends[size_t(SR::Type::Dlss)].refusal;
   if (status.empty())
      status = SR::GetPreparationStatus(info);
   return status.c_str();
}

// What was wrong in the step, a line each, when `provider` is the one that works. Valid until the next call.
extern "C" __declspec(dllexport) const char* LumaSrTestErrors(const char* provider)
{
   const bool upscales = std::string_view(provider) != "None";
   const bool refuses = step == Step::Refusals || step == Step::Query || (step == Step::Format && !HAS_HELPER && std::string_view(provider).starts_with("FSR"));
   const bool own = !upscales || step == Step::Off || step == Step::None || refuses;
   // The next provider takes the mask that FSR can't
   const bool moves_on = step == Step::Format && refuses;
   Expect(step == Step::Off ? scenes == 0 : scenes > 0 && scenes == upscaled + refused, std::format("{} scenes, {} upscaled, {} not", scenes, upscaled, refused));
   Expect((own && !moves_on) || upscaled > 0, std::format("{} draws upscaled, {} not", upscaled, refused));
   const SR::Type active = SR::GetActiveType(device);
   // The helper prepares nothing while Luma is off
   const bool stands_in = HAS_HELPER && ((step == Step::Off && active == SR::Type::LumaTaa) || (step == Step::Refusals && active != SR::Type::None && active == small_drawer));
   Expect(stands_in || SR::GetTypeName(active) == (moves_on ? SR::GetTypeName(SR::GetAutoProvider(SR::GetRuntimeInfo().backends)) : (step == Step::None || refuses ? "None" : provider)), std::format("{} is active", SR::GetTypeName(active)));
   Expect(SR::IsActive() == (active != SR::Type::None), "super resolution says that it's active, or that it isn't");
   const std::string refusal = SR::GetRefusal(SR::GetRuntimeInfo());
   Expect(refusal.empty() != (upscales && (refuses || (HasVariable("LUMA_TEST_REFUSING") && active != SR::Type::None && active != SR::Type::Fsr3))), std::format("the reason \"{}\"", refusal));
   Expect(step != Step::Format || !refuses || refusal.contains("FSR doesn't have the format of the transparency mask"), std::format("the format's reason \"{}\"", refusal));
   // As many as are tried in a row
   Expect(lost <= 3 && GetFsrRefusals() - fsr_refusals <= 3, std::format("{} draws lost, FSR refused {}", lost, GetFsrRefusals() - fsr_refusals));
   Expect(step != Step::Release || HasLumaTaaTextures() == (active == SR::Type::LumaTaa), "Luma TAA's textures long after the switch");
   Expect(step != Step::Release || !HasTextures("SR output"), "a stand-in for an output that every provider can write");
   if (!own)
   {
      const SR::RuntimeInfo info = SR::GetRuntimeInfo();
      const uint32_t width = step == Step::Quality || step == Step::Native || step == Step::Region ? 960 : 1280;
      Expect(info.settings.output_width == width && info.settings.render_width == (step == Step::Native ? 960u : 640u) && info.settings.hdr &&
            info.settings.auto_exposure == (step == Step::AutoExposure) && info.settings.dynamic_resolution == (step == Step::Dynamic),
         std::format("the provider made for {} to {}", info.settings.render_width, info.settings.output_width));
      Expect(info.last_draw.render_width == frame.render_size.x && info.last_draw.render_height == frame.render_size.y, std::format("a draw from {}x{}", info.last_draw.render_width, info.last_draw.render_height));
      Expect(info.jitter_phases == SR::GetJitterPhases(device) && info.jitter_phases >= (step == Step::Native ? 8 : (width == 960 ? 18 : 32)), std::format("{} jitter phases", info.jitter_phases));
   }
   static std::string result;
   result = std::exchange(errors, {});
   return result.c_str();
}

void Luma::Game::Init()
{
   SetInfo(Info{.name = "Vulkan SR test", .version = "1.0", .description = "The module of Luma's Vulkan super resolution test.", .state = DevelopmentState::Finished});
   // The device as the game asks for it, without what the upscalers need, and a module that doesn't have Luma TAA either
   const bool no_providers = HasVariable("LUMA_TEST_NO_EXTENSIONS");
   SetOptions(Options{
      .resource_pool = {.idle_evict_frames = RELEASE_FRAMES},
      .sr = {.enable = true, .hdr = true, .inverted_depth = true, .luma_taa = !no_providers},
      .notifications = {.silent_asserts = true},
      .supported_apis = {Api::Vulkan},
   });
   if (no_providers || HasVariable("LUMA_TEST_GAME_DEVICE"))
      Hooks::Vulkan::SetRequirementOptions({});
   Database::RegisterRuntimeTexture("sr_test_volume");
   Database::RegisterRuntimeTexture("sr_test_small");
   Database::RegisterRuntimeTexture("sr_test_exposure");
   Database::RegisterRuntimeTexture("sr_test_mask");
   Database::RegisterRuntimeTexture("sr_test_format");
   Database::RegisterRuntimeTexture("sr_test_mip_mask");
   Database::RegisterRuntimeTexture("sr_test_mip_reactive");
   Database::RegisterRuntimeTexture("sr_test_mip_exposure");
   Database::RegisterRuntimeTexture("sr_test_other_exposure");
   SetEvents(Events{.on_init_device = [](DeviceData& data) { device = std::get<VkDevice>(data.device); }});
   scene_hash = {HashFile(L"ScenePS.spv")};
   taa_hash = {HashFile(L"TaaPS.spv")};
   compute_taa_hash = {HashFile(L"TaaCS.spv")};
   SetEvents(Vulkan::Events{.on_shader_draw = {{scene_hash, &OnScene}, {taa_hash, &OnTaa}, {compute_taa_hash, &OnTaa}}});
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
