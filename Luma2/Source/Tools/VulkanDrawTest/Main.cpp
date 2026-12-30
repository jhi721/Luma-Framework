#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <typeinfo>
#include <utility>
#include <vector>

#include <imgui.h>

#include "Luma.hpp"
#include "Effects.hpp"
#include "FrameGenerationScene.hpp"
#include "Live.hpp"
#include "Motion.hpp"
#include "OverlayControl.hpp"
#include "Passes.hpp"
#include "Readback.hpp"
#include "Splits.hpp"
#include "Steps.hpp"
#include "TracedFrame.hpp"
#include "Tracking.hpp"
#include "Variants.hpp"
#include "Display/DisplayComposition.hpp"
#include "Effects/FrameGeneration/FrameGenerationKeys.hpp"
#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Compatibility/ReShade/Vulkan/VulkanReShade.hpp"
#include "Effects/LowLatency/LowLatencyKeys.hpp"
#include "Effects/LowLatency/LowLatencyModule.hpp"
#include "Effects/SuperResolution/D3D11/D3D11Dlss.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanSuperResolution.hpp"
#include "Game/GameRegistry.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/InputHooks.hpp"
#include "Hooks/ThirdPartyModules.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Hooks/Vulkan/VulkanFeatureHooks.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Notifications/NotificationsModule.hpp"
#include "Resources/ResourceAllocator.hpp"
#include "Resources/ResourceKeys.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#include "Resources/Vulkan/VulkanSamplers.hpp"
#include "Resources/Vulkan/VulkanUpgradesState.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Settings/SettingsStorage.hpp"
#include "Shaders/ShaderKeys.hpp"
#include "Shaders/ShaderOutputClamp.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Shaders/Vulkan/VulkanVariants.hpp"
#include "System/JobQueue.hpp"
#include "System/Modules.hpp"
#include "System/MonitorDisplay.hpp"
#include "System/Vulkan/VulkanAdapter.hpp"
#include "Trace/DebugDraw.hpp"
#include "Trace/FrameCapture.hpp"
#include "Trace/ResourceReadback.hpp"
#include "Trace/RuntimeStatus.hpp"
#include "Tracking/Vulkan/VulkanPasses.hpp"
#include "UI/Overlay.hpp"
#include "UI/UIKeys.hpp"
#include "Validation/Vulkan/VulkanValidation.hpp"

// A Luma for the test's app (VulkanDrawTest.cpp), which picks the next frame's step and compares its images with what the step must change
using namespace Luma;
using Game::DrawResult;
using Resources::Database::Tag;
using Resources::Database::Vulkan::Image;
using Resources::Database::Vulkan::TextureDesc;
namespace Database = Resources::Database;

