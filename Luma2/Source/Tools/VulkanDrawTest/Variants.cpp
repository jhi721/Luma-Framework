#include "Variants.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "Splits.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/Vulkan/VulkanCommandArena.hpp"
#include "Resources/Vulkan/VulkanHeapTail.hpp"
#include "Resources/Vulkan/VulkanResources.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShaderDxvkBindings.hpp"
#include "Shaders/ShaderInvariants.hpp"
#include "Shaders/ShaderSpirv.hpp"
#include "Shaders/ShaderVariants.hpp"
#include "Shaders/Vulkan/VulkanPurple.hpp"
#include "Shaders/Vulkan/VulkanVariants.hpp"
#include "System/Modules.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"

using namespace Luma;

namespace {
std::vector<uint8_t> ReadCode(const std::string& name)
{
   std::ifstream file(System::Modules::GetPath(nullptr).parent_path() / (name + ".spv"), std::ios::binary);
   return std::vector<uint8_t>((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

bool offered_pixel = false; // The pixel shader of a module whose first entry point is another's

std::optional<std::vector<uint8_t>> Patch(ShaderStage stage, uint32_t, std::span<const uint8_t> code, std::span<const uint8_t>)
{
   offered_pixel |= stage == ShaderStage::Pixel && std::ranges::equal(code, ReadCode("Both"));
   for (const std::string name : {"PatchCS", "UnknownCS"})
   {
      if (std::ranges::equal(code, ReadCode(name)))
         return ReadCode("Patched" + name);
   }
   return std::nullopt;
}

int passes = -1; // Luma's before each call of a shader that reads its textures, of a compute and a pixel one. Negative without.
uint32_t heap_hash = 0; // HeapTexturesCS

// Commands of the module's own, which push over the address of the game's result: another one in the same buffer, where a dispatch that got it writes
void PushOver(const Game::Vulkan::Call& call)
{
   constexpr VkDeviceAddress OTHER = 128;
   VkDeviceAddress target = 0;
   const std::span<const std::byte> pushed = Resources::Database::Vulkan::GetPushConstants(call.command_buffer);
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(call.device);
   if (pushed.size() < sizeof(target) || !Draw::Vulkan::LeaveRenderPass(call.command_buffer))
      return;
   std::memcpy(&target, pushed.data(), sizeof(target));
   target += OTHER;
   const VkPushDataInfoEXT push = {.sType = VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT, .data = {&target, sizeof(target)}};
   dispatch->functions.CmdPushDataEXT(call.command_buffer, &push);
   passes++;
}

Game::DrawResult OnTexturesCall(const Game::Vulkan::Call& call)
{
   SplitBefore(call);
   if (passes < 0)
      return Game::DrawResult::None;
   constexpr uint32_t SIZE = 16;
   constexpr std::array<float, 4> COLOR = {0.5f, 0.25f, 0.125f, 1.f};
   const auto get = [&](uint64_t name, VkImageUsageFlags usage) {
      const auto texture = Resources::Database::GetTexture(call.device, name, SIZE, SIZE, VK_FORMAT_R16G16B16A16_SFLOAT, usage);
      return texture ? Resources::Database::Vulkan::Image(*texture) : Resources::Database::Vulkan::Image{};
   };
   passes += Draw::Vulkan::DispatchCompute(call.command_buffer,
      {.name = "VariantsTest compute",
         .shader = "TrackingTest_CS"_h,
         .inputs = {.constants = std::as_bytes(std::span(COLOR))},
         .outputs = {get("test_uav"_h, VK_IMAGE_USAGE_STORAGE_BIT)},
         .groups = {SIZE / 8, SIZE / 8, 1}});
   passes += Draw::Vulkan::DrawFullscreen(call.command_buffer,
      {.name = "VariantsTest fullscreen",
         .vertex_shader = "Copy_VS"_h,
         .pixel_shader = "DrawTest_PS"_h,
         .inputs = {.constants = std::as_bytes(std::span(COLOR))},
         .target = get("test_rt"_h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT),
         .second_target = get("test_rt_2"_h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)});
   if (call.hashes[size_t(ShaderStage::Compute)] == heap_hash)
      PushOver(call);
   return Game::DrawResult::None;
}

// False when it reads what it can't
bool Survives(void (*run)(const void* context), const void* context)
{
   __try
   {
      run(context);
      return true;
   }
   __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH)
   {
      return false;
   }
}
} // namespace

void InitVariants(Game::Options& options)
{
   options.patching = {.patch_sync = &Patch};
   for (const std::string_view name : {"test_never", "test_sized", "test_uav", "test_rt", "test_rt_2"})
      Resources::Database::RegisterRuntimeTexture(name);
   static std::array<std::array<uint32_t, 1>, 3> hashes; // The events point to them
   Game::Vulkan::Events events;
   for (size_t i = 0; const char* name : {"TexturesCS", "HeapTexturesCS", "TexturesPS"})
   {
      hashes[i] = {Utils::Hash::CRC32(ReadCode(name))};
      events.on_shader_draw.push_back({hashes[i++], &OnTexturesCall});
   }
   heap_hash = hashes[1][0];
   if (SplitsCalls())
      events.on_draw_or_dispatch = &SplitCall;
   Game::SetEvents(events);
}

// Switches Luma's passes before the calls that read its textures. The ones that ran since the last switch.
extern "C" __declspec(dllexport) int LumaVariantsPasses(bool on)
{
   return std::exchange(passes, on ? 0 : -1);
}

// Another test_sized, which what is recorded next reads
extern "C" __declspec(dllexport) bool LumaVariantsSize(VkDevice device, uint32_t width)
{
   const std::vector<float> data(width, 1.f);
   return Resources::Database::GetTexture(device, Utils::Hash::Name("test_sized"), Resources::Database::Vulkan::TextureDesc{.width = width, .height = 1, .format = VK_FORMAT_R32_SFLOAT, .data = std::as_bytes(std::span(data))}).has_value();
}

// The blocks of Luma's descriptors in the game's heaps in use, and why the last call that has none hasn't
extern "C" __declspec(dllexport) uint32_t LumaVariantsHeapBlocks(char* error, size_t size)
{
   const Resources::HeapTail::Vulkan::Stats stats = Resources::HeapTail::Vulkan::GetStats();
   strncpy_s(error, size, stats.error.c_str(), _TRUNCATE);
   return stats.blocks;
}

// Puts one of two views of test_sized in turn into the heaps that are bound, `count` times. Nothing reads them.
extern "C" __declspec(dllexport) bool LumaVariantsSwitchBlocks(VkCommandBuffer commands, uint32_t count)
{
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(commands);
   const Resources::Database::Vulkan::Image texture = Resources::Database::FindResource(dispatch->device, Utils::Hash::Name("test_sized"));
   Tracking::Vulkan::CommandBuffer* recorded = Tracking::Vulkan::FindCommandBuffer(*dispatch, commands);
   Resources::LumaCBuffers::Vulkan::TextureBinding binding = {.binding = Resources::Bindings::VULKAN_FIRST_TEXTURE, .view = texture.view, .layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
   binding.info = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = texture.image,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = VK_FORMAT_R32_SFLOAT,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
   for (uint32_t i = 0; i < count; i++)
   {
      binding.info.components.r = i % 2 == 0 ? VK_COMPONENT_SWIZZLE_IDENTITY : VK_COMPONENT_SWIZZLE_ONE;
      if (!Resources::HeapTail::Vulkan::Write(*dispatch, *recorded, {&binding, 1}, false))
         return false;
   }
   return true;
}

// Whether a command buffer's memory for constants, used again with its two pages, gives none for more than a page and still does for one
extern "C" __declspec(dllexport) bool LumaVariantsArena(VkDevice device)
{
   constexpr size_t PAGE = 64 * 1024;
   Resources::Vulkan::CommandArena arena(std::make_shared<Resources::Vulkan::Owner>(*Hooks::Vulkan::FindDevice(device)));
   const auto fill = [&] {
      const Resources::Vulkan::Constants first = arena.AllocateConstants(PAGE), second = arena.AllocateConstants(PAGE);
      return first.data && second.data && first.buffer != second.buffer;
   };
   if (!fill())
      return false;
   arena.Reset();
   return arena.AllocateConstants(1).data && !arena.AllocateConstants(PAGE + 1).data && arena.AllocateConstants(PAGE).data;
}

extern "C" __declspec(dllexport) bool LumaVariantsOfferedPixel()
{
   return offered_pixel;
}

// Whether the file that replaces the shader is compiled
extern "C" __declspec(dllexport) bool LumaVariantsReady(VkDevice device, const char* name)
{
   const std::shared_ptr<Shaders::Store> store = Shaders::GetStore(device);
   return store && std::ranges::any_of(Shaders::Variants::GetVariants(*store, Utils::Hash::CRC32(ReadCode(name))), [](const auto& variant) { return variant.compiled != nullptr; });
}

// A bit per location the module's entry point of the stage reads and writes. False without one.
extern "C" __declspec(dllexport) bool LumaVariantsReflect(const char* name, bool pixel, uint32_t* inputs, uint32_t* targets)
{
   const std::optional<Shaders::Spirv::Module> module = Shaders::Spirv::Reflect(ReadCode(name), pixel ? ShaderStage::Pixel : ShaderStage::Vertex);
   if (module)
   {
      *inputs = module->inputs;
      *targets = module->render_targets;
   }
   return module.has_value();
}

// Why the module can't replace a shader of DXVK's that has t0, t1 and D3D9's c3 and c4, those `distance` bytes apart. Without a distance they have no names.
extern "C" __declspec(dllexport) void LumaVariantsDxvk(const char* name, uint32_t distance, char* error, size_t size)
{
   using Shaders::DxvkBindings::Layout;
   const Layout::Place place = {.binding = 2};
   Layout layout = {.resources = {{.slot = 0, .binding = 0}, {.slot = 1, .binding = 1}}};
   if (distance)
      layout.constants = {{.first = 3, .count = 1, .place = place}, {.first = 4, .count = 1, .place = place, .offset = distance}};
   else
      layout.unnamed_constants = {.count = 2, .place = place};
   const auto moved = Shaders::DxvkBindings::Apply(Shaders::Spirv::GetWords(ReadCode(name)), layout);
   strncpy_s(error, size, moved ? "" : moved.error().c_str(), _TRUNCATE);
}

#if DEVELOPMENT
// What the trace draws with in place of the game's pipeline, null when it can't
extern "C" __declspec(dllexport) VkPipeline LumaVariantsUnblended(VkDevice device, VkPipeline pipeline)
{
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   const auto unblended = Shaders::Variants::Vulkan::GetUnblended(*dispatch, pipeline, nullptr);
   return unblended && *unblended ? (*unblended)->handle : VK_NULL_HANDLE;
}

// Whether Development's checks let the shader replace the game's
extern "C" __declspec(dllexport) bool LumaVariantsFits(const char* game, const char* name)
{
   const std::vector<uint8_t> original = ReadCode(game);
   Shaders::Database::Track(nullptr, ShaderStage::Pixel, original);
   Shaders::CompiledShader compiled;
   compiled.bytecode = ReadCode(name);
   compiled.stage = Shaders::Spirv::Reflect(compiled.bytecode)->stage;
   return Shaders::Invariants::CheckVariant(Api::Vulkan, Utils::Hash::CRC32(original), name, compiled).empty();
}

// Why the module's pixel shader can't run purple, empty when it can
extern "C" __declspec(dllexport) void LumaVariantsPurple(const char* name, char* error, size_t size)
{
   const auto purple = Shaders::Variants::Vulkan::MakePurple(Shaders::Spirv::GetWords(ReadCode(name)), ShaderStage::Pixel);
   strncpy_s(error, size, purple ? "" : purple.error().c_str(), _TRUNCATE);
}
#endif

// Two render passes or set layouts made alike have one handle, and one of them is destroyed: what Luma has to know of the other yet
extern "C" __declspec(dllexport) void LumaVariantsSharePass(VkDevice device, VkRenderPass pass, const VkRenderPassCreateInfo* info)
{
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   Shaders::Variants::Vulkan::OnCreateRenderPass(*dispatch, pass, *info);
   Shaders::Variants::Vulkan::KeepRenderPass(*dispatch, pass, nullptr);
}

extern "C" __declspec(dllexport) bool LumaVariantsShareSetLayout(VkDevice device, VkDescriptorSetLayout layout, const VkDescriptorSetLayoutCreateInfo* info)
{
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   Shaders::Variants::Vulkan::OnCreateSetLayout(*dispatch, layout, *info);
   Shaders::Variants::Vulkan::OnDestroySetLayout(*dispatch, layout);
   const VkPipelineLayoutCreateInfo pipeline_layout = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &layout};
   return Shaders::Variants::Vulkan::CreateLumaLayout(*dispatch, pipeline_layout, Resources::LumaCBuffers::Vulkan::Model::Buffers).layout != nullptr;
}

// Whether the pipeline gets its replaced shader when it only names its vertex shader, `name`, by an identifier. The driver never saw this one, as
// after it lost its cache.
extern "C" __declspec(dllexport) bool LumaVariantsIdentified(VkDevice device, const VkGraphicsPipelineCreateInfo* info, const char* name)
{
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   constexpr std::string_view IDENTIFIER = "Luma's test";
   const std::vector<uint8_t> code = ReadCode(name);
   const VkShaderModuleCreateInfo module = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = code.size(), .pCode = reinterpret_cast<const uint32_t*>(code.data())};
   Shaders::Variants::Vulkan::OnIdentifyModule(*dispatch, IDENTIFIER, module);
   const VkPipelineShaderStageModuleIdentifierCreateInfoEXT identifier = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_MODULE_IDENTIFIER_CREATE_INFO_EXT,
      .identifierSize = uint32_t(IDENTIFIER.size()),
      .pIdentifier = reinterpret_cast<const uint8_t*>(IDENTIFIER.data())};
   std::vector<VkPipelineShaderStageCreateInfo> stages(info->pStages, info->pStages + info->stageCount);
   stages[0].module = VK_NULL_HANDLE;
   stages[0].pNext = &identifier;
   VkGraphicsPipelineCreateInfo identified = *info;
   identified.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
   identified.pStages = stages.data();
   const auto handle = (VkPipeline)(uintptr_t(-1)); // No other's
   Shaders::Variants::Vulkan::OnCreatePipeline(*dispatch, handle, identified);
   const bool replaced = Shaders::Variants::Vulkan::FindVariant(*dispatch, VK_NULL_HANDLE, VK_PIPELINE_BIND_POINT_GRAPHICS, handle, nullptr) != nullptr;
   Shaders::Variants::Vulkan::OnDestroyPipeline(*dispatch, handle);
   return replaced;
}

// Luma's part of the creation of the pipeline, without the driver's. False when it reads what it can't.
extern "C" __declspec(dllexport) bool LumaVariantsCopy(VkDevice device, const VkGraphicsPipelineCreateInfo* info)
{
   struct Context
   {
      std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch;
      const VkGraphicsPipelineCreateInfo* info;
   };

   const Context context = {Hooks::Vulkan::FindDevice(device), info};
   return Survives(
      [](const void* data) {
         const auto& [dispatch, create_info] = *static_cast<const Context*>(data);
         const auto handle = (VkPipeline)(uintptr_t(-1)); // No other's
         Shaders::Variants::Vulkan::OnCreatePipeline(*dispatch, handle, *create_info);
         Shaders::Variants::Vulkan::OnDestroyPipeline(*dispatch, handle);
      },
      &context);
}