namespace {
constexpr uint32_t SIZE = 64;
constexpr uint32_t SOURCE_MIPS = 9; // Of the app's source image, cleared in its first frame
constexpr VkFormat FORMAT = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr std::array<float, 4> PASS_COLOR = {0.5f, 0.25f, 0.125f, 1.f};
constexpr std::array<float, 4> TEST_COMPOSITION = {0.5f, 0.25f, 0.75f, 1.f};
constexpr std::array<std::string_view, 30> TEXTURES = {"test_rt", "test_rt_2", "test_uav", "test_never", "test_copy", "test_reference", "test_sized", "test_copied",
   "test_scaled", "test_rgba", "test_alpha", "test_mips", "test_karis_source", "test_karis", "test_lut_source", "test_lut", "test_async", "test_threads", "test_kept",
   "test_upload", "test_upload_graphics", "test_upload_compute", "test_upload_beside", "test_upload_large", "test_upload_shared", "test_upload_later", "test_original",
   "test_replacing", "test_replacing_uav", "test_steps"};

// The hashes of the app's shaders, static as Game::Vulkan::ShaderDraw needs them. Zero: another app's (DXVK's), whose every call gets passes.
std::array<uint32_t, 1> hooked_hash, fill_hash, subpass_hash, kept_hash, secondary_hash, replaced_hash;
bool follows_copies = false; // HasVulkanDrawCallbacks of a module that only has on_copy: passes can run in it
std::array<uint32_t, std::size(PATCHED_SHADERS)> patched_hashes;

std::mutex mutex; // Of `errors`
std::string errors;
Step step = Step::Off;
std::atomic<uint32_t> hooked_calls = 0, indirect_calls = 0, thread_textures = 0; // Of all the recording threads
uint32_t fill_calls = 0, async_calls = 0, refused_calls = 0, kept_calls = 0, variant_calls = 0, presents = 0;
std::atomic<int> referenced = 0; // Objects given to Database::Vulkan::Reference and still alive
VkDevice device = VK_NULL_HANDLE;
Microsoft::WRL::ComPtr<ID3D11Device> d3d11_device;
bool tags_frame_generation = true;
Scene::Jitter scene_jitter;
VkBuffer scene = VK_NULL_HANDLE; // Of FrameGenerationTest.cpp's, for its images (FrameGenerationScene.hpp). Null: flat ones.
bool upscales = false; // The last frame, with `tags_frame_generation`
std::vector<VkSwapchainKHR> swapchains; // Alive, as the events tell
uint32_t asked_images = 0, post_presents = 0;
SwapchainEdit swapchain_edit = SwapchainEdit::None;
bool async_patched = false; // A draw ran with what PatchAsync made

// What the command events are told of a frame, each its own count. Several threads record.
enum class Told : uint8_t
{
   Submits,
   Executes,
   Copies,
   Clears,
   Barriers,
   Sets,
   Pushes,
   VertexBuffers,
   IndexBuffers,
   Viewports,
   Scissors,
   BegunPasses,
   EndedPasses,
   Count,
};
std::array<std::atomic<uint32_t>, size_t(Told::Count)> told;
std::array<uint32_t, size_t(Told::Count)> idle_told = {}; // Step::Idle's
std::set<std::pair<size_t, uint64_t>> alive; // By type: Images, views and buffers, as the events tell. With `mutex`.
std::atomic<uint32_t> edited_images = 0, created_images = 0, created_buffers = 0, bound_buffers = 0, mapped_buffers = 0, unmapped_buffers = 0, samplers = 0;

bool Expect(bool condition, std::string_view what)
{
   if (!condition)
   {
      const std::lock_guard lock(mutex);
      errors += std::format("{}\n", what);
   }
   return condition;
}

uint32_t HashFile(const wchar_t* name)
{
   std::ifstream file(System::Modules::GetPath(nullptr).parent_path() / name, std::ios::binary);
   const std::vector<char> code((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
   return code.empty() ? 0 : Utils::Hash::CRC32({reinterpret_cast<const uint8_t*>(code.data()), code.size()});
}

std::span<const std::byte> GetBytes(const auto& values) { return std::as_bytes(std::span(values)); }

Image Get(uint64_t name, VkImageUsageFlags usage)
{
   const auto texture = Database::GetTexture(device, name, SIZE, SIZE, FORMAT, usage);
   Expect(texture && texture->image && texture->view && texture->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, "GetTexture");
   return texture ? Image(*texture) : Image{};
}

#if DEVELOPMENT
// A game's "MV Debug View": the fullscreen pass's second target, its first one as a mask, and a mask that no frame makes
int32_t mv_debug_view = Trace::DebugDraw::MV_VIEW_OFF;
constexpr std::array<std::string_view, 4> MV_VIEW_LABELS = {"Off", "Motion Vectors", "Reactive Mask", "Missing Mask"};

// What replaces the hooked draw in Step::Last: a pass on a target of Luma's, or one that has none
enum class Replacing : int32_t
{
   Nothing,
   Fullscreen,
   Compute,
};
int32_t replacing = int32_t(Replacing::Nothing);
constexpr std::array<std::string_view, 3> REPLACING_LABELS = {"Nothing", "Fullscreen", "Compute"};
const Settings::Setting TEST_SETTINGS[] = {
   {
      .key = "mv_debug_view",
      .label = "MV Debug View",
      .category = "Test",
      .visibility = Settings::Visibility::Development,
      .default_value = Trace::DebugDraw::MV_VIEW_OFF,
      .enum_labels = MV_VIEW_LABELS,
      .source = Settings::Sources::Binding{&mv_debug_view},
   },
   {
      .key = "test_replacing",
      .label = "Replace the Hooked Draw",
      .category = "Test",
      .visibility = Settings::Visibility::Development,
      .default_value = int32_t(Replacing::Nothing),
      .enum_labels = REPLACING_LABELS,
      .source = Settings::Sources::Binding{&replacing},
   },
};

void ShowDebugView()
{
   using Trace::DebugDraw::PassTarget;
   const int32_t mode = mv_debug_view;
   const bool made = mode == Trace::DebugDraw::MV_VIEW_MOTION_VECTORS || mode == Trace::DebugDraw::MV_VIEW_FIRST_MASK;
   Trace::DebugDraw::ShowMvView(mode,
      made ? std::optional(PassTarget{.luma_pass = "DrawTest fullscreen", .slot = mode == Trace::DebugDraw::MV_VIEW_MOTION_VECTORS ? 1u : 0u}) : std::nullopt);
}
#endif

// The fullscreen pass writes color + 0.25 and twice that, the compute one color + the source + what the first wrote
void DrawPasses(VkCommandBuffer commands, const Image& source)
{
#if DEVELOPMENT
   ShowDebugView();
#endif
   Expect(Draw::Vulkan::DrawFullscreen(commands,
             {.name = "DrawTest fullscreen",
                .vertex_shader = "Copy_VS"_h,
                .pixel_shader = "DrawTest_PS"_h,
                .custom = {.custom_data_3 = 0.25f},
                .inputs = {.constants = GetBytes(PASS_COLOR)},
                .target = Get("test_rt"_h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT),
                .second_target = Get("test_rt_2"_h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT),
                .expected_generation = step == Step::Threads ? std::nullopt : Database::GetGeneration(device)}), // The other threads' new textures change it
      "DrawFullscreen");
   Expect(Draw::Vulkan::DispatchCompute(commands,
             {.name = "DrawTest compute",
                .shader = "DrawTest_CS"_h,
                .inputs = {.sources = {&source, 1}, .constants = GetBytes(PASS_COLOR)},
                .outputs = {Get("test_uav"_h, VK_IMAGE_USAGE_STORAGE_BIT)},
                .groups = {SIZE / 8, SIZE / 8, 1}}),
      "DispatchCompute");
}

#if DEVELOPMENT
// Each writes a color of its own: PASS_COLOR, and that with the first target's
DrawResult ReplaceDraw(VkCommandBuffer commands)
{
   if (replacing == int32_t(Replacing::Fullscreen))
      Expect(Draw::Vulkan::DrawFullscreen(commands,
                {.name = "DrawTest replacing",
                   .vertex_shader = "Copy_VS"_h,
                   .pixel_shader = "DrawTest_PS"_h,
                   .inputs = {.constants = GetBytes(PASS_COLOR)},
                   .target = Get("test_replacing"_h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)}),
         "a pass that replaces the draw");
   else
      Expect(Draw::Vulkan::DispatchCompute(commands,
                {.name = "DrawTest replacing",
                   .shader = "DrawTest_CS"_h,
                   .inputs = {.constants = GetBytes(PASS_COLOR)},
                   .outputs = {Get("test_replacing_uav"_h, VK_IMAGE_USAGE_STORAGE_BIT)},
                   .groups = {SIZE / 8, SIZE / 8, 1}}),
         "a dispatch that replaces the draw");
   return DrawResult::Replaced;
}
#endif

void CheckHookedDraw(const Game::Vulkan::Call& call)
{
   const VkCommandBuffer commands = call.command_buffer;
   Expect(call.device == device && call.pipeline && call.in_render_pass && !call.dispatch && call.hashes[size_t(ShaderStage::Pixel)] == hooked_hash[0], "the hooked draw's call");
   Expect(call.draw && call.draw->indexed && !call.draw->indirect && call.draw->vertex_or_index_count == 6 && call.draw->instance_count == 1, "the hooked draw's arguments");
   std::array<float, 8> pushed = {};
   const std::span<const std::byte> constants = Database::Vulkan::GetPushConstants(commands);
   if (Expect(constants.size() >= sizeof(pushed), "the push constants' size"))
      std::memcpy(pushed.data(), constants.data(), sizeof(pushed));
   Expect(pushed == std::array{0.25f, 0.25f, 0.515625f, 0.5f, 1.f, 0.5f, 0.25f, 0.f}, "the push constants, of two pushes");
   std::array<float, 4> color = {};
   Expect(Database::Vulkan::ReadBoundCBuffer(commands, ShaderStage::Pixel, 0, 0, std::as_writable_bytes(std::span(color))) && color == std::array{0.125f, 0.25f, 0.5f, 1.f},
      "the cbuffer at its dynamic offset");
   const Database::Vulkan::Buffer buffer = Database::Vulkan::FindBoundBuffer(commands, ShaderStage::Pixel, 0, 0);
   Expect(buffer.buffer && buffer.offset == 256 && buffer.size == 16, "the bound buffer");
   const Image source = Database::Vulkan::FindBoundImage(commands, ShaderStage::Pixel, 1, 1);
   Expect(source && source.view && source.extent.width == 256 && source.format == FORMAT && source.range.levelCount == 9 && source.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
      "the bound image");
   Expect(!Database::Vulkan::FindBoundImage(commands, ShaderStage::Pixel, 1, 9) && !Database::Vulkan::FindBoundImage(commands, ShaderStage::Pixel, 5, 0), "no image where none is bound");
   const Image target = Database::Vulkan::FindBoundTarget(commands, 0);
   Expect(target && target.extent.width == SIZE && target.format == FORMAT && target.layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, "the bound target");
   Expect(!Database::Vulkan::FindBoundTarget(commands, 1), "no second target");
   const Image depth = Database::Vulkan::FindBoundDepth(commands);
   Expect(depth && depth.format == VK_FORMAT_D32_SFLOAT_S8_UINT && depth.layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, "the bound depth");
}

void TryRefusals(VkCommandBuffer commands)
{
   const Image target = Database::Vulkan::FindBoundTarget(commands, 0);
   const Image ours = Get("test_rt"_h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
   const Image storage = Get("test_uav"_h, VK_IMAGE_USAGE_STORAGE_BIT);
   Draw::Vulkan::FullscreenPass pass = {.vertex_shader = "Copy_VS"_h, .inputs = {.constants = GetBytes(PASS_COLOR)}};
   for (uint32_t i = 0; i < 2; i++) // Each is logged once
   {
      pass.name = "DrawTest reads its target";
      pass.pixel_shader = "DrawTest_PS"_h;
      pass.target = ours;
      pass.inputs.sources = {&ours, 1};
      Expect(!Draw::Vulkan::DrawFullscreen(commands, pass), "a pass that reads its own target");
      pass.name = "DrawTest without a shader";
      pass.inputs.sources = {};
      pass.pixel_shader = "DrawTest_Missing_PS"_h;
      Expect(!Draw::Vulkan::DrawFullscreen(commands, pass) && !Database::HasShader(device, pass.pixel_shader), "a pass without its shader");
      pass.name = "DrawTest without an attachment";
      pass.pixel_shader = "DrawTest_PS"_h;
      pass.target = storage;
      Expect(!Draw::Vulkan::DrawFullscreen(commands, pass), "a target that isn't an attachment");
      pass.name = "DrawTest of another generation";
      pass.target = ours;
      pass.expected_generation = Database::GetGeneration(device).value_or(0) + 1;
      Expect(!Draw::Vulkan::DrawFullscreen(commands, pass), "a pass of another generation");
      pass.expected_generation = {};
      Expect(!Draw::Vulkan::DispatchCompute(commands, {.name = "DrawTest without outputs", .shader = "DrawTest_CS"_h, .inputs = {.constants = GetBytes(PASS_COLOR)}}),
         "a dispatch without outputs");
      Expect(!Draw::Vulkan::DispatchCompute(commands,
                {.name = "DrawTest without storage", .shader = "DrawTest_CS"_h, .inputs = {.constants = GetBytes(PASS_COLOR)}, .outputs = {ours}}),
         "an output that isn't a storage image");
      Expect(!Draw::Vulkan::Copy(commands, {}, target) && !Draw::Vulkan::Scale(commands, target, {}), "a copy without an image");
      Expect(!Database::GetTexture(device, "test_never"_h, SIZE, SIZE, VK_FORMAT_BC1_RGB_UNORM_BLOCK, VK_IMAGE_USAGE_STORAGE_BIT), "a texture the device can't have");
   }
}

void RunHelpers(VkCommandBuffer commands)
{
   constexpr uint16_t NAN_16 = 0x7E00, TWELVE = 0x4A00, TWO = 0x4000, ONE = 0x3C00, HALF = 0x3800, QUARTER = 0x3400;
   const auto make = [](uint64_t name, uint32_t size, uint32_t depth, uint32_t mips, const std::vector<uint16_t>& data) -> Image {
      const auto texture = Database::GetTexture(device, name,
         TextureDesc{.width = size,
            .height = size,
            .depth = depth,
            .mips = mips,
            .format = FORMAT,
            .usage = VK_IMAGE_USAGE_STORAGE_BIT,
            .data = GetBytes(data)});
      Expect(texture && texture->created, "a texture with initial data");
      return texture ? Image(*texture) : Image{};
   };
   // One texel isn't a number, and its alpha is over 1
   std::vector<uint16_t> broken(8 * 8 * 4, ONE);
   broken[4 * 9] = NAN_16;
   broken[4 * 9 + 3] = TWO;
   Expect(Draw::SanitizeRGBA(commands, make("test_rgba"_h, 8, 1, 1, broken)), "SanitizeRGBA");
   Expect(Draw::SanitizeAlpha(commands, make("test_alpha"_h, 8, 1, 1, broken)), "SanitizeAlpha");
   broken.resize((64 + 16 + 4 + 1) * 4);
   Expect(Draw::GenerateSanitizedMips(commands, make("test_mips"_h, 8, 1, 4, broken)), "GenerateSanitizedMips");
   std::vector<uint16_t> bright(8 * 8 * 4, ONE);
   std::fill_n(bright.begin() + 4 * 27, 3, TWELVE);
   const std::vector<uint16_t> empty(8 * 8 * 4);
   Expect(Draw::KarisAverage(commands, make("test_karis_source"_h, 8, 1, 1, bright), make("test_karis"_h, 8, 1, 1, empty)), "KarisAverage");
   // Between 0.25 and 1: the normalized one starts at 0
   constexpr std::array<uint16_t, 3> LEVELS = {QUARTER, HALF, ONE};
   std::vector<uint16_t> lut;
   for (uint32_t i = 0; i < 27; i++)
      lut.insert(lut.end(), {LEVELS[i % 3], LEVELS[i / 3 % 3], LEVELS[i / 9], HALF});
   Expect(Draw::NormalizeLUT3D(commands, make("test_lut_source"_h, 3, 3, 1, lut), make("test_lut"_h, 3, 3, 1, std::vector<uint16_t>(lut.size()))), "NormalizeLUT3D");
   const Image game = Database::Vulkan::FindBoundTarget(commands, 0);
   Expect(Draw::Copy(commands, game, Get("test_copied"_h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)), "Copy");
   const auto scaled = Database::GetTexture(device, "test_scaled"_h, SIZE / 2, SIZE / 2, FORMAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
   Expect(scaled && Draw::Vulkan::Scale(commands, game, *scaled), "Scale");
}

// Commands of the module's own, which push over the game's constants
void PushOver(VkCommandBuffer commands)
{
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   constexpr std::array<float, 8> OTHER = {0.75f, 0.75f, 0.75f, 0.75f, 0.75f, 0.75f, 0.75f, 0.75f};
   constexpr VkPushConstantRange RANGE = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(OTHER)};
   const VkPipelineLayoutCreateInfo info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1, .pPushConstantRanges = &RANGE};
   VkPipelineLayout layout = VK_NULL_HANDLE;
   if (!Expect(dispatch && dispatch->functions.CreatePipelineLayout(device, &info, nullptr, &layout) == VK_SUCCESS, "the module's layout"))
      return;
   Expect(Draw::Vulkan::LeaveRenderPass(commands), "LeaveRenderPass before the module's pushes");
   dispatch->functions.CmdPushConstants(commands, layout, RANGE.stageFlags, 0, RANGE.size, OTHER.data());
   Database::Vulkan::Reference(commands, std::shared_ptr<const VkPipelineLayout>(new VkPipelineLayout(layout), [destroy = dispatch->functions.DestroyPipelineLayout](const VkPipelineLayout* made) {
      destroy(device, *made, nullptr);
      delete made;
   }));
}

DrawResult OnHookedDraw(const Game::Vulkan::Call& call)
{
   SplitBefore(call);
   hooked_calls++;
   const VkCommandBuffer commands = call.command_buffer;
   if (call.draw && call.draw->indirect) // The second one has the same state, with nothing set in between
   {
      indirect_calls++;
      Expect(call.draw->indexed, "the indirect draw's arguments");
      if (step == Step::Query)
         Expect(Draw::Vulkan::LeaveRenderPass(commands), "LeaveRenderPass after the query");
      return DrawResult::None;
   }
   CheckHookedDraw(call);
   const Image target = Database::Vulkan::FindBoundTarget(commands, 0);
   switch (step)
   {
   case Step::Threads:
   {
      const std::vector<uint16_t> ones(8 * 8 * 4, 0x3C00);
      const auto texture = Database::GetTexture(device, "test_threads"_h, TextureDesc{.width = 8, .height = 8, .format = FORMAT, .data = GetBytes(ones)});
      Expect(texture && texture->image, "a texture asked for on several threads");
      thread_textures += texture && texture->created;
      DrawPasses(commands, target);
      break;
   }
   case Step::Pushes: PushOver(commands); break;
   case Step::Original:
   {
      DrawPasses(commands, target);
      constexpr std::array<float, 4> OTHER = {1.f, 0.5f, 0.25f, 2.f};
      const std::vector<uint16_t> halves(8 * 8 * 4, 0x3800);
      const auto texture = Database::GetTexture(device, "test_original"_h, TextureDesc{.width = 8, .height = 8, .format = FORMAT, .data = GetBytes(halves)});
      using Draw::Vulkan::BindingOverride;
      const BindingOverride changes[] = {{.binding = 0, .constants = GetBytes(OTHER)}, {.binding = 1, .image = texture ? Image(*texture) : Image{}}};
      const BindingOverride missing[] = {{.binding = 7}}, empty[] = {{.binding = 1}};
      Expect(!Draw::Vulkan::DrawOriginal(call, missing) && !Draw::Vulkan::DrawOriginal(call, empty), "the game's draw with a binding it hasn't, or no image");
      return Expect(Draw::Vulkan::DrawOriginal(call, changes), "the game's draw with other descriptors") ? DrawResult::Replaced : DrawResult::None;
   }
   case Step::Query:
      Expect(!Draw::Vulkan::LeaveRenderPass(commands), "LeaveRenderPass in an occlusion query");
      Expect(!Draw::Vulkan::DrawFullscreen(commands,
                {.name = "DrawTest in a query",
                   .vertex_shader = "Copy_VS"_h,
                   .pixel_shader = "DrawTest_PS"_h,
                   .inputs = {.constants = GetBytes(PASS_COLOR)},
                   .target = Get("test_rt_2"_h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)}),
         "a pass in an occlusion query");
      break;
   case Step::Passes:
   case Step::Last:
      DrawPasses(commands, target);
#if DEVELOPMENT
      if (step == Step::Last && replacing != int32_t(Replacing::Nothing))
         return ReplaceDraw(commands);
#endif
      break;
   case Step::After:
   {
      Draw::RunOriginal(call);
      DrawPasses(commands, target);
      // Commands of the module's own
      Expect(Draw::Vulkan::LeaveRenderPass(commands), "LeaveRenderPass");
      Image moved = target;
      Draw::Vulkan::Transition(commands, moved, VK_IMAGE_LAYOUT_GENERAL);
      Expect(moved.layout == VK_IMAGE_LAYOUT_GENERAL, "Transition");
      Draw::Vulkan::Transition(commands, moved, target.layout);
      referenced++;
      Database::Vulkan::Reference(commands, std::shared_ptr<const int>(new int(0), [](const int* object) {
         delete object;
         referenced--;
      }));
      Expect(referenced == 1, "a referenced object while its commands are recorded");
      return DrawResult::Replaced;
   }
   case Step::Skip: return DrawResult::Skip;
   case Step::Replace:
      Expect(Draw::Vulkan::DrawFullscreen(commands,
                {.name = "DrawTest in place",
                   .vertex_shader = "Copy_VS"_h,
                   .pixel_shader = "DrawTest_PS"_h,
                   .inputs = {.constants = GetBytes(PASS_COLOR)},
                   .target = target,
                   .viewport_size = {16, 16}}),
         "a pass on the game's target");
      return DrawResult::Replaced;
   case Step::Twice:
      Draw::RunOriginal(call);
      Draw::RunOriginal(call);
      return DrawResult::Replaced;
   case Step::Tags:
      Expect(bool(Database::TagBoundTarget(commands, 0, "test_copy"_h, Tag::Copy)) && Database::FindResource(device, "test_copy"_h).tagged, "a copy of the target");
      break;
   case Step::Refusals: TryRefusals(commands); break;
   case Step::Resize:
   case Step::Resized:
   {
      // Of the swapchain's width: Luma forgets it when that changes
      const Math::uint2 output = call.device_data->GetResolutions().output;
      const std::vector<float> data(size_t(output.x) * 4, 1.f);
      const TextureDesc desc = {.width = output.x, .height = 1, .format = VK_FORMAT_R32G32B32A32_SFLOAT, .data = GetBytes(data)};
      const auto texture = Database::GetTexture(device, "test_sized"_h, desc);
      Expect(texture && texture->created, "a texture made again for the new output size");
      const auto same = Database::GetTexture(device, "test_sized"_h, desc);
      Expect(same && !same->created && texture && same->image == texture->image, "the same texture while nothing changes");
      break;
   }
   case Step::Helpers: RunHelpers(commands); break;
   default: break;
   }
   return DrawResult::None;
}

// The two dispatches of the queue without graphics
DrawResult OnAsyncFill(const Game::Vulkan::Call& call)
{
   if (async_calls++ != 0)
      return DrawResult::None;
   const VkCommandBuffer commands = call.command_buffer;
   const Image source = Database::Vulkan::FindBoundImage(commands, ShaderStage::Compute, 1, 1);
   Expect(call.dispatch && !call.in_render_pass && source && source.extent.width == SIZE, "the asynchronous dispatch's call");
   // This queue uploads it, then writes its left half
   const std::vector<uint16_t> ones(size_t(SIZE) * SIZE * 4, 0x3C00);
   const auto output = Database::GetTexture(
      device, "test_async"_h, TextureDesc{.width = SIZE, .height = SIZE, .format = FORMAT, .usage = VK_IMAGE_USAGE_STORAGE_BIT, .data = GetBytes(ones)});
   Expect(output && output->created &&
         Draw::Vulkan::DispatchCompute(commands,
            {.name = "DrawTest async",
               .shader = "DrawTest_CS"_h,
               .inputs = {.sources = {&source, 1}, .constants = GetBytes(PASS_COLOR)},
               .outputs = {*output},
               .groups = {SIZE / 16, SIZE / 8, 1}}),
      "a compute pass on a queue without graphics");
   Expect(!Draw::Vulkan::DrawFullscreen(commands,
             {.name = "DrawTest without graphics",
                .vertex_shader = "Copy_VS"_h,
                .pixel_shader = "DrawTest_PS"_h,
                .inputs = {.constants = GetBytes(PASS_COLOR)},
                .target = Get("test_rt_2"_h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)}),
      "a fullscreen pass on a queue without graphics");
   return DrawResult::None;
}

DrawResult OnFill(const Game::Vulkan::Call& call)
{
   SplitBefore(call);
   if (step == Step::Async && async_calls < 2) // They come before the frame's
      return OnAsyncFill(call);
   if (fill_calls++ != 0)
   {
      Expect(call.dispatch && call.dispatch->indirect, "the indirect dispatch's arguments");
      return DrawResult::None;
   }
   const VkCommandBuffer commands = call.command_buffer;
   Expect(call.dispatch && !call.draw && !call.in_render_pass && call.dispatch->x == 4 && call.dispatch->y == 8 && call.dispatch->z == 1 &&
         call.hashes[size_t(ShaderStage::Compute)] == fill_hash[0],
      "the dispatch's call");
   const Image source = Database::Vulkan::FindBoundImage(commands, ShaderStage::Compute, 1, 1);
   const Image output = Database::Vulkan::FindBoundImage(commands, ShaderStage::Compute, 1, 3);
   Expect(source && source.extent.width == SIZE && source.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, "the dispatch's source");
   Expect(output && output.layout == VK_IMAGE_LAYOUT_GENERAL && (output.usage & VK_IMAGE_USAGE_STORAGE_BIT), "the dispatch's output");
   switch (step)
   {
   case Step::Twice:
      Draw::RunOriginal(call);
      Draw::Vulkan::LeaveRenderPass(commands); // The second one reads what the first wrote
      Draw::RunOriginal(call);
      return DrawResult::Replaced;
   case Step::Skip: return DrawResult::Skip;
   case Step::Pushes: PushOver(commands); break;
   case Step::Dispatch:
      Expect(Draw::Vulkan::DispatchCompute(commands,
                {.name = "DrawTest in place", .shader = "DrawTest_CS"_h, .inputs = {.constants = GetBytes(PASS_COLOR)}, .outputs = {output}, .groups = {4, 8, 1}}),
         "a dispatch on the game's image");
      return DrawResult::Replaced;
   case Step::Tags: Expect(Database::TagBoundImage(commands, ShaderStage::Compute, 1, 1, "test_reference"_h).image == source.image, "a reference of the source"); break;
   default: break;
   }
   return DrawResult::None;
}

// In a pass whose second subpass doesn't preserve the first's target, and in a secondary command buffer inside a pass: Luma can't leave either
DrawResult OnRefusedDraw(const Game::Vulkan::Call& call)
{
   SplitBefore(call);
   refused_calls++;
   const Image ours = Get("test_rt_2"_h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
   Expect(call.in_render_pass && !Draw::Vulkan::LeaveRenderPass(call.command_buffer), "LeaveRenderPass where it can't");
   Expect(!Draw::Vulkan::DrawFullscreen(call.command_buffer,
             {.name = "DrawTest refused", .vertex_shader = "Copy_VS"_h, .pixel_shader = "DrawTest_PS"_h, .inputs = {.constants = GetBytes(PASS_COLOR)}, .target = ours}),
      "a pass where the game's can't be left");
   return DrawResult::None;
}

// In each subpass of a pass that keeps its targets: leaving it goes through the subpasses after this one, coming back through those before
DrawResult OnKeptDraw(const Game::Vulkan::Call& call)
{
   SplitBefore(call);
   kept_calls++;
   if (step == Step::Idle)
      return DrawResult::None;
   if (step == Step::After)
      Draw::RunOriginal(call);
   const Image target = Database::Vulkan::FindBoundTarget(call.command_buffer, 0);
   Expect(call.in_render_pass && target && target.layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL && !Database::Vulkan::FindBoundTarget(call.command_buffer, 1), "a subpass's target");
   Expect(Draw::Vulkan::DrawFullscreen(call.command_buffer,
             {.name = "DrawTest kept",
                .vertex_shader = "Copy_VS"_h,
                .pixel_shader = "DrawTest_PS"_h,
                .inputs = {.sources = {&target, 1}, .constants = GetBytes(PASS_COLOR)},
                .target = Get("test_kept"_h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)}),
      "a pass in the middle of the game's subpasses");
   return step == Step::After ? DrawResult::Replaced : DrawResult::None;
}

// Only the replaced shader's draw has a variant
DrawResult OnVariantDraw(const Game::Vulkan::Call& call)
{
   const uint32_t hash = call.hashes[size_t(ShaderStage::Pixel)];
   if (std::ranges::contains(patched_hashes, hash))
   {
      async_patched |= hash == patched_hashes[ASYNC_SHADER];
      return DrawResult::None;
   }
   if (call.dispatch) // FillCS, while Check.py has it draw purple
      return DrawResult::None;
   variant_calls++;
   Expect(call.variant_stages.Has(ShaderStage::Pixel) && !call.variant_stages.Has(ShaderStage::Vertex), "the stages with a variant");
   if (step == Step::Passes)
      Expect(Draw::Vulkan::LeaveRenderPass(call.command_buffer), "LeaveRenderPass in on_variant_draw");
   return DrawResult::None;
}

// After OnVariantDraw, which left the pass
DrawResult OnReplacedDraw(const Game::Vulkan::Call& call)
{
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(call.device);
   const auto* recorded = dispatch ? Tracking::Vulkan::FindCommandBuffer(*dispatch, call.command_buffer) : nullptr;
   Expect(recorded && call.in_render_pass && recorded->state.in_pass && !recorded->state.suspended, "the pass that the variant's callback left, in the next one");
   SplitBefore(call);
   return DrawResult::None;
}

std::optional<std::vector<uint8_t>> PatchSync(ShaderStage stage, uint32_t hash, std::span<const uint8_t> code, std::span<const uint8_t> container)
{
   using Shaders::Patching::OutputClamp;
   const size_t index = size_t(std::ranges::find(patched_hashes, hash) - patched_hashes.begin());
   if (stage != ShaderStage::Pixel || hash == 0 || index == patched_hashes.size() || index == ASYNC_SHADER)
      return std::nullopt;
   Expect(code.data() == container.data() && code.size() == container.size(), "a SPIR-V module is the code and the container");
   if (index == BROKEN_SHADER)
      return std::vector<uint8_t>(code.begin(), code.begin() + 6);
   return Shaders::Patching::ClampOutput0(code, OutputClamp(index));
}

std::optional<std::vector<uint8_t>> PatchAsync(ShaderStage, uint32_t hash, std::span<const uint8_t> code, std::span<const uint8_t>)
{
   return hash != 0 && hash == patched_hashes[ASYNC_SHADER] ? Shaders::Patching::ClampOutput0(code) : std::nullopt;
}

// Over a recipe for the same shader
std::optional<std::vector<uint8_t>> PatchBeforeRecipes(ShaderStage, uint32_t hash, std::span<const uint8_t> code, std::span<const uint8_t>)
{
   static const uint32_t patched = HashFile(L"RecipesCallbackPS.spv");
   return hash == patched ? Shaders::Patching::ClampOutput0(code) : std::nullopt;
}

// Another app's calls, none of which may change
DrawResult OnAnyCall(const Game::Vulkan::Call& call)
{
   SplitBefore(call);
   DrawPasses(call.command_buffer, {});
   return DrawResult::None;
}

// One image more than the app asks for, but with SameCount
void OnCreateSwapchain(Game::SwapchainDesc& desc)
{
   Expect(desc.api == Api::Vulkan && desc.format != DXGI_FORMAT_UNKNOWN && desc.buffer_count != 0 && desc.resize == !swapchains.empty(), "what on_create_swapchain tells");
   if (swapchain_edit != SwapchainEdit::SameCount)
      desc.buffer_count++;
   asked_images = desc.buffer_count;
   if (swapchain_edit == SwapchainEdit::Tearing)
      desc.flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
   else if (swapchain_edit == SwapchainEdit::NoTearing)
      desc.flags &= ~UINT(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING);
   else if (swapchain_edit == SwapchainEdit::Windowed)
      desc.windowed = true;
   else if (swapchain_edit == SwapchainEdit::Refused)
   {
      desc.format = DXGI_FORMAT_R16G16B16A16_FLOAT;
      desc.flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
      desc.sample_count = 4;
      desc.windowed = false;
   }
}

void OnInitSwapchain(VkDevice owner, const VkSwapchainCreateInfoKHR& info, VkSwapchainKHR swapchain)
{
   Expect(owner == device && swapchain && info.minImageCount == asked_images, std::format("{} images were asked for, on_init_swapchain tells {}", asked_images, info.minImageCount));
   Expect((info.oldSwapchain != VK_NULL_HANDLE) == !swapchains.empty(), "the swapchain that is replaced");
   swapchains.push_back(swapchain);
}

void Count(Told what)
{
   told[size_t(what)]++;
}

template <typename Handle>
void OnCreated(Handle handle)
{
   const std::lock_guard lock(mutex);
   alive.emplace(typeid(Handle).hash_code(), uint64_t(handle));
}

template <typename Handle>
void OnDestroyed(VkDevice, Handle handle)
{
   std::unique_lock lock(mutex);
   const bool known = alive.erase({typeid(Handle).hash_code(), uint64_t(handle)}) == 1;
   lock.unlock();
   Expect(known, "an object is destroyed that wasn't created");
}

void SetCommandEvents(Game::Vulkan::Events& events)
{
   events.on_map = [](VkDevice, VkDeviceMemory memory, VkDeviceSize, VkDeviceSize, void* data) { mapped_buffers += memory && data; };
   events.on_submit = [](VkQueue, std::span<const VkCommandBuffer> command_buffers) {
      if (command_buffers.empty())
         return; // Only a wait
      Expect(command_buffers.size() == 1 || (step == Step::Threads && command_buffers.size() == RECORDING_THREADS), "a submit's command buffers");
      Count(Told::Submits);
   };
   events.on_execute_commands = [](VkCommandBuffer, std::span<const VkCommandBuffer> secondaries) {
      Count(Told::Executes);
      return !Expect(secondaries.size() == 1, "the secondary command buffer");
   };
   events.on_copy = [](VkCommandBuffer, const Game::Vulkan::CopyCall& call) {
      const auto* copy = std::get_if<const VkCopyImageToBufferInfo2*>(&call);
      Expect(copy && (*copy)->regionCount == 1 && (*copy)->pRegions[0].imageExtent.width != 0, "the app's copies");
      Count(Told::Copies);
      return false;
   };
   events.on_clear_image = [](VkCommandBuffer, VkImage image, VkImageLayout, const VkClearValue&, std::span<const VkImageSubresourceRange> ranges) {
      Expect(image && ranges.size() == 1, "the app's clears");
      Count(Told::Clears);
      return false;
   };
   events.on_barrier = [](VkCommandBuffer, const VkDependencyInfo& info) {
      Expect(info.imageMemoryBarrierCount + info.memoryBarrierCount == 1, "the app's barriers");
      Count(Told::Barriers);
   };
   events.on_bind_descriptor_sets = [](VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout layout, uint32_t first, std::span<const VkDescriptorSet> sets, std::span<const uint32_t> offsets) {
      Expect(layout && first == 0 && !sets.empty() && offsets.size() == 1, "the app's sets, without Luma's");
      Count(Told::Sets);
   };
   events.on_push_constants = [](VkCommandBuffer, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset, std::span<const std::byte> data) {
      Expect(layout && stages && offset == 0 && !data.empty(), "the app's push constants");
      Count(Told::Pushes);
   };
   events.on_bind_vertex_buffers = [](VkCommandBuffer, uint32_t first, std::span<const VkBuffer> buffers, std::span<const VkDeviceSize> offsets, std::span<const VkDeviceSize>,
                                      std::span<const VkDeviceSize>) {
      Expect(first == 0 && buffers.size() == 1 && offsets[0] == 64, "the app's vertex buffer");
      Count(Told::VertexBuffers);
   };
   events.on_bind_index_buffer = [](VkCommandBuffer, VkBuffer, VkDeviceSize offset, VkIndexType type) {
      Expect(offset == 128 && type == VK_INDEX_TYPE_UINT16, "the app's index buffer");
      Count(Told::IndexBuffers);
   };
   events.on_set_viewports = [](VkCommandBuffer, uint32_t first, std::span<VkViewport> viewports) {
      Expect(first == 0 && viewports.size() == 1 && viewports[0].width == 64.f, "the app's viewport");
      Count(Told::Viewports);
   };
   events.on_set_scissors = [](VkCommandBuffer commands, uint32_t first, std::span<VkRect2D> scissors) {
      thread_local bool is_own = false;
      if (!Expect(!is_own, "an event's own command is told as the game's"))
         return;
      Count(Told::Scissors);
      // The same again, through the function the app has
      static const auto SET = reinterpret_cast<PFN_vkCmdSetScissor>(Hooks::Vulkan::LookupFeatureDetour("vkCmdSetScissor"));
      if (!Expect(SET, "the hooked vkCmdSetScissor"))
         return;
      is_own = true;
      SET(commands, first, uint32_t(scissors.size()), scissors.data());
      is_own = false;
   };
   events.on_begin_render_pass = [](VkCommandBuffer, const VkRenderPassBeginInfo&, std::span<VkClearValue>) { Count(Told::BegunPasses); };
   events.on_begin_rendering = [](VkCommandBuffer, const VkRenderingInfo&, const Game::Vulkan::RenderingAttachments&) { Count(Told::BegunPasses); };
   events.on_end_pass = [](VkCommandBuffer) { Count(Told::EndedPasses); };

   // Harmless, and the app never asks for it
   events.on_create_image = [](VkDevice, VkImageCreateInfo& info) {
      Expect((info.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) == 0, "the app's image");
      info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
      edited_images++;
   };
   events.on_init_image = [](VkDevice, const VkImageCreateInfo& info, VkImage image) {
      Expect((info.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) != 0, "the edited image");
      created_images++;
      OnCreated(image);
   };
   events.on_destroy_image = &OnDestroyed<VkImage>;
   events.on_init_image_view = [](VkDevice, const VkImageViewCreateInfo& info, VkImageView view) {
      Expect(info.image, "the view's image");
      OnCreated(view);
   };
   events.on_destroy_image_view = &OnDestroyed<VkImageView>;
   events.on_init_buffer = [](VkDevice, const VkBufferCreateInfo&, VkBuffer buffer) {
      created_buffers++;
      OnCreated(buffer);
   };
   events.on_bind_buffer_memory = [](VkDevice, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize) { bound_buffers += buffer && memory; };
   events.on_destroy_buffer = &OnDestroyed<VkBuffer>;
   events.on_create_sampler = [](VkDevice, VkSamplerCreateInfo& info) { samplers += info.sType == VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO; };
}

void CheckCommandEvents()
{
   std::array<uint32_t, size_t(Told::Count)> counts = {};
   std::ranges::copy(told, counts.begin());
   const auto get = [&](Told what) { return counts[size_t(what)]; };
   const uint32_t scenes = step == Step::Threads ? RECORDING_THREADS * RECORDED_SCENES : 0, extra = step == Step::Async || step == Step::Threads;
   const uint32_t clears = 2 + (step == Step::Async ? 2 : 0);
   const std::string all = [&] {
      std::string text = "the command events were told:";
      for (const uint32_t count : counts)
         text += std::format(" {}", count);
      return text;
   }();
   Expect(get(Told::Submits) == 1 + extra && get(Told::Executes) == 1 && (get(Told::Clears) == clears || (step == Step::Off && get(Told::Clears) == clears + SOURCE_MIPS)) && get(Told::BegunPasses) == 6 + scenes &&
         get(Told::EndedPasses) == get(Told::BegunPasses),
      all);
   Expect(get(Told::VertexBuffers) >= 4 + scenes && get(Told::IndexBuffers) == get(Told::VertexBuffers) && get(Told::Viewports) == get(Told::VertexBuffers) &&
         get(Told::Scissors) == 2 * get(Told::Viewports) - 2 && get(Told::Barriers) > 0 && get(Told::Copies) > 0 && get(Told::Sets) > 0 && get(Told::Pushes) > get(Told::Sets),
      all);
   if (step == Step::Idle)
      idle_told = counts;
   // The app's frame is the same: none of Luma's own commands is told
   Expect(step <= Step::Idle || step >= Step::Resize || counts == idle_told, all + ", not as when Luma did nothing");
   Expect(created_images > 0 && edited_images == created_images && created_buffers > 0 && bound_buffers == created_buffers && mapped_buffers == created_buffers && samplers > 0,
      std::format("the objects' events: {} images edited, {} created, {} buffers, {} bound, {} mapped, {} samplers", edited_images.load(), created_images.load(), created_buffers.load(),
         bound_buffers.load(), mapped_buffers.load(), samplers.load()));
}

// The app asks for it: its targets are of a format Luma upgrades, so its passes and pipelines have others in place of theirs
void UpgradeTargets()
{
   Resources::Upgrade::SetRules({.formats = {DXGI_FORMAT_R8G8B8A8_UNORM}, .size_filters = Resources::Upgrade::SizeFilters::CustomSize, .custom_sizes = {{SIZE, SIZE}}});
}
} // namespace

extern "C" __declspec(dllexport) bool LumaTestReady()
{
   return device && Database::HasShader(device, "DrawTest_PS"_h) && Database::HasShader(device, "DrawTest_CS"_h);
}

extern "C" __declspec(dllexport) bool LumaTestPatched()
{
   return async_patched;
}

extern "C" __declspec(dllexport) void LumaTestStep(int value)
{
   hooked_calls = indirect_calls = thread_textures = 0;
   fill_calls = async_calls = refused_calls = kept_calls = variant_calls = presents = post_presents = 0;
   for (std::atomic<uint32_t>& count : told)
      count = 0;
   step = Step(value);
   Settings::Set(Settings::Core::ENABLED, step != Step::Off);
   Settings::Set(Resources::Keys::SAMPLERS, step != Step::BiasOff);
   Resources::Samplers::SetLodBias(device, step == Step::Bias || step == Step::BiasOff ? std::optional(-1.02f) : std::nullopt);
}

// What was wrong in the step, a line each. Valid until the next call.
extern "C" __declspec(dllexport) const char* LumaTestErrors()
{
   const uint32_t wanted = step == Step::Off ? 0 : 2;
   const uint32_t draws = wanted + (step == Step::Threads ? 2 * RECORDING_THREADS * RECORDED_SCENES : 0);
   Expect(hooked_calls == draws && indirect_calls == draws / 2 && fill_calls == wanted && refused_calls == wanted && async_calls == (step == Step::Async ? 2u : 0u),
      std::format("the calls the events got: {} draws, {} of them indirect, {} dispatches, {} on another queue, {} in passes that can't be left", hooked_calls.load(), indirect_calls.load(),
         fill_calls, async_calls, refused_calls));
   Expect(step != Step::Threads || thread_textures == 1, std::format("a texture asked for on several threads was made {} times", thread_textures.load()));
   Expect(kept_calls == wanted / 2 * KEPT_SUBPASSES, std::format("{} draws in subpasses that keep their targets", kept_calls));
   Expect(variant_calls == wanted / 2 && presents == 1, std::format("{} draws with a variant, {} presents", variant_calls, presents));
   Expect(post_presents == 1 && swapchains.size() == 1, std::format("{} presents were done, {} swapchains are alive", post_presents, swapchains.size()));
   Expect(step != Step::Bias || Resources::Samplers::Vulkan::GetSelection(*Hooks::Vulkan::FindDevice(device)).offset == -1.f, "an LOD bias next to another has its samplers");
   Expect(step == Step::After || referenced == 0, "a referenced object goes with its commands");
   Expect(follows_copies || hooked_hash[0] == 0, "a module that only has on_copy can run passes in it");
   CheckCommandEvents();
   static std::string result;
   const std::lock_guard lock(mutex);
   result = std::exchange(errors, {});
   return result.c_str();
}

// The images, views and buffers of the app that weren't destroyed, as the events tell
extern "C" __declspec(dllexport) int LumaTestAlive()
{
   const std::lock_guard lock(mutex);
   return int(alive.size());
}

// ---- UploadTest.cpp's ----

// Luma's texture of the name, whose texels are all `value`. Its contents get there with the app's submits.
extern "C" __declspec(dllexport) VkImage LumaUploadTexture(const char* name, uint32_t size, float value)
{
   const std::vector<float> data(size_t(size) * size, value);
   const auto texture = Database::GetTexture(device, Utils::Hash::Name(name), TextureDesc{.width = size, .height = size, .format = VK_FORMAT_R32_SFLOAT, .data = GetBytes(data)});
   return texture ? texture->image : VK_NULL_HANDLE;
}

// How many Luma has of the name
extern "C" __declspec(dllexport) int LumaUploadCount(const char* name)
{
   return int(std::ranges::count(Resources::Allocator::GetTextures(), name, &Resources::Allocator::TextureInfo::name));
}

// The command buffer uses it in commands of the app's
extern "C" __declspec(dllexport) void LumaUploadUse(VkCommandBuffer commands, const char* name)
{
   Database::Vulkan::Reference(commands, Database::FindResource(device, Utils::Hash::Name(name)).object);
}

// A temporary of Luma's for the command buffer
extern "C" __declspec(dllexport) VkImage LumaUploadTransient(VkCommandBuffer commands, uint32_t size, VkFormat format, VkImageUsageFlags usage)
{
   const Image image = Resources::Allocator::Vulkan::AcquireTransient(commands, {.width = size, .height = size, .format = format, .usage = usage});
   return !image || (image.view && image.object && image.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) ? image.image : VK_NULL_HANDLE;
}

extern "C" __declspec(dllexport) TransientStats LumaUploadTransientStats()
{
   const Resources::Allocator::Stats stats = Resources::Allocator::GetStats();
   return {stats.transient_textures, stats.transient_bytes, stats.transient_hits, stats.transient_misses, stats.textures};
}

extern "C" __declspec(dllexport) void LumaUploadInvalidate()
{
   Database::Invalidate(device, Database::Invalidation::SwapchainResize);
}

// Megabytes of the device's budget that the process uses. Negative without a budget. An integrated GPU's is far above its dedicated memory.
extern "C" __declspec(dllexport) int64_t LumaUploadVideoMemory()
{
   const std::optional<System::DXGI::VideoMemoryInfo> memory = System::Vulkan::QueryVideoMemory(device);
   return memory && memory->budget_mb > 0 ? int64_t(memory->current_usage_mb) : -1;
}

// Luma's copy of the depth the pass has bound
extern "C" __declspec(dllexport) VkImage LumaUploadDepth(VkCommandBuffer commands)
{
   Database::TagBoundDepth(commands, "test_copy"_h, Tag::Copy);
   // As after an event of a draw
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   Tracking::Vulkan::Resume(*dispatch, *Tracking::Vulkan::FindCommandBuffer(*dispatch, commands));
   return Database::FindResource(device, "test_copy"_h).image;
}

// From here on Luma takes the app's code there for an upscaler's
extern "C" __declspec(dllexport) void LumaUploadMiddleware(const void* code, size_t size)
{
   Hooks::ThirdPartyModules::OnModuleLoaded(L"libxess_test.dll", code, size);
}

// How many mappings, and ends of them, the events were told
extern "C" __declspec(dllexport) void LumaUploadMappings(uint32_t* mapped, uint32_t* unmapped)
{
   *mapped = mapped_buffers;
   *unmapped = unmapped_buffers;
}

// ---- DisplayTest.cpp's ----

// A library's thread that uses the queue now and then, as FSR's frame generation does, until it's called without one
extern "C" __declspec(dllexport) void LumaQueueLibrary(VkQueue queue, void (*set_user)(bool uses))
{
   static std::jthread library;
   library = {};
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   if (queue == VK_NULL_HANDLE)
      return Hooks::Vulkan::EndTurns(*dispatch);
   Hooks::Vulkan::TakeTurns(*dispatch, queue);
   library = std::jthread([=](const std::stop_token& stop) {
      while (!stop.stop_requested())
      {
         {
            const Hooks::Vulkan::QueueCall call(*dispatch, queue);
            set_user(true);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            set_user(false);
         }
         std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
   });
}

extern "C" __declspec(dllexport) const char* LumaLatencyActivity()
{
   return Effects::LowLatency::GetActivityName(Effects::LowLatency::GetRuntimeInfo().activity).data(); // Literals
}

extern "C" __declspec(dllexport) double LumaLatencyMs()
{
   return Effects::LowLatency::GetRuntimeInfo().latency_ms;
}

extern "C" __declspec(dllexport) void LumaLatencySet(int mode, bool force_pacer)
{
   Settings::Set(Effects::LowLatency::Keys::MODE, mode);
   Settings::Set(Effects::LowLatency::Keys::FORCE_PACER, force_pacer);
}

// Whether Luma takes a device for one with ReShade below it, by the dispatch table its handle points to
extern "C" __declspec(dllexport) bool LumaReShadeRunsBelow(const void* table)
{
   return Compatibility::ReShade::Vulkan::RunsBelow(reinterpret_cast<VkDevice>(&table));
}

// One of the scene's images, into Luma's texture of the name
void TagSceneImage(const Game::Vulkan::Call& call, Math::uint2 output, Math::uint2 size, Scene::Input input, uint64_t name, VkFormat format)
{
   const Hooks::Vulkan::DeviceFunctions& vk = Hooks::Vulkan::FindDevice(call.device)->functions;
   const auto texture = Database::GetTexture(call.device, name, size.x, size.y, format, 0);
   if (!texture)
      return;
   VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
      .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
      .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = texture->image,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
   vk.CmdPipelineBarrier(call.command_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
   const VkBufferImageCopy region = {
      .bufferOffset = VkDeviceSize(input) * output.x * output.y * sizeof(uint32_t), .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {size.x, size.y, 1}};
   vk.CmdCopyBufferToImage(call.command_buffer, scene, texture->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
   std::swap(barrier.srcAccessMask, barrier.dstAccessMask);
   std::swap(barrier.oldLayout, barrier.newLayout);
   vk.CmdPipelineBarrier(call.command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
   Database::TagResource(call.command_buffer, name);
}

// Of FrameGenerationTest.cpp and DxvkFrameGenerationTest.cpp, whose only dispatch is where the frame's images are tagged
DrawResult OnFrameGenerationCall(const Game::Vulkan::Call& call)
{
   if (!tags_frame_generation || !call.dispatch)
      return DrawResult::None;
   const Math::uint2 size = call.device_data->GetResolutions().output;
   const Math::uint2 render = {size.x / Scene::GetRenderDivisor(), size.y / Scene::GetRenderDivisor()};
   const auto tag = [&](uint64_t name, Math::uint2 size, VkFormat format, uint32_t texel) {
      // Kept: filling them in each frame takes the CPU 15 ms in 4K
      static std::map<uint32_t, std::vector<uint32_t>> filled;
      std::vector<uint32_t>& data = filled[texel];
      const size_t count = size_t(size.x) * size.y;
      if (data.size() < count)
         data.resize(count, texel);
      Database::GetTexture(call.device, name, TextureDesc{.width = size.x, .height = size.y, .format = format, .data = GetBytes(std::span(data).first(count))});
      Database::TagResource(call.command_buffer, name);
   };
   if (scene)
   {
      TagSceneImage(call, size, render, Scene::Input::Depth, Database::Scene::DEPTH, VK_FORMAT_R32_SFLOAT);
      TagSceneImage(call, size, render, Scene::Input::MotionVectors, Database::Scene::MOTION_VECTORS, VK_FORMAT_R16G16_SFLOAT);
      TagSceneImage(call, size, size, Scene::Input::Hudless, Database::Fg::HUDLESS, VK_FORMAT_B8G8R8A8_UNORM);
      TagSceneImage(call, size, size, Scene::Input::Ui, Database::Fg::UI, VK_FORMAT_B8G8R8A8_UNORM);
   }
   else
   {
      // D3D has no such order of channels, so the 64 bit helper can't get it
      static const bool unshared = GetEnvironmentVariableA("LUMA_TEST_UNSHARED", nullptr, 0) != 0;
      tag(Database::Scene::DEPTH, render, unshared ? VK_FORMAT_A2R10G10B10_UNORM_PACK32 : VK_FORMAT_R32_SFLOAT, std::bit_cast<uint32_t>(0.5f));
      tag(Database::Scene::MOTION_VECTORS, render, VK_FORMAT_R16G16_SFLOAT, 0);
      tag(Database::Fg::HUDLESS, size, VK_FORMAT_B8G8R8A8_UNORM, 0xFF804020); // Not the color the app presents
      tag(Database::Fg::UI, size, VK_FORMAT_B8G8R8A8_UNORM, 0);
   }
   // NGX is shared with DLSS-G
   const Camera camera = {.jitter_pixels = {scene_jitter.x, scene_jitter.y}, .mvs_scale = {float(render.x), float(render.y)}, .vert_fov = 1.f, .near_plane = 0.1f, .far_plane = 1000.f};
   call.device_data->SetRenderResolution(render, &camera);
   tag(Database::Sr::COLOR, render, VK_FORMAT_B8G8R8A8_UNORM, 0xFF804020);
   Database::GetTexture(call.device, Database::Sr::OUTPUT, size.x, size.y, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT);
   Database::TagResource(call.command_buffer, Database::Sr::OUTPUT);
   upscales = Effects::SR::Draw(call.command_buffer, {.auto_exposure = true}) && Effects::SR::GetActiveType(call.device) == Effects::SR::Type::Dlss;
   return DrawResult::None;
}

extern "C" __declspec(dllexport) uint64_t LumaFrameCount()
{
   const DeviceData* const data = Devices::Find(device);
   return data ? data->GetFrameInfo().timing.frame_index : 0;
}

extern "C" __declspec(dllexport) const char* LumaFrameGenerationState()
{
   static std::string result;
   const Effects::FG::RuntimeInfo info = Effects::FG::GetRuntimeInfo();
   result = !info.active_provider ? "no provider: " + info.unavailable_reason
                                  : std::format("{} {} frames{}{}", info.generating ? "generating" : "presenting", info.presented_frames, info.has_hudless ? " with hudless" : "",
                                       info.has_ui ? " and ui" : "");
   return result.c_str();
}

// Why the last present had no generated frames, empty when nothing tells
extern "C" __declspec(dllexport) const char* LumaFrameGenerationReason()
{
   static std::string result;
   result = Effects::FG::GetRuntimeInfo().unavailable_reason;
   return result.c_str();
}

// From the next call on
extern "C" __declspec(dllexport) void LumaFrameGenerationScene(VkBuffer buffer, Scene::Jitter jitter)
{
   scene = buffer;
   scene_jitter = jitter;
}

// False while its shaders compile, as with an empty cache. Then takes away the message about them, which is over the app's images.
extern "C" __declspec(dllexport) bool LumaShadersReady()
{
   if (Shaders::IsCompiling())
      return false;
   Notifications::ClearToasts();
   return true;
}

extern "C" __declspec(dllexport) bool LumaFrameGenerationUpscales()
{
   return upscales;
}

// Luma's DLSS on the app's D3D11 device, which it keeps: from a grey image to another. What went wrong, or null.
extern "C" __declspec(dllexport) const char* LumaD3D11Dlss()
{
   namespace Dlss = Effects::SR::D3D11::Dlss;
   static Dlss::State state;
   Hooks::Scope::Guard scope;
   if (!d3d11_device || (!state.device && !Dlss::Init(state, d3d11_device.Get())))
      return "it doesn't start";
   Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
   d3d11_device->GetImmediateContext(&context);
   constexpr uint32_t WIDTH = 640, HEIGHT = 360;
   const auto create = [&](DXGI_FORMAT format, UINT bind, float value) {
      D3D11_TEXTURE2D_DESC desc = {.Width = WIDTH, .Height = HEIGHT, .MipLevels = 1, .ArraySize = 1, .Format = format, .SampleDesc = {1, 0}, .BindFlags = bind | D3D11_BIND_RENDER_TARGET};
      Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
      Microsoft::WRL::ComPtr<ID3D11RenderTargetView> view;
      if (SUCCEEDED(d3d11_device->CreateTexture2D(&desc, nullptr, &texture)) && SUCCEEDED(d3d11_device->CreateRenderTargetView(texture.Get(), nullptr, &view)))
         context->ClearRenderTargetView(view.Get(), std::array{value, value, value, 1.f}.data());
      return texture;
   };
   const auto color = create(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE, 0.5f), depth = create(DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, 0.5f),
              motion_vectors = create(DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE, 0.f), output = create(DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_UNORDERED_ACCESS, 0.f);
   if (!Dlss::UpdateSettings(state, context.Get(), {.output_width = WIDTH, .output_height = HEIGHT, .render_width = WIDTH, .render_height = HEIGHT, .auto_exposure = true}))
      return "no feature";
   if (!Dlss::Evaluate(state, context.Get(), {.output_color = output.Get(), .source_color = color.Get(), .motion_vectors = motion_vectors.Get(), .depth_buffer = depth.Get()}, {.reset = true}))
      return "the evaluation failed";
   D3D11_TEXTURE2D_DESC desc = {};
   output->GetDesc(&desc);
   desc.Usage = D3D11_USAGE_STAGING;
   desc.BindFlags = 0;
   desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
   Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
   D3D11_MAPPED_SUBRESOURCE mapped = {};
   if (FAILED(d3d11_device->CreateTexture2D(&desc, nullptr, &staging)))
      return "no staging texture";
   context->CopyResource(staging.Get(), output.Get());
   if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
      return "no readback";
   const uint16_t red = reinterpret_cast<const uint16_t*>(static_cast<const std::byte*>(mapped.pData) + mapped.RowPitch * (HEIGHT / 2))[WIDTH / 2 * 4];
   context->Unmap(staging.Get(), 0);
   return red > 0x3700 && red < 0x3900 ? nullptr : "the output isn't the input's grey"; // 0.44 to 0.62 as a half
}

extern "C" __declspec(dllexport) void LumaFrameGenerationSet(bool on, bool tags)
{
   static const bool was_on = Settings::Get(Effects::FG::Keys::FG_ENABLED);
   Settings::Set(Effects::FG::Keys::FG_ENABLED, on && was_on);
   tags_frame_generation = tags;
}

// Of DisplayTest.cpp: two swapchains' queries, and a factory of DXGI's that isn't current, once. What went wrong, or null.
extern "C" __declspec(dllexport) const char* LumaDisplayChanges()
{
   using System::Display::HasChanged, System::Display::Query;
   using IsCurrent = BOOL(STDMETHODCALLTYPE*)(IDXGIFactory1*);
   static std::atomic<bool> stale = false;
   Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
   const auto create = reinterpret_cast<decltype(&CreateDXGIFactory1)>(System::Modules::FindExport(System::Modules::FindSystemModule(L"dxgi.dll"), "CreateDXGIFactory1"));
   if (!create || FAILED(create(IID_PPV_ARGS(&factory))))
      return "no factory";
   System::Display::Info first = Query(nullptr);
   const System::Display::Info second = Query(nullptr);
   if (HasChanged(first) || HasChanged(second))
      return "a change that wasn't one";
   // The class has one table of functions
   IsCurrent& entry = (*reinterpret_cast<IsCurrent**>(factory.Get()))[13];
   DWORD protection = 0;
   VirtualProtect(&entry, sizeof(entry), PAGE_READWRITE, &protection);
   const IsCurrent original = std::exchange(entry, [](IDXGIFactory1*) -> BOOL { return !stale.exchange(false); });
   stale = true;
   const bool first_sees = HasChanged(first), was_asked = !stale, second_sees = HasChanged(second);
   first = Query(nullptr);
   const bool sees_again = HasChanged(first), second_still_sees = HasChanged(second);
   entry = original;
   VirtualProtect(&entry, sizeof(entry), protection, &protection);
   if (!was_asked)
      return "Luma's factory isn't asked";
   if (!first_sees || sees_again)
      return "the first swapchain doesn't see it once";
   return second_sees && second_still_sees ? nullptr : "only the first swapchain sees it";
}

// ---- DisplayTest.cpp's surface run ----

namespace {
bool fake_hdr = false;
decltype(&::DisplayConfigGetDeviceInfo) get_device_info = nullptr;
decltype(&::DisplayConfigSetDeviceInfo) set_device_info = nullptr;
decltype(&::GetMonitorInfoW) get_monitor_info = nullptr;

LONG WINAPI GetFakeDeviceInfo(DISPLAYCONFIG_DEVICE_INFO_HEADER* info)
{
   if (info->type != DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO_2)
      return get_device_info(info);
   auto* const color = reinterpret_cast<DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2*>(info);
   color->highDynamicRangeSupported = true;
   color->activeColorMode = fake_hdr ? DISPLAYCONFIG_ADVANCED_COLOR_MODE_HDR : DISPLAYCONFIG_ADVANCED_COLOR_MODE_SDR;
   return ERROR_SUCCESS;
}

LONG WINAPI SetFakeDeviceInfo(DISPLAYCONFIG_DEVICE_INFO_HEADER* info)
{
   if (info->type == DISPLAYCONFIG_DEVICE_INFO_SET_HDR_STATE)
      fake_hdr = reinterpret_cast<const DISPLAYCONFIG_SET_HDR_STATE*>(info)->enableHdr;
   return ERROR_SUCCESS;
}

// No monitor has a name: NVAPI, which has a switch of its own for HDR, finds its display by it (System::Display)
BOOL WINAPI GetNamelessMonitorInfo(HMONITOR monitor, MONITORINFO* info)
{
   return info->cbSize == sizeof(MONITORINFO) && get_monitor_info(monitor, info);
}

// In this module's import table
template <typename Function>
bool ReplaceImport(const char* name, Function* function, Function*& original)
{
   const auto* const base = reinterpret_cast<std::byte*>(System::Modules::GetSelf());
   const auto* const headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
   const auto* entry = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);
   for (; entry->Name != 0; entry++)
   {
      const auto* names = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + entry->OriginalFirstThunk);
      auto* functions = reinterpret_cast<void**>(const_cast<std::byte*>(base + entry->FirstThunk));
      for (; names->u1.AddressOfData != 0; names++, functions++)
      {
         if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal) || std::string_view(reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData)->Name) != name)
            continue;
         DWORD protection = 0;
         if (!VirtualProtect(functions, sizeof(*functions), PAGE_READWRITE, &protection))
            return false;
         original = reinterpret_cast<Function*>(*functions);
         *functions = reinterpret_cast<void*>(function);
         return VirtualProtect(functions, sizeof(*functions), protection, &protection);
      }
   }
   return false;
}
} // namespace

// Before anything of Luma's asks for the display: from then on it has HDR, which is off, and Luma turns only this one's on. False when Luma could still
// change the PC's.
extern "C" __declspec(dllexport) bool LumaDisplayFake()
{
   return ReplaceImport("DisplayConfigGetDeviceInfo", &GetFakeDeviceInfo, get_device_info) && ReplaceImport("DisplayConfigSetDeviceInfo", &SetFakeDeviceInfo, set_device_info) &&
      ReplaceImport("GetMonitorInfoW", &GetNamelessMonitorInfo, get_monitor_info);
}

extern "C" __declspec(dllexport) bool LumaDisplayIsHdr()
{
   return fake_hdr;
}

// As the console sets it
extern "C" __declspec(dllexport) bool LumaSettingSet(const char* key, const char* text)
{
   const Settings::Setting* const setting = Settings::Find(key);
   const std::optional<Settings::Value> value = setting ? Settings::Parse(*setting, text) : std::nullopt;
   return value && Settings::Set(key, *value);
}

// The files again. As the dev MCP does, on the presenting thread.
extern "C" __declspec(dllexport) void LumaReloadShaders()
{
   Shaders::Load();
}

// Whether a job's work isn't over yet. The first call sees that all have started, the second that they have ended.
extern "C" __declspec(dllexport) bool LumaHasJobs()
{
   return System::Jobs::GetStatus().queued != 0 || System::Jobs::GetStatus().running != 0;
}

extern "C" __declspec(dllexport) void LumaSwapchainEdit(SwapchainEdit edit)
{
   swapchain_edit = edit;
}

extern "C" __declspec(dllexport) void LumaOutputGet(OutputState* state)
{
   const std::optional<Trace::OutputInfo> output = Trace::GetStatus(false).output;
   *state = output ? OutputState{output->game_width, output->real_width, output->borderless, output->game_fullscreen, output->display_mode, output->game_paper_white_nits} : OutputState();
}

// As a mod tells that the game's own HDR option changed
extern "C" __declspec(dllexport) void LumaGameHdrSet(bool hdr)
{
   Display::DisplayMode::SetGameHdr(hdr);
}

extern "C" __declspec(dllexport) bool LumaWantsHdr10Plus()
{
   return System::Display::WantsHdr10PlusGaming();
}

// Upgraded and alive
extern "C" __declspec(dllexport) uint32_t LumaUpgradedImages()
{
   return Resources::Upgrade::Vulkan::GetStats().images;
}

// More than the report of a lost device keeps
extern "C" __declspec(dllexport) void LumaRecordPasses()
{
   for (int i = 0; i < 20; i++)
      Validation::Vulkan::RecordPass(VK_NULL_HANDLE, std::format("pass {}", i));
}

// As when a call told that the device is lost, and then one on another device, which isn't logged. Returns whether both are known to be lost.
extern "C" __declspec(dllexport) bool LumaReportLost(VkDevice game_device)
{
   const auto dispatch = Hooks::Vulkan::FindDevice(game_device);
   if (!dispatch)
      return false;
   const Hooks::Vulkan::DeviceDispatch other;
   for (const Hooks::Vulkan::DeviceDispatch* lost : {static_cast<const Hooks::Vulkan::DeviceDispatch*>(dispatch.get()), &other})
      Validation::Vulkan::ReportDeviceLost(*lost, "the test");
   return dispatch->is_lost && other.is_lost;
}

// Opens or closes the overlay, with its HDR brightness. How many frames its window has had, 0 without one.
extern "C" __declspec(dllexport) int LumaOverlaySet(bool open, float paper_white)
{
   Settings::Set(UI::Keys::OVERLAY_HDR_PAPER_WHITE, paper_white);
   const auto lock = UI::Lock();
   if (UI::IsOpen() != open)
      UI::SetOpen(open);
   return ImGui::GetCurrentContext() ? ImGui::GetFrameCount() : 0;
}

// The overlay in a window of its own, or in the game's
extern "C" __declspec(dllexport) void LumaOverlayDetach(bool detach)
{
   Settings::Set(UI::Keys::OVERLAY_DETACHED, detach);
}

// The saved window of the overlay, for the next time it's attached
extern "C" __declspec(dllexport) void LumaOverlaySetSize(int width, int height)
{
   constexpr std::string_view TABLE[] = {"Luma", "Overlay", "Layout"};
   const auto lock = UI::Lock();
   Settings::Storage::WriteString({TABLE, "ImGui"}, std::format("[Window][Luma]\nPos=0,0\nSize={},{}\nCollapsed=0\n", width, height));
   if (ImGui::GetCurrentContext())
      ImGui::GetIO().WantSaveIniSettings = false;
}

// The overlay's own window, null without one. Whether the overlay is open, detached by the setting, and keeps the input from the game.
extern "C" __declspec(dllexport) HWND LumaOverlayGet(bool* open, bool* detach, bool* blocks)
{
   const auto lock = UI::Lock();
   *open = UI::IsOpen();
   *detach = Settings::Get(UI::Keys::OVERLAY_DETACHED);
   *blocks = Hooks::Input::IsBlocking();
   if (!ImGui::GetCurrentContext() || ImGui::GetPlatformIO().Viewports.Size < 2)
      return nullptr;
   return static_cast<HWND>(ImGui::GetPlatformIO().Viewports[1]->PlatformHandleRaw);
}

// Starts reads right after one another on a thread of its own, or tells whether they still run: the app presents faster than Read polls
extern "C" __declspec(dllexport) bool LumaTestReadbacks([[maybe_unused]] bool start)
{
#if DEVELOPMENT
   static std::atomic<bool> running = false;
   if (start && !running.exchange(true))
   {
      std::thread([] {
         using namespace Trace::Readback;
         for (int i = 0; i < 100; i++)
         {
            const bool registered = i % 2 != 0;
            Target target = {.views = {{.kind = registered ? ViewKind::Registered : ViewKind::Swapchain}}};
            if (registered)
               target.registered = "test_rt";
            const auto results = Read(std::move(target), std::chrono::steady_clock::now() + std::chrono::seconds(5));
            const uint32_t width = results && results->front().texture ? results->front().texture->width : 0;
            if (!Expect(width == (registered ? 64u : 224u), std::format("read {} got a width of {}", i, width)))
               break;
         }
         running = false;
      }).detach();
   }
   return running;
#else
   return false;
#endif
}

// ---- UpgradeTest.cpp's TestScaling ----

namespace {
std::atomic<bool> scaling_passes = false;
std::atomic<uint32_t> scaling_passes_run = 0;

// DxvkCaptureTest.cpp's calls, on DXVK's recording thread: its first dispatch opens the window, its small one closes it
DrawResult OnScaledDxvkCall(const Game::Vulkan::Call& call)
{
   if (!call.dispatch)
      return DrawResult::None;
   Resources::Scaling::SetTargetResolution(call.device, {640, 360});
   (call.dispatch->x > 1 ? Resources::Scaling::Begin : Resources::Scaling::End)(call.device);
   return DrawResult::None;
}

DrawResult OnScaledDraw(const Game::Vulkan::Call& call)
{
   if (scaling_passes && Draw::Copy(call.command_buffer, Database::Vulkan::FindBoundTarget(call.command_buffer, 0), Get("test_copied"_h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)))
      scaling_passes_run++;
   return DrawResult::None;
}

std::atomic<uint32_t> scaled_targets = 0; // Of the last draw below
std::atomic<uint32_t> seeding_viewport_width = 0;

DrawResult OnSeedingDraw(const Game::Vulkan::Call& call)
{
   uint32_t scaled = 0;
   for (uint32_t slot = 0; slot < 2; slot++)
   {
      if (const auto target = Resources::Mirrors::Vulkan::SeedScaledTarget(call.command_buffer, slot, hooked_hash[0]))
         scaled += target->scaled && target->size.width > 0;
   }
   scaled_targets = scaled;
   const std::optional<VkViewport> viewport = Resources::Scaling::GetViewport(call.command_buffer);
   seeding_viewport_width = viewport ? uint32_t(viewport->width) : 0;
   return DrawResult::None;
}
} // namespace

// A key of DXVK's own form is a constant
static_assert(Shaders::HashKey("fs.580fa21bf42592dbea820262c36185f0") != Shaders::HashKey("FS_2e8fc7bdc00f8d96d6a8adfb3aa880d4b6bc559e"));

extern "C" __declspec(dllexport) void LumaScalingRender(uint32_t width, uint32_t height)
{
   if (DeviceData* data = Devices::Find(device))
      data->SetRenderResolution({width, height});
}

extern "C" __declspec(dllexport) void LumaScalingSeeded(uint32_t* scaled, uint32_t* viewport_width)
{
   *scaled = scaled_targets;
   *viewport_width = seeding_viewport_width;
}

extern "C" __declspec(dllexport) void LumaScalingSet(bool active, uint32_t width, uint32_t height)
{
   Resources::Scaling::SetTargetResolution(device, {width, height});
   (active ? Resources::Scaling::Begin : Resources::Scaling::End)(device);
}

extern "C" __declspec(dllexport) void LumaScalingEnable(bool enabled)
{
   Settings::Set(Resources::Keys::SCALING, enabled);
}

extern "C" __declspec(dllexport) void LumaScalingCount(uint32_t* viewports, uint32_t* scissors, uint32_t* overlaps)
{
   const Resources::Scaling::Stats stats = Resources::Scaling::GetStats(device);
   *viewports = stats.viewport_rescales;
   *scissors = stats.scissor_rescales;
   *overlaps = stats.cross_thread_overlaps;
}

// See TraceFunction
extern "C" __declspec(dllexport) bool LumaTrace([[maybe_unused]] bool request, TracedFrame* last)
{
   *last = {};
#if DEVELOPMENT
   using Trace::Capture::Event;
   if (request)
      Trace::Capture::Request();
   if (const std::shared_ptr<const Trace::Capture::Frame> frame = Trace::Capture::GetLast())
   {
      const auto is_composition = [](const Event& event) { return event.type == Trace::Capture::EventType::LumaPass && event.name == Resources::Database::GetName(Display::Composition::PIXEL_SHADER); };
      *last = {
         .captures = frame->id,
         .presents = uint32_t(std::ranges::count(frame->events, Trace::Capture::EventType::Present, &Event::type)),
         .compositions = uint32_t(std::ranges::count_if(frame->events, is_composition)),
         .ends_with_composition = frame->events.size() > 1 && is_composition(frame->events[frame->events.size() - 2]),
         .seeds = uint32_t(std::ranges::count(frame->events, true, &Event::chain_seed)),
         .propagated = uint32_t(std::ranges::count(frame->events, true, &Event::chain_propagated)),
      };
   }
   return Trace::Capture::IsCapturing();
#else
   return false;
#endif
}

extern "C" __declspec(dllexport) uint32_t LumaScalingRunPasses(bool run)
{
   scaling_passes = run;
   return scaling_passes_run;
}

// Two pipelines of a shader that upgrades its target are made with one handle and destroyed: whether it was known, and isn't anymore
extern "C" __declspec(dllexport) bool LumaSeedsForget(VkDevice game_device, const VkGraphicsPipelineCreateInfo* info)
{
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(game_device);
   const auto handle = (VkPipeline)(uintptr_t(-1)); // No other's
   for (int i = 0; i < 2; i++)
      Shaders::Variants::Vulkan::OnCreatePipeline(*dispatch, handle, *info);
   const bool known = dispatch->upgrades->seed_pipelines.Find(handle) != nullptr;
   for (int i = 0; i < 2; i++)
      Shaders::Variants::Vulkan::OnDestroyPipeline(*dispatch, handle);
   return known && !dispatch->upgrades->seed_pipelines.Find(handle);
}

// UpgradeTest.cpp's TestLive: the rules it changes to. The last size is of no image: the game's pipelines are made for others from the start on.
extern "C" __declspec(dllexport) void LumaLiveRules(LiveRules kind)
{
   Resources::Upgrade::Rules rules = {.size_filters = Resources::Upgrade::SizeFilters::All, .custom_dimensions = {{.filter = {48, 28}, .size = {72, 42}}}};
   if (kind == LiveRules::Format || kind == LiveRules::FormatAndSize)
      rules.formats = {DXGI_FORMAT_R8G8B8A8_UNORM};
   if (kind == LiveRules::OtherFormat)
      rules.formats = {DXGI_FORMAT_R10G10B10A2_UNORM};
   if (kind == LiveRules::Depth)
      rules.depth_formats = {DXGI_FORMAT_D16_UNORM};
   if (kind == LiveRules::Size || kind == LiveRules::FormatAndSize)
      rules.custom_dimensions.push_back({.filter = {64, 36}, .size = {96, 54}});
   if (kind == LiveRules::OtherSize)
      rules.custom_dimensions.push_back({.filter = {64, 36}, .size = {128, 72}});
   Resources::Upgrade::SetRules(rules);
}

// False for one that is as the game made it, and should be
extern "C" __declspec(dllexport) bool LumaLiveImage(VkImage image, LiveImage* state)
{
   const std::string handle = std::format("0x{:X}", uint64_t(image));
   for (const Resources::Upgrade::Vulkan::Live::Info& info : Resources::Upgrade::Vulkan::Live::GetInfos())
   {
      if (info.game != handle)
         continue;
      *state = {.format = info.format, .size = info.size};
      info.reason.copy(state->reason, sizeof(state->reason) - 1);
      return true;
   }
   return false;
}

extern "C" __declspec(dllexport) void LumaLiveCount(LiveCounts* counts)
{
   const Resources::Upgrade::Vulkan::Live::Stats stats = Resources::Upgrade::Vulkan::Live::GetStats();
   *counts = {stats.switched, stats.behind, stats.switches, stats.copies, stats.bytes};
}

void Luma::Game::Init()
{
   SetInfo(Info{.name = "Vulkan draw test", .version = "1.0", .description = "The module of Luma's Vulkan draw test.", .state = DevelopmentState::NonFunctional});
   // A mod that only replaces shaders: it asks for none of Core's Vulkan functions
   if (GetEnvironmentVariableA("LUMA_TEST_REPLACED", nullptr, 0) != 0)
      return SetOptions({.supported_apis = {Api::Vulkan}});
   char split[8] = {};
   if (GetEnvironmentVariableA("LUMA_TEST_SPLIT", split, sizeof(split)) != 0)
      InitSplits(split);
   // SMAA, XeGTAO and bloom only for their shaders, but for EffectsTest.cpp: all of Core's programs compile for Vulkan
   Options options;
   options.bindings.static_samplers = true;
   options.textures.load = true;
   options.smaa = options.xegtao = options.bloom = true;
   options.samplers.upgrade = true;
   options.notifications.silent_asserts = true;
   // Its sleeps would only slow the other tests down
   options.low_latency.enable = GetEnvironmentVariableA("LUMA_TEST_LATENCY", nullptr, 0) != 0;
   options.fg.enable = GetEnvironmentVariableA("LUMA_TEST_FRAME_GENERATION", nullptr, 0) != 0;
   options.low_latency.enable |= options.fg.enable;
   options.sr.enable = options.fg.enable;
   const bool effects = GetEnvironmentVariableA("LUMA_TEST_EFFECTS", nullptr, 0) != 0;
   options.supported_apis = effects || GetEnvironmentVariableA("LUMA_TEST_D3D11", nullptr, 0) != 0 ? ApiSet{Api::Vulkan, Api::D3D11} : ApiSet{Api::Vulkan};
   // UpgradeTest.cpp's app, whose Publishing runs have no settings for this: what its shaders draw and write is upgraded, or starts chains
   const bool chains = GetEnvironmentVariableA("LUMA_TEST_CHAINS", nullptr, 0) != 0;
   const bool seeds = chains || GetEnvironmentVariableA("LUMA_TEST_SEEDS", nullptr, 0) != 0;
   if (seeds)
   {
      options.swapchain.upgrade_buffer = true;
      options.chains.seeds[HashFile(L"ColorPS.spv")].rtv_slots = {0};
   }
   if (chains)
      options.chains.mode = Resources::Chains::Mode::DirectAndIndirect;
   else if (seeds)
   {
      options.chains.seeds[HashFile(L"TwoPS.spv")].rtv_slots = {1};
      options.chains.seeds[HashFile(L"AddCS.spv")].uav_slots = {2};
   }
   // UpgradeTest.cpp's TestResources: ColorPS starts the scaled chain through the options, TwoPS with OnSeedingDraw
   const bool resources = GetEnvironmentVariableA("LUMA_TEST_RESOURCES", nullptr, 0) != 0;
   if (resources)
   {
      options.swapchain.upgrade_buffer = true;
      options.chains = {.mode = Resources::Chains::Mode::DirectAndIndirect, .seeds = {{HashFile(L"ColorPS.spv"), {.rtv_slots = {0}, .scale = true}}}};
      options.scaling.mode = Resources::Scaling::Mode::ResourcesAndViewports;
   }
   const bool scaling = GetEnvironmentVariableA("LUMA_TEST_SCALING", nullptr, 0) != 0;
   if (scaling)
      options.scaling = {.mode = Resources::Scaling::Mode::ViewportsOnly, .activate_after_hashes = {HashFile(L"AddCS.spv")}, .deactivate_at_hashes = {HashFile(L"CopyCS.spv")}};
   // Its sizes are those of UpgradeTest.cpp's TestDimensions, the last one is DxvkCaptureTest.cpp's
   const bool dimensions = GetEnvironmentVariableA("LUMA_TEST_DIMENSIONS", nullptr, 0) != 0;
   if (dimensions)
   {
      options.swapchain.upgrade_buffer = true;
      Resources::Upgrade::SetRules({.formats = {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB},
         .size_filters = Resources::Upgrade::SizeFilters::CustomSize,
         .custom_sizes = {{48, 28}},
         .custom_dimensions = {
            {.filter = {48, 28}, .format = DXGI_FORMAT_R32_FLOAT, .size = {72, 42}},
            {.filter = {48, 28}, .size = {96, 56}},
            {.filter = {80, 44}, .size = {40, 22}},
            {.filter = {50, 30}, .size = {75, 45}},
            {.filter = {52, 28}, .size = {0, 0, 4}},
            {.filter = {60, 28}, .size = {4, 4}},
            {.filter = {62, 28}, .size = {100000, 100000}},
            {.filter = {640, 360}, .size = {1280, 720}},
         }});
   }
   const bool live = GetEnvironmentVariableA("LUMA_TEST_LIVE", nullptr, 0) != 0;
   if (live)
   {
      options.swapchain.upgrade_buffer = true;
      LumaLiveRules(LiveRules::None);
   }
   Effects::SMAA::SetFeatures({.t2x = true});
   // RecipesTest.cpp's: "async", "sync" for the recipes that scale and that write an output, or "callback"
   char recipes[16] = {};
   if (GetEnvironmentVariableA("LUMA_TEST_RECIPES", recipes, sizeof(recipes)) != 0)
   {
      if (std::string_view(recipes) == "callback")
         options.patching.patch_sync = &PatchBeforeRecipes;
      if (std::string_view(recipes) == "sync")
      {
         Shaders::Patching::SetRecipeMode("PS/scale.recipe.yml", Shaders::Patching::Mode::Sync);
         Shaders::Patching::SetRecipeMode("PS/output.recipe.yml", Shaders::Patching::Mode::Sync);
      }
      Shaders::Patching::UseGlobalRecipe(Shaders::Patching::GlobalRecipes::REMOVE_OUTPUT_SATURATE);
      SetOptions(options);
      if (SplitsCalls())
         SetEvents(Vulkan::Events{.on_draw_or_dispatch = &SplitCall});
      return;
   }
   // With a patcher every pipeline is followed, as if it had a replacement
   if (!effects && GetEnvironmentVariableA("LUMA_TEST_UNPATCHED", nullptr, 0) == 0)
   {
      for (size_t i = 0; i < patched_hashes.size(); i++)
         patched_hashes[i] = HashFile(std::filesystem::path(PATCHED_SHADERS[i]).replace_extension(L".spv").c_str());
      options.patching = {.patch_sync = &PatchSync, .patch_async = &PatchAsync};
   }
   const bool uploads = GetEnvironmentVariableA("LUMA_TEST_UPLOADS", nullptr, 0) != 0;
   if (uploads)
      options.resource_pool.idle_evict_frames = IDLE_FRAMES;
   const bool variants = GetEnvironmentVariableA("LUMA_TEST_VARIANTS", nullptr, 0) != 0;
   if (variants)
      InitVariants(options);
   char readback[8] = {};
   GetEnvironmentVariableA("LUMA_TEST_READBACK", readback, sizeof(readback));
   if (GetEnvironmentVariableA("LUMA_TEST_DXVK_CHOICE", nullptr, 0) != 0)
      options.vulkan.dxvk_sets = false;
   options.bindings.read_buffers = std::string_view(readback) == "on" || GetEnvironmentVariableA("LUMA_TEST_KEY", nullptr, 0) != 0;
   const bool constants = GetEnvironmentVariableA("LUMA_TEST_CONSTANTS", nullptr, 0) != 0;
   options.bindings.track_uploads = constants || std::string_view(readback) == "now" || (std::string_view(readback) != "off" && GetEnvironmentVariableA("LUMA_TEST_MOTION", nullptr, 0) != 0); // For Motion.cpp's constants
   const bool d3d9_hdr = GetEnvironmentVariableA("LUMA_TEST_D3D9_HDR", nullptr, 0) != 0;
   if (d3d9_hdr)
   {
      options.swapchain.upgrade_buffer = true;
      options.composition.vanilla_encoding = 1;
      Resources::Upgrade::SetRules({.formats = {DXGI_FORMAT_B8G8R8A8_UNORM}, .srgb_views = true, .size_filters = Resources::Upgrade::SizeFilters::SwapchainAspectRatio | Resources::Upgrade::SizeFilters::DisplayAspectRatio});
   }
   SetOptions(options);
   if (std::string_view(split) == "calls")
      return;
   if (dimensions)
      SetEvents(Events{.on_init_device = [](DeviceData& data) { device = std::get<VkDevice>(data.device); }});
   if (resources)
   {
      SetEvents(Events{.on_init_device = [](DeviceData& data) { device = std::get<VkDevice>(data.device); }});
      hooked_hash = {HashFile(L"TwoPS.spv")};
      SetEvents(Vulkan::Events{.on_shader_draw = {{hooked_hash, &OnSeedingDraw}}});
   }
   if (GetEnvironmentVariableA("LUMA_TEST_MOTION", nullptr, 0) != 0)
      return InitMotion();
   if (constants)
      return InitConstants();
   if (SplitsCalls() && (d3d9_hdr || live))
      return SetEvents(Vulkan::Events{.on_draw_or_dispatch = &SplitCall});
   if (readback[0] || seeds || variants || dimensions || resources || live || d3d9_hdr)
      return;
   if (scaling)
   {
      Database::RegisterRuntimeTexture("test_copied");
      SetEvents(Events{.on_init_device = [](DeviceData& data) { device = std::get<VkDevice>(data.device); }});
      hooked_hash = {HashFile(L"ColorPS.spv")};
      if (hooked_hash[0] == 0)
         return SetEvents(Vulkan::Events{.on_draw_or_dispatch = &OnScaledDxvkCall});
      return SetEvents(Vulkan::Events{.on_shader_draw = {{hooked_hash, &OnScaledDraw}}});
   }
   if (effects)
      return InitEffects();
   if (GetEnvironmentVariableA("LUMA_TEST_PASSES", nullptr, 0) != 0)
      return InitPasses();
   if (GetEnvironmentVariableA("LUMA_TEST_UPGRADES", nullptr, 0) != 0)
      UpgradeTargets();
   for (const std::string_view name : TEXTURES)
      Database::RegisterRuntimeTexture(name);
   Database::RegisterRuntimeTexture("test_idle", Database::Invalidation::Idle);
   // A mod's own, which only DisplayTest's composition shader reads
   Database::Register({.name_hash = "TestComposition"_h,
      .name = "TestComposition",
      .kind = Database::Kind::ConstantBuffer,
      .size = sizeof(TEST_COMPOSITION),
      .write = [](std::span<std::byte> destination, const Database::CustomData&, const Database::WriteTarget&) { std::memcpy(destination.data(), TEST_COMPOSITION.data(), sizeof(TEST_COMPOSITION)); }});
#if DEVELOPMENT
   Settings::Register(TEST_SETTINGS);
#endif
   SetEvents(Events{.on_init_device = [](DeviceData& data) {
                if (const VkDevice* created = std::get_if<VkDevice>(&data.device))
                   device = *created;
                else if (ID3D11Device* const* d3d11 = std::get_if<ID3D11Device*>(&data.device))
                   d3d11_device = *d3d11; },
      .on_create_swapchain = &OnCreateSwapchain,
#if DEVELOPMENT
      .on_present = [](DeviceData&, IDXGISwapChain*) {
         if (!Trace::DebugDraw::ShowMvView(mv_debug_view))
            Settings::Set("mv_debug_view", Trace::DebugDraw::MV_VIEW_OFF); },
#endif
      .on_post_present = [](DeviceData&, IDXGISwapChain* swapchain) { post_presents += !swapchain; }});
   if (options.fg.enable)
      return SetEvents(Vulkan::Events{.on_draw_or_dispatch = &OnFrameGenerationCall});
   if (GetEnvironmentVariableA("LUMA_TEST_TRACKING", nullptr, 0) != 0)
      return InitTracking();
   if (uploads) // Passes can be left where there are events
      return SetEvents(Vulkan::Events{.on_draw_or_dispatch = [](const Vulkan::Call&) { return DrawResult::None; },
         .on_map = [](VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, void*) { mapped_buffers++; },
         .on_unmap = [](VkDevice, VkDeviceMemory) { unmapped_buffers++; }});
   // One of DXVK's shaders, that Check.py names by its key
   char key[64] = {};
   if (GetEnvironmentVariableA("LUMA_TEST_KEY", key, sizeof(key)) != 0)
   {
      hooked_hash = {Shaders::DxvkKey::GetHash(key)};
      Shaders::Database::SetDebugName("ByKey", hooked_hash);
      return SetEvents(Vulkan::Events{.on_shader_draw = {{hooked_hash, [](const Vulkan::Call& call) {
                                                             SplitBefore(call);
                                                             const uint32_t hash = call.hashes[size_t(ShaderStage::Pixel)];
                                                             const bool found = Shaders::GetKeyHash(hash) == hooked_hash[0];
                                                             if (static uint32_t calls = 0; found && ++calls <= 20)
                                                             {
                                                                constexpr uint32_t REGISTERS[] = {5};
                                                                std::array<float, 4> color[1] = {};
                                                                const bool has_color = Resources::Database::Vulkan::ReadDxvkConstants(call.command_buffer, ShaderStage::Pixel, hash, REGISTERS, color);
                                                                const VkExtent3D size = Resources::Database::Vulkan::FindDxvkImage(call.command_buffer, ShaderStage::Pixel, hash, 0).GetSize();
                                                                if (calls == 20) // The constants are some frames old
                                                                   Log::Info("ByKey: c5 {} {} {} {}, t0 {}x{}", has_color, color[0][0], color[0][1], color[0][2], size.width, size.height);
                                                             }
                                                             return found ? DrawResult::Skip : DrawResult::None;
                                                          }}}});
   }
   hooked_hash = {HashFile(L"HookedPS.spv")};
   fill_hash = {HashFile(L"FillCS.spv")};
   subpass_hash = {HashFile(L"SubpassPS.spv")};
   kept_hash = {HashFile(L"KeptPS.spv")};
   replaced_hash = {HashFile(L"ReplacedPS.spv")};
   secondary_hash = {HashFile(L"SecondaryPS.spv")};
   SetEvents(Vulkan::Events{.on_copy = [](VkCommandBuffer, const Vulkan::CopyCall&) { return false; }});
   follows_copies = Registry::HasVulkanDrawCallbacks();
   if (hooked_hash[0] == 0)
      SetEvents(Vulkan::Events{.on_draw_or_dispatch = &OnAnyCall});
   else
   {
      Vulkan::Events events = {.on_init_swapchain = &OnInitSwapchain,
         .on_destroy_swapchain = [](VkDevice, VkSwapchainKHR swapchain) { Expect(std::erase(swapchains, swapchain) == 1, "a swapchain is destroyed once"); },
         .on_present = [](VkSwapchainKHR swapchain, VkQueue queue) { presents += swapchain && queue; },
         .on_variant_draw = &OnVariantDraw,
         .on_shader_draw = {{hooked_hash, &OnHookedDraw}, {fill_hash, &OnFill}, {subpass_hash, &OnRefusedDraw}, {kept_hash, &OnKeptDraw}, {secondary_hash, &OnRefusedDraw}, {replaced_hash, &OnReplacedDraw}}};
      if (SplitsCalls()) // Those with an event of their own split in it
         events.on_draw_or_dispatch = &SplitCall;
      SetCommandEvents(events);
      SetEvents(events);
   }
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
