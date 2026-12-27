#include "Tracking.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "Luma.hpp"
#include "Splits.hpp"
#include "Resources/Vulkan/VulkanSetCopies.hpp"
#include "Settings/Settings.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"
#include "Tracking/Vulkan/VulkanPasses.hpp"
#include "Tracking/Vulkan/VulkanUploads.hpp"
#include "Hooks/Vulkan/VulkanFeatureHooks.hpp"
#include "Utils/Files.hpp"
#include "Utils/Hash.hpp"

using namespace Luma;
using Game::DrawResult;
using Resources::Database::Vulkan::Image;
namespace Database = Resources::Database;
namespace Vk = Tracking::Vulkan;

// ---- What the module records for the app ----

namespace {
TrackingStep step = TrackingStep::None;
TrackingResult result;
Image source; // The app's
std::string described; // The state of the last call
constexpr std::array<float, 4> COLOR = {0.5f, 0.25f, 0.125f, 1.f};
constexpr uint32_t TEXTURE_SIZE = 16;

Image Get(VkDevice device, uint64_t name, VkImageUsageFlags usage)
{
   const auto texture = Database::GetTexture(device, name, TEXTURE_SIZE, TEXTURE_SIZE, VK_FORMAT_R16G16B16A16_SFLOAT, usage);
   return texture ? Image(*texture) : Image{};
}

void Dispatch(VkDevice device, VkCommandBuffer commands, std::span<const Image> sources = {})
{
   result.dispatches += Draw::Vulkan::DispatchCompute(commands,
      {.name = "TrackingTest compute",
         .shader = "TrackingTest_CS"_h,
         .inputs = {.sources = sources, .constants = std::as_bytes(std::span(COLOR))},
         .outputs = {Get(device, "test_uav"_h, VK_IMAGE_USAGE_STORAGE_BIT)},
         .groups = {TEXTURE_SIZE / 8, TEXTURE_SIZE / 8, 1}});
}

// Black and white
Image GetSteps(VkDevice device)
{
   constexpr uint16_t ONE = 0x3C00;
   constexpr std::array<uint16_t, 8> TEXELS = {0, 0, 0, ONE, ONE, ONE, ONE, ONE};
   const auto texture = Database::GetTexture(
      device, "test_steps"_h, Database::Vulkan::TextureDesc{.width = 2, .height = 1, .format = VK_FORMAT_R16G16B16A16_SFLOAT, .data = std::as_bytes(std::span(TEXELS))});
   return texture ? Image(*texture) : Image{};
}

DrawResult CallWithOverrides(const Game::Vulkan::Call& call)
{
   using Draw::Vulkan::BindingOverride;
   using Draw::Vulkan::PushOverride;
   const Image steps = GetSteps(call.device);
   constexpr float FACTOR = 4.f;
   const PushOverride push = {.offset = sizeof(float), .values = std::as_bytes(std::span(&FACTOR, 1))}, never_pushed = {.offset = 64, .values = push.values};
   const BindingOverride changes[] = {
      {.binding = 0, .image = steps, .set = 1, .element = 1}, {.binding = 1, .set = 1, .sampler = Draw::Vulkan::GetSampler(call.device, VK_FILTER_LINEAR)}};
   if (step == TrackingStep::Images)
      return Draw::Vulkan::DrawOriginal(call, std::span(changes).first(1)) ? DrawResult::Replaced : DrawResult::None;
   for (const BindingOverride& change : {BindingOverride{.binding = 0, .image = steps, .set = 1, .element = 2}, BindingOverride{.binding = 0, .image = steps, .set = 2},
           BindingOverride{.binding = 1, .image = steps, .set = 1}})
      result.refusals += !Draw::Vulkan::DrawOriginal(call, {&change, 1});
   result.refusals += !Draw::Vulkan::DrawOriginal(call, {}, {&never_pushed, 1});
   return Draw::Vulkan::DrawOriginal(call, changes, {&push, 1}) ? DrawResult::Replaced : DrawResult::None;
}

DrawResult OnCall(const Game::Vulkan::Call& call)
{
   SplitBefore(call);
   result.calls++;
   if (call.dispatch)
      result.base = call.dispatch->base;
   if (step == TrackingStep::Overrides || step == TrackingStep::Images)
      return CallWithOverrides(call);
   if (const auto recorded = Vk::FindCommandBuffer(*Hooks::Vulkan::FindDevice(call.device), call.command_buffer))
   {
      result.attributes = uint32_t(recorded->state.vertex_attributes.size());
      described = "VkDynamicStates, in the order they're set again:";
      for (const Vk::DynamicState& dynamic : recorded->state.dynamic)
         described += std::format(" {}", uint32_t(dynamic.state));
      described += ", shader objects:";
      for (size_t stage = 0; stage < recorded->state.shader_objects.size(); stage++)
      {
         if (recorded->state.shader_objects[stage])
            described += std::format(" {}", stage);
      }
   }
   if (step == TrackingStep::Passes || step == TrackingStep::Skipped || step == TrackingStep::Fullscreen)
   {
      result.draws += Draw::Vulkan::DrawFullscreen(call.command_buffer,
         {.name = "TrackingTest fullscreen",
            .vertex_shader = "Copy_VS"_h,
            .pixel_shader = "DrawTest_PS"_h,
            .inputs = {.constants = std::as_bytes(std::span(COLOR))},
            .target = Get(call.device, "test_rt"_h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT),
            .second_target = Get(call.device, "test_rt_2"_h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)});
   }
   const Image target = Database::Vulkan::FindBoundTarget(call.command_buffer, 0);
   result.target = target.image;
   Image layer = target;
   layer.range.baseArrayLayer = 1;
   layer.range.layerCount = 1;
   switch (step)
   {
   case TrackingStep::Passes:
   case TrackingStep::Skipped:
   case TrackingStep::Dispatch: Dispatch(call.device, call.command_buffer); break;
   case TrackingStep::Layers: Dispatch(call.device, call.command_buffer, std::array{target, layer}); break;
   case TrackingStep::Target: Dispatch(call.device, call.command_buffer, {&target, 1}); break;
   case TrackingStep::Source: Dispatch(call.device, call.command_buffer, {&source, 1}); break;
   case TrackingStep::OriginalPasses: Dispatch(call.device, call.command_buffer); [[fallthrough]];
   case TrackingStep::Original:
      Shaders::Variants::UseOriginal(call.command_buffer, call.dispatch ? ShaderStage::Compute : ShaderStage::Pixel);
      if (step == TrackingStep::OriginalPasses)
         Dispatch(call.device, call.command_buffer);
      break;
   default: break;
   }
   return step == TrackingStep::Skipped ? DrawResult::Skip : DrawResult::None;
}

VkDevice device = VK_NULL_HANDLE;

// What the events told of the app's objects
std::vector<std::pair<ShaderStage, uint32_t>> shaders;
std::map<uint64_t, Game::Vulkan::ShaderHashes> pipelines;
std::map<uint64_t, uint32_t> shader_objects;
std::string pushed; // Descriptors
constexpr float EDITED_CLEAR = 0.875f;

// The driver's, once it was given what the event left
PFN_vkCreateGraphicsPipelines create_pipelines = nullptr;
PFN_vkCreateBuffer create_buffer = nullptr;
constexpr VkDeviceSize EDITED_SIZE = 1 << 20;
VkImageView edited_view = VK_NULL_HANDLE; // In place of the game's

VkResult VKAPI_CALL RefuseEditedBuffer(VkDevice created, const VkBufferCreateInfo* info, const VkAllocationCallbacks* allocator, VkBuffer* buffer)
{
   return info->size == EDITED_SIZE ? VK_ERROR_OUT_OF_DEVICE_MEMORY : create_buffer(created, info, allocator, buffer);
}

VkResult VKAPI_CALL RefuseEdited(VkDevice created, VkPipelineCache cache, uint32_t count, const VkGraphicsPipelineCreateInfo* infos, const VkAllocationCallbacks* allocator, VkPipeline* made)
{
   if (infos->pColorBlendState->pAttachments->colorWriteMask != 0)
      return create_pipelines(created, cache, count, infos, allocator, made);
   std::fill_n(made, count, VkPipeline(VK_NULL_HANDLE));
   return VK_ERROR_UNKNOWN;
}

// Every other one writes nothing
void EditPipeline(VkDevice, VkGraphicsPipelineCreateInfo& info, const Game::Vulkan::ShaderHashes&, Utils::Vulkan::Arena& arena)
{
   if (step != TrackingStep::Edit && step != TrackingStep::Refused)
      return;
   static uint32_t edited = 0;
   VkPipelineColorBlendStateCreateInfo* blend = arena.Copy(info.pColorBlendState, 1);
   VkPipelineColorBlendAttachmentState* target = arena.Copy(blend->pAttachments, 1);
   target->colorWriteMask = edited++ % 2 ? VK_COLOR_COMPONENT_R_BIT : 0;
   blend->pAttachments = target;
   info.pColorBlendState = blend;
}
} // namespace

void InitTracking()
{
   Game::SetEvents(Game::Events{.on_init_device = [](DeviceData& data) { device = std::get<VkDevice>(data.device); }});
   // BrightPS' target, and TestScaled's
   Resources::Upgrade::SetRules({.formats = {DXGI_FORMAT_R8G8B8A8_UNORM},
      .size_filters = Resources::Upgrade::SizeFilters::CustomSize,
      .custom_sizes = {{TEXTURE_SIZE, TEXTURE_SIZE}},
      .custom_dimensions = {{.filter = {40, 40}, .size = {64, 64}}}});
   Game::Vulkan::Events events = {.on_draw_or_dispatch = &OnCall};
   events.on_draw_while_off = [](VkCommandBuffer) { result.off_calls++; };
   events.on_begin_command_buffer = [](VkCommandBuffer commands, const VkCommandBufferBeginInfo&) {
      result.recordings++;
      if (step == TrackingStep::Begin)
         Dispatch(device, commands);
   };
   events.on_set_vertex_input = [](VkCommandBuffer, std::span<const VkVertexInputBindingDescription2EXT>, std::span<const VkVertexInputAttributeDescription2EXT>) { result.vertex_inputs++; };
   events.on_create_buffer = [](VkDevice, VkBufferCreateInfo& info) {
      if (step == TrackingStep::Edit || step == TrackingStep::Refused)
         info.size = EDITED_SIZE;
   };
   events.on_bind_index_buffer = [](VkCommandBuffer commands, VkBuffer, VkDeviceSize, VkIndexType) {
      if (step == TrackingStep::Event)
         Dispatch(device, commands);
   };
   events.on_push_descriptors = [](VkCommandBuffer, VkPipelineBindPoint bind_point, VkPipelineLayout, uint32_t set, std::span<const VkWriteDescriptorSet> writes) {
      pushed = std::format("{} {} {}", int(bind_point), set, writes.size() == 1 && writes[0].pBufferInfo->buffer ? int(writes[0].descriptorType) : -1);
   };
   events.on_set_viewports = [](VkCommandBuffer, uint32_t, std::span<VkViewport> viewports) {
      if (step == TrackingStep::Edit)
         viewports[0].width /= 2.f;
   };
   events.on_set_scissors = [](VkCommandBuffer, uint32_t, std::span<VkRect2D> scissors) {
      if (step == TrackingStep::Edit)
         scissors[0].extent.height /= 2;
   };
   events.on_begin_render_pass = [](VkCommandBuffer, const VkRenderPassBeginInfo&, std::span<VkClearValue> clear_values) {
      if (step == TrackingStep::Edit)
         clear_values[0].color.float32[0] = EDITED_CLEAR;
   };
   events.on_begin_rendering = [](VkCommandBuffer commands, const VkRenderingInfo&, const Game::Vulkan::RenderingAttachments& attachments) {
      if (step == TrackingStep::Edit)
         attachments.colors[0].clearValue.color.float32[0] = EDITED_CLEAR;
      if (step == TrackingStep::View)
         attachments.colors[0].imageView = edited_view;
      if (step == TrackingStep::Event)
         Dispatch(device, commands);
   };
   events.on_end_command_buffer = [](VkCommandBuffer commands) {
      if (step == TrackingStep::End)
         Dispatch(device, commands);
   };
   events.on_create_shader = [](VkDevice, ShaderStage stage, uint32_t hash, std::span<const uint8_t>) { shaders.emplace_back(stage, hash); };
   events.on_create_graphics_pipeline = &EditPipeline;
   events.on_init_graphics_pipeline = [](VkDevice, const VkGraphicsPipelineCreateInfo&, const Game::Vulkan::ShaderHashes& hashes, VkPipeline pipeline) { pipelines[Vk::ToId(pipeline)] = hashes; };
   events.on_init_compute_pipeline = [](VkDevice, const VkComputePipelineCreateInfo&, uint32_t hash, VkPipeline pipeline) {
      pipelines[Vk::ToId(pipeline)] = {};
      pipelines[Vk::ToId(pipeline)][size_t(ShaderStage::Compute)] = hash;
   };
   events.on_destroy_pipeline = [](VkDevice, VkPipeline pipeline) { pipelines.erase(Vk::ToId(pipeline)); };
   events.on_init_shader_object = [](VkDevice, const VkShaderCreateInfoEXT&, uint32_t hash, VkShaderEXT shader) { shader_objects[Vk::ToId(shader)] = hash; };
   events.on_destroy_shader_object = [](VkDevice, VkShaderEXT shader) { shader_objects.erase(Vk::ToId(shader)); };
   Game::SetEvents(events);
}

namespace {
uint32_t HashShader(const char* name)
{
   std::ifstream file(std::string(name) + ".spv", std::ios::binary);
   const std::vector<uint8_t> code((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
   return Utils::Hash::CRC32(code);
}
} // namespace

// Whether the events told of the pipeline with these shaders alone, null for none
extern "C" __declspec(dllexport) bool LumaTrackingHasPipeline(VkPipeline pipeline, const char* vertex, const char* pixel, const char* compute)
{
   Game::Vulkan::ShaderHashes wanted = {};
   for (const auto& [stage, name] : {std::pair(ShaderStage::Vertex, vertex), std::pair(ShaderStage::Pixel, pixel), std::pair(ShaderStage::Compute, compute)})
      wanted[size_t(stage)] = name ? HashShader(name) : 0;
   const auto found = pipelines.find(Vk::ToId(pipeline));
   return found != pipelines.end() && found->second == wanted;
}

extern "C" __declspec(dllexport) bool LumaTrackingHasShaderObject(VkShaderEXT shader, const char* name)
{
   const auto found = shader_objects.find(Vk::ToId(shader));
   return found != shader_objects.end() && found->second == HashShader(name);
}

// How often the events told of the shader's code since the last call for it
extern "C" __declspec(dllexport) int LumaTrackingShaders(const char* name)
{
   return int(std::erase_if(shaders, [hash = HashShader(name)](const auto& shader) { return shader.second == hash; }));
}

// The last ones: the bind point, the set and the type
extern "C" __declspec(dllexport) const char* LumaTrackingPushed()
{
   return pushed.c_str();
}

extern "C" __declspec(dllexport) void LumaTrackingRefuse(bool refuse)
{
   Hooks::Vulkan::DeviceFunctions& functions = Hooks::Vulkan::FindDevice(device)->functions;
   if (refuse)
   {
      create_pipelines = std::exchange(functions.CreateGraphicsPipelines, &RefuseEdited);
      create_buffer = std::exchange(functions.CreateBuffer, &RefuseEditedBuffer);
   }
   else
   {
      functions.CreateGraphicsPipelines = create_pipelines;
      functions.CreateBuffer = create_buffer;
   }
}

extern "C" __declspec(dllexport) void LumaTrackingSet(TrackingStep next)
{
   step = next;
}

// What Luma brings back after its passes
extern "C" __declspec(dllexport) const char* LumaTrackingState()
{
   return described.c_str();
}

extern "C" __declspec(dllexport) void LumaTrackingView(VkImageView view)
{
   edited_view = view;
}

extern "C" __declspec(dllexport) void LumaTrackingEnable(bool enabled)
{
   Settings::Set(Settings::Core::ENABLED, enabled);
}

// On the thread that presents: the game's shaders, or the replaced ones from the files as they are now
extern "C" __declspec(dllexport) void LumaTrackingLoad(bool load)
{
   load ? Shaders::Load() : Shaders::Unload();
}

// Since the last one
extern "C" __declspec(dllexport) TrackingResult LumaTrackingGet()
{
   return std::exchange(result, {});
}

// In its layout for general use
extern "C" __declspec(dllexport) void LumaTrackingSource(VkImage image, VkFormat format, VkImageUsageFlags usage)
{
   source = {.image = image, .format = format, .extent = {TEXTURE_SIZE, TEXTURE_SIZE, 1}, .range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, .usage = usage, .layout = VK_IMAGE_LAYOUT_GENERAL};
}

// ---- What is followed, with a device that only writes down what it's told ----

namespace {
std::string failed; // A line each
std::string told;
std::vector<VkSubpassDescriptionFlags> created_flags;
std::string created_passes; // The stores of their attachments, and the aspects of their inputs

template <typename Handle>
Handle Fake(uint64_t id)
{
   return (Handle)id;
}

template <typename... Arguments>
void Tell(std::format_string<Arguments...> text, Arguments&&... arguments)
{
   told += std::format(text, std::forward<Arguments>(arguments)...) + "; ";
}

void Expect(const std::string& what, const auto& found, const auto& wanted)
{
   if (found != wanted)
      failed += std::format("{}: {} instead of {}\n", what, found, wanted);
}

struct Device
{
   Hooks::Vulkan::DeviceDispatch dispatch;
   static inline uint64_t made = 0; // No two devices have the same command buffers
   VkCommandBuffer commands = Fake<VkCommandBuffer>(++made), secondary = Fake<VkCommandBuffer>(++made);

   Device()
   {
      dispatch.objects = std::make_shared<Vk::Objects>();
      dispatch.objects->restores = true;
      Hooks::Vulkan::DeviceFunctions& functions = dispatch.functions;
      functions.CmdBindPipeline = [](VkCommandBuffer, VkPipelineBindPoint, VkPipeline pipeline) { Tell("pipeline {}", Vk::ToId(pipeline)); };
      functions.CmdBindDescriptorBuffersEXT = [](VkCommandBuffer, uint32_t, const VkDescriptorBufferBindingInfoEXT*) { Tell("buffers"); };
      functions.CmdSetDescriptorBufferOffsetsEXT = [](VkCommandBuffer, VkPipelineBindPoint bind_point, VkPipelineLayout, uint32_t set, uint32_t, const uint32_t*, const VkDeviceSize* offsets) {
         Tell("{} set {} at {}", bind_point == VK_PIPELINE_BIND_POINT_COMPUTE ? "compute" : bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS ? "graphics"
                                                                                                                                          : "rays",
            set, *offsets);
      };
      functions.CmdBindDescriptorSets = [](VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout, uint32_t, uint32_t, const VkDescriptorSet*, uint32_t, const uint32_t*) { Tell("sets"); };
      functions.CmdBindResourceHeapEXT = [](VkCommandBuffer, const VkBindHeapInfoEXT*) { Tell("resources"); };
      functions.CmdBindSamplerHeapEXT = [](VkCommandBuffer, const VkBindHeapInfoEXT*) { Tell("samplers"); };
      functions.CmdPushDescriptorSet = [](VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout, uint32_t, uint32_t count, const VkWriteDescriptorSet* writes) {
         for (const VkWriteDescriptorSet& write : std::span(writes, count))
         {
            const auto* structures = static_cast<const VkWriteDescriptorSetAccelerationStructureKHR*>(write.pNext);
            Tell("push {}: {}", write.dstBinding,
               structures ? Vk::ToId(*structures->pAccelerationStructures) : write.pBufferInfo ? Vk::ToId(write.pBufferInfo->buffer)
                                                                                               : Vk::ToId(write.pImageInfo->imageView));
         }
      };
      functions.CmdPushConstants = [](VkCommandBuffer, VkPipelineLayout, VkShaderStageFlags, uint32_t, uint32_t, const void*) { Tell("constants"); };
      functions.CmdPushDataEXT = [](VkCommandBuffer, const VkPushDataInfoEXT*) { Tell("data"); };
      functions.CmdBindVertexBuffers2 = [](VkCommandBuffer, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets, const VkDeviceSize* sizes, const VkDeviceSize* strides) {
         for (uint32_t i = 0; i < count; i++)
            Tell("slot {}: {} at {} of {} by {}", first + i, Vk::ToId(buffers[i]), offsets[i], sizes ? sizes[i] : 0, strides[i]);
      };
      functions.CreateRenderPass = [](VkDevice, const VkRenderPassCreateInfo* info, const VkAllocationCallbacks*, VkRenderPass* pass) {
         created_flags.push_back(info->pSubpasses[0].flags);
         for (const VkAttachmentDescription& attachment : std::span(info->pAttachments, info->attachmentCount))
            created_passes += std::format("{} {}, ", int(attachment.storeOp), int(attachment.stencilStoreOp));
         if (const auto* aspects = static_cast<const VkRenderPassInputAttachmentAspectCreateInfo*>(info->pNext))
            created_passes += std::format("aspects {} of {}.{}", aspects->pAspectReferences->aspectMask, aspects->pAspectReferences->subpass, aspects->pAspectReferences->inputAttachmentIndex);
         created_passes += "; ";
         *pass = Fake<VkRenderPass>(created_flags.size());
         return VK_SUCCESS;
      };
      const VkCommandBufferAllocateInfo info = {.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 2};
      const VkCommandBuffer command_buffers[] = {commands, secondary};
      Vk::AddCommandBuffers(*dispatch.objects, info, command_buffers);
   }

   ~Device()
   {
      const VkCommandBuffer command_buffers[] = {commands, secondary};
      Vk::RemoveCommandBuffers(*dispatch.objects, command_buffers);
   }

   Vk::CommandBuffer& Recorded() { return *Vk::FindCommandBuffer(dispatch, commands); }

   Vk::CommandBuffer::State& State() { return Recorded().state; }

   void AddPipeline(uint64_t id, const std::vector<VkDynamicState>& dynamic = {})
   {
      dispatch.objects->pipelines.Add(Fake<VkPipeline>(id), std::make_shared<Vk::Pipeline>(Vk::Pipeline{.handle = Fake<VkPipeline>(id), .dynamic = Vk::DynamicStates(dynamic)}));
   }

   void Bind(uint64_t id) { Vk::OnBindPipeline(dispatch, commands, VK_PIPELINE_BIND_POINT_GRAPHICS, Fake<VkPipeline>(id), nullptr, {}); }

   std::string Restore(VkPipelineBindPoint bind_point = VK_PIPELINE_BIND_POINT_GRAPHICS)
   {
      told.clear();
      Vk::Restore(dispatch, Recorded(), bind_point);
      return std::exchange(told, {});
   }
};

void CheckDynamicState()
{
   Device test;
   const auto set = [&](VkDynamicState state, const char* name) {
      Vk::SetDynamicState(test.State(), state, 0, [name](const Hooks::Vulkan::DeviceFunctions&, VkCommandBuffer) { Tell("{}", name); });
   };
   test.AddPipeline(1, {VK_DYNAMIC_STATE_SCISSOR});
   set(VK_DYNAMIC_STATE_VIEWPORT, "viewport");
   set(VK_DYNAMIC_STATE_SCISSOR, "scissor");
   test.Bind(1);
   set(VK_DYNAMIC_STATE_LINE_WIDTH, "width");
   Expect("dynamic state from before a pipeline without it, and from after it", test.Restore(), std::string("pipeline 1; scissor; width; "));
   set(VK_DYNAMIC_STATE_VIEWPORT, "viewport");
   set(VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, "viewports");
   set(VK_DYNAMIC_STATE_SCISSOR, "scissor");
   set(VK_DYNAMIC_STATE_VIEWPORT, "viewport again");
   set(VK_DYNAMIC_STATE_LINE_WIDTH, "width again");
   Expect("one that others may overlap is last again", test.Restore().ends_with("viewports; viewport again; "), true);
   Expect("one that none does is there once", test.Restore().contains("width again; ") && !test.Restore().contains("width; "), true);
}

void CheckVertexBuffers()
{
   Device test;
   test.AddPipeline(1, {VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE});
   test.AddPipeline(2);
   test.AddPipeline(3, {VK_DYNAMIC_STATE_VERTEX_INPUT_EXT});
   test.Bind(1);
   const auto get_error = [&] { return Vk::GetRestoreError(*test.dispatch.objects, test.Recorded(), VK_PIPELINE_BIND_POINT_GRAPHICS).empty(); };
   Expect("dynamic strides nothing set can be restored", get_error(), false);
   const VkBuffer buffers[] = {Fake<VkBuffer>(10), Fake<VkBuffer>(11), Fake<VkBuffer>(12)};
   constexpr VkDeviceSize OFFSETS[] = {0, 4}, SIZES[] = {64, 128}, STRIDES[] = {16, 32};
   Vk::SetVertexBuffers(test.State(), 0, std::span(buffers).first(2), OFFSETS, SIZES, STRIDES);
   Vk::SetVertexBuffers(test.State(), 1, std::span(buffers).last(1), OFFSETS + 1, nullptr, nullptr);
   Expect("dynamic strides can be restored", get_error(), true);
   Expect("the vertex buffer of a later bind keeps the slot's stride", test.Restore(), std::string("pipeline 1; slot 0: 10 at 0 of 64 by 16; slot 1: 12 at 4 of 0 by 32; "));
   test.Bind(3);
   Expect("the strides with a dynamic vertex input", test.Restore(), std::string("pipeline 3; slot 0: 10 at 0 of 64 by 16; slot 1: 12 at 4 of 0 by 32; "));
   test.Bind(2);
   Expect("a pipeline with strides of its own", test.Restore(), std::string("pipeline 2; "));
}

void CheckDescriptorBuffers()
{
   Device test;
   const auto layout = Fake<VkPipelineLayout>(1);
   const auto set_layout = std::make_shared<Vk::SetLayout>();
   test.dispatch.objects->pipeline_layouts.Add(layout, std::make_shared<Vk::PipelineLayout>(Vk::PipelineLayout{.sets = {set_layout, set_layout}}));
   const VkDescriptorBufferBindingInfoEXT buffer = {.address = 4096};
   Vk::OnBindDescriptorBuffers(test.dispatch, test.commands, {&buffer, 1});
   constexpr uint32_t INDEX = 0;
   constexpr VkDeviceSize FIRST = 64, SECOND = 128, THIRD = 192;
   Vk::OnSetDescriptorBufferOffsets(test.dispatch, test.commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1, {&INDEX, 1}, &FIRST);
   Vk::OnSetDescriptorBufferOffsets(test.dispatch, test.commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, {&INDEX, 1}, &SECOND);
   Vk::OnSetDescriptorBufferOffsets(test.dispatch, test.commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, {&INDEX, 1}, &THIRD);
   Expect("descriptor buffers for compute", test.Restore(VK_PIPELINE_BIND_POINT_COMPUTE), std::string("buffers; graphics set 1 at 64; graphics set 0 at 128; compute set 0 at 192; "));

   Device rays;
   rays.dispatch.objects->pipeline_layouts.Add(layout, std::make_shared<Vk::PipelineLayout>(Vk::PipelineLayout{.sets = {set_layout}}));
   Vk::OnBindDescriptorBuffers(rays.dispatch, rays.commands, {&buffer, 1});
   Vk::OnSetDescriptorBufferOffsets(rays.dispatch, rays.commands, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, layout, 0, {&INDEX, 1}, &FIRST);
   Expect("the offsets for ray tracing after a compute pass", rays.Restore(VK_PIPELINE_BIND_POINT_COMPUTE), std::string("buffers; rays set 0 at 64; "));
}

void CheckHeaps()
{
   Device test;
   Vk::Objects& objects = *test.dispatch.objects;
   const auto layout = Fake<VkPipelineLayout>(1);
   const auto set = Fake<VkDescriptorSet>(1);
   const auto set_layout = std::make_shared<Vk::SetLayout>();
   objects.pipeline_layouts.Add(layout, std::make_shared<Vk::PipelineLayout>(Vk::PipelineLayout{.sets = {set_layout}}));
   const auto bind_set = [&] { Vk::OnBindSets(test.dispatch, test.commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, {&set, 1}, {&set, 1}, {}); };
   const auto bind_heap = [&](bool samplers) { Vk::OnBindHeap(test.dispatch, test.commands, samplers, {.sType = VK_STRUCTURE_TYPE_BIND_HEAP_INFO_EXT, .heapRange = {.address = 4096, .size = 4096}}); };
   constexpr std::array<std::byte, 8> VALUES = {};
   bind_set();
   Vk::OnPushConstants(test.dispatch, test.commands, layout, VK_SHADER_STAGE_ALL, 0, VALUES);
   Expect("a set and constants", test.Restore(), std::string("sets; constants; "));
   bind_heap(false);
   bind_heap(true);
   Expect("heaps take their place", test.Restore(), std::string("resources; samplers; "));
   Vk::OnPushData(test.dispatch, test.commands, 0, VALUES);
   Expect("push data is with the heaps", test.Restore(), std::string("resources; samplers; data; "));
   bind_set();
   Expect("a set takes the place of all three", test.Restore(), std::string("sets; "));

   Vk::OnPushConstants(test.dispatch, test.commands, layout, VK_SHADER_STAGE_ALL, 0, VALUES);
   Vk::OnExecuteCommands(test.dispatch, test.commands, {&test.secondary, 1});
   Expect("nothing is known after a secondary command buffer", test.Restore(), std::string());
}

// The layout is one the game only described
void CheckUnknownLayout()
{
   Device test;
   const auto get_error = [&] { return Vk::GetRestoreError(*test.dispatch.objects, test.Recorded(), VK_PIPELINE_BIND_POINT_COMPUTE).empty(); };
   constexpr std::array<std::byte, 8> VALUES = {};
   Vk::OnPushConstants(test.dispatch, test.commands, Fake<VkPipelineLayout>(1), VK_SHADER_STAGE_ALL, 0, VALUES);
   Expect("constants can be restored", get_error(), true);
   Vk::OnPushConstants(test.dispatch, test.commands, VK_NULL_HANDLE, VK_SHADER_STAGE_ALL, 0, VALUES);
   Expect("constants without a layout can", get_error(), false);

   // A set that is bound without a layout isn't known, and the one before it isn't bound any more
   Device sets;
   Vk::Objects& objects = *sets.dispatch.objects;
   const auto layout = Fake<VkPipelineLayout>(1);
   const auto set_layout = std::make_shared<Vk::SetLayout>();
   set_layout->bindings = {{0, {.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .count = 1}}};
   objects.pipeline_layouts.Add(layout, std::make_shared<Vk::PipelineLayout>(Vk::PipelineLayout{.sets = {set_layout}}));
   const auto buffer = Fake<VkBuffer>(1);
   Vk::AddBuffer(objects, buffer, {.size = 64});
   const auto push = [&](VkPipelineLayout with) {
      const VkDescriptorBufferInfo info = {.buffer = buffer, .range = 16};
      const VkWriteDescriptorSet write = {.descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &info};
      Vk::OnPushDescriptors(sets.dispatch, sets.commands, VK_PIPELINE_BIND_POINT_GRAPHICS, with, 0, {&write, 1}, {});
   };
   push(layout);
   Expect("a pushed descriptor", sets.Restore(), std::string("push 0: 1; "));
   push(VK_NULL_HANDLE);
   Expect("one after it without a layout", sets.Restore(), std::string());
   push(layout);
   Vk::OnBindEmbeddedSamplers(sets.dispatch, sets.commands, VK_PIPELINE_BIND_POINT_GRAPHICS, VK_NULL_HANDLE, 0);
   Expect("embedded samplers without a layout after a pushed descriptor", sets.Restore(), std::string());
   const VkDescriptorBufferBindingInfoEXT descriptors = {.address = 4096};
   Vk::OnBindDescriptorBuffers(sets.dispatch, sets.commands, {&descriptors, 1});
   constexpr uint32_t INDEX = 0;
   constexpr VkDeviceSize OFFSET = 64;
   for (const VkPipelineLayout set : {layout, VkPipelineLayout(VK_NULL_HANDLE)})
      Vk::OnSetDescriptorBufferOffsets(sets.dispatch, sets.commands, VK_PIPELINE_BIND_POINT_GRAPHICS, set, 0, {&INDEX, 1}, &OFFSET);
   Expect("an offset without a layout after one with it", sets.Restore(), std::string("buffers; "));
}

// The game's sets through the layout of a replaced shader, which only AMD's driver needs
void CheckReplacedSets()
{
   constexpr VkPipelineBindPoint GRAPHICS = VK_PIPELINE_BIND_POINT_GRAPHICS;
   const auto layout = Fake<VkPipelineLayout>(1), luma_layout = Fake<VkPipelineLayout>(2);
   const auto set_layout = std::make_shared<Vk::SetLayout>();
   set_layout->dynamic_count = 1;
   const Shaders::Variants::Vulkan::Built variant = {
      .luma_layout = luma_layout, .game_sets = std::make_shared<Shaders::Variants::Vulkan::GameSets>(Shaders::Variants::Vulkan::GameSets{set_layout, set_layout})};
   for (const bool is_amd : {false, true})
   {
      Device test;
      test.dispatch.is_amd_driver = is_amd;
      test.dispatch.functions.CmdBindDescriptorSets = [](VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout bound, uint32_t first, uint32_t, const VkDescriptorSet*, uint32_t count, const uint32_t* offsets) {
         Tell("set {} by {} at {}", first, Vk::ToId(bound), count == 1 ? int(*offsets) : -1);
      };
      // Luma doesn't know the second one, nor that it has an offset
      const VkDescriptorSet sets[] = {Fake<VkDescriptorSet>(1), Fake<VkDescriptorSet>(2)};
      test.dispatch.objects->sets.Add(sets[0], Vk::MakeSet(set_layout));
      constexpr uint32_t OFFSETS[] = {256, 512};
      Vk::OnBindSets(test.dispatch, test.commands, GRAPHICS, layout, 0, sets, sets, OFFSETS);
      const auto bind = [&](const Shaders::Variants::Vulkan::Built* built) {
         told.clear();
         Vk::BindSets(test.dispatch, test.Recorded(), GRAPHICS, built);
         return std::exchange(told, {});
      };
      const std::string driver = is_amd ? "AMD's driver: " : "another driver: ";
      Expect(driver + "the sets of a replaced shader", bind(&variant), std::string(is_amd ? "set 0 by 2 at 256; " : ""));
      Expect(driver + "the layout to bind another set with", Vk::ToId(Vk::GetSetLayout(test.State(), GRAPHICS, test.State().sets[GRAPHICS][0])), is_amd ? 2u : 1u);
      Expect(driver + "the sets of the game's shader after it", bind(nullptr), std::string(is_amd ? "set 0 by 1 at 256; " : ""));
      Expect(driver + "those of the next one", bind(nullptr), std::string());
   }
}

// Which driver it is, on an instance that can't ask for its ID too
void CheckDriver()
{
   static uint32_t vendor;
   static VkDriverId driver; // 0: it doesn't tell
   const PFN_vkGetInstanceProcAddr find = [](VkInstance, const char* name) -> PFN_vkVoidFunction {
      const PFN_vkGetPhysicalDeviceProperties get = [](VkPhysicalDevice, VkPhysicalDeviceProperties* properties) { properties->vendorID = vendor; };
      const PFN_vkGetPhysicalDeviceProperties2 get2 = [](VkPhysicalDevice, VkPhysicalDeviceProperties2* properties) {
         static_cast<VkPhysicalDeviceDriverProperties*>(properties->pNext)->driverID = driver;
      };
      if (std::string_view(name) == "vkGetPhysicalDeviceProperties")
         return reinterpret_cast<PFN_vkVoidFunction>(get);
      return std::string_view(name) == "vkGetPhysicalDeviceProperties2" ? reinterpret_cast<PFN_vkVoidFunction>(get2) : nullptr;
   };
   void* object = &object; // The loader's data, by which Luma finds the instance
   const auto instance = reinterpret_cast<VkInstance>(&object);
   const auto is_amd = [&](uint32_t card, uint32_t version, int id) {
      Hooks::Vulkan::RegisterInstance(instance, find, version, nullptr);
      vendor = card;
      driver = VkDriverId(id);
      return Hooks::Vulkan::IsAmdDriver(reinterpret_cast<VkPhysicalDevice>(&object));
   };
   constexpr uint32_t AMD = 0x1002, NVIDIA = 0x10DE;
   Expect("AMD's driver by its ID", is_amd(AMD, VK_API_VERSION_1_1, VK_DRIVER_ID_AMD_PROPRIETARY), true);
   Expect("AMD's open source one by its ID", is_amd(AMD, VK_API_VERSION_1_1, VK_DRIVER_ID_AMD_OPEN_SOURCE), true);
   Expect("Mesa's for AMD's card", is_amd(AMD, VK_API_VERSION_1_1, VK_DRIVER_ID_MESA_RADV), false);
   Expect("AMD's card when its driver doesn't tell", is_amd(AMD, VK_API_VERSION_1_1, 0), true);
   // Vulkan 1.0 can't ask, whatever the loader gives
   Expect("AMD's card on an instance that can't ask", is_amd(AMD, VK_API_VERSION_1_0, 0), true);
   Expect("NVIDIA's card on one", is_amd(NVIDIA, VK_API_VERSION_1_0, VK_DRIVER_ID_AMD_PROPRIETARY), false);
   Hooks::Vulkan::UnregisterInstance(instance);
}

// A secondary command buffer that writes, which two primary ones execute
void CheckExecutedAgain()
{
   Device test;
   test.dispatch.objects->uploads = std::make_shared<Vk::Uploads>(test.dispatch.objects->mapped);
   Vk::FindCommandBuffer(test.dispatch, test.secondary)->state.uploads = std::make_shared<Vk::UploadRecording>();
   for (const char* const name : {"a command buffer that executes writes knows of them", "so does the next one"})
   {
      Vk::OnBegin(test.dispatch, test.commands, {});
      Expect("a new one has none", test.State().wrote_buffers, false);
      Vk::OnExecuteCommands(test.dispatch, test.commands, {&test.secondary, 1});
      Expect(name, test.State().wrote_buffers, true);
   }
}

void CheckSuspended()
{
   Device test;
   const auto get_error = [&] { return Vk::GetPassError(test.Recorded(), VK_PIPELINE_BIND_POINT_COMPUTE).empty(); };
   Vk::OnBeginRendering(test.dispatch, test.commands, {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .flags = VK_RENDERING_SUSPENDING_BIT, .layerCount = 1});
   Vk::OnEndPass(test.dispatch, test.commands);
   Expect("a pass can run between the parts of a suspended rendering", get_error(), false);
   Vk::OnBeginRendering(test.dispatch, test.commands, {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .flags = VK_RENDERING_RESUMING_BIT, .layerCount = 1});
   Vk::OnEndPass(test.dispatch, test.commands);
   Expect("one can after its last part", get_error(), true);
}

void CheckPushes()
{
   Device test;
   Vk::Objects& objects = *test.dispatch.objects;
   const auto add_layout = [&](uint64_t id, VkDescriptorType type) {
      const auto set = std::make_shared<Vk::SetLayout>();
      set->bindings = {{0, {.type = type, .count = 1}}, {1, {.type = type, .count = 1}}};
      objects.pipeline_layouts.Add(Fake<VkPipelineLayout>(id), std::make_shared<Vk::PipelineLayout>(Vk::PipelineLayout{.sets = {set}}));
   };
   add_layout(1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
   add_layout(2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
   add_layout(3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
   const auto buffer = Fake<VkBuffer>(1);
   Vk::AddBuffer(objects, buffer, {.size = 64});
   const auto push = [&](uint64_t layout, uint32_t binding, VkDescriptorType type) {
      const VkDescriptorBufferInfo info = {.buffer = buffer, .range = 16};
      const VkWriteDescriptorSet write = {.dstBinding = binding, .descriptorCount = 1, .descriptorType = type, .pBufferInfo = &info};
      Vk::OnPushDescriptors(test.dispatch, test.commands, VK_PIPELINE_BIND_POINT_GRAPHICS, Fake<VkPipelineLayout>(layout), 0, {&write, 1}, {});
      return test.State().sets[VK_PIPELINE_BIND_POINT_GRAPHICS][0].set->GetBindings(objects).size();
   };
   push(1, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
   Expect("descriptors pushed with an identical layout", push(2, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER), 2u);
   Expect("descriptors pushed with another layout", push(3, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER), 1u);

   Device nulls;
   const auto layout = Fake<VkPipelineLayout>(1);
   const auto set = std::make_shared<Vk::SetLayout>();
   constexpr VkDescriptorType TYPES[] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER};
   for (uint32_t i = 0; i < std::size(TYPES); i++)
      set->bindings[i] = {.type = TYPES[i], .count = 1};
   nulls.dispatch.objects->pipeline_layouts.Add(layout, std::make_shared<Vk::PipelineLayout>(Vk::PipelineLayout{.sets = {set}}));
   constexpr VkDescriptorBufferInfo NO_BUFFER = {.range = VK_WHOLE_SIZE};
   constexpr VkDescriptorImageInfo NO_IMAGE = {};
   const VkDescriptorBufferInfo unknown = {.buffer = Fake<VkBuffer>(9), .range = 16};
   const auto structure = Fake<VkAccelerationStructureKHR>(5);
   const VkWriteDescriptorSetAccelerationStructureKHR structures = {
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR, .accelerationStructureCount = 1, .pAccelerationStructures = &structure};
   const VkWriteDescriptorSet writes[] = {{.dstBinding = 0, .descriptorCount = 1, .descriptorType = TYPES[0], .pBufferInfo = &NO_BUFFER},
      {.dstBinding = 1, .descriptorCount = 1, .descriptorType = TYPES[1], .pImageInfo = &NO_IMAGE}, {.pNext = &structures, .dstBinding = 2, .descriptorCount = 1, .descriptorType = TYPES[2]},
      {.dstBinding = 3, .descriptorCount = 1, .descriptorType = TYPES[3], .pBufferInfo = &unknown}};
   Vk::OnPushDescriptors(nulls.dispatch, nulls.commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, writes, {});
   Expect("null descriptors and an acceleration structure are pushed again, an unknown buffer isn't", nulls.Restore(), std::string("push 0: 0; push 1: 0; push 2: 5; "));

   constexpr std::array<std::byte, 16> VALUES = {};
   Device constants;
   Vk::OnPushConstants(constants.dispatch, constants.commands, Fake<VkPipelineLayout>(1), VK_SHADER_STAGE_ALL, 0, VALUES);
   Vk::OnPushData(constants.dispatch, constants.commands, 0, std::span(VALUES).first(8));
   Expect("push data after push constants", constants.Restore(), std::string("data; "));
   Expect("the size of the push data", constants.State().push_constants.size(), 8u);
   Vk::OnPushConstants(constants.dispatch, constants.commands, Fake<VkPipelineLayout>(1), VK_SHADER_STAGE_ALL, 0, VALUES);
   Expect("push constants after push data", constants.Restore(), std::string("constants; "));
}

// What a set still has after the game destroyed it, before Luma looked it up
void CheckGone(Device& test)
{
   Vk::Objects& objects = *test.dispatch.objects;
   constexpr VkDescriptorType TYPE = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
   const auto layout = std::make_shared<Vk::SetLayout>();
   layout->bindings = {{0, {.type = TYPE, .count = 3}}, {1, {.type = TYPE, .count = 1}}};
   layout->bindings[1].immutable_samplers = {Vk::MakeSampler({.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO})};
   layout->bindings[1].immutable_mirrors = {nullptr};
   const auto pipeline_layout = Fake<VkPipelineLayout>(2);
   objects.pipeline_layouts.AddAlike(pipeline_layout, std::make_shared<Vk::PipelineLayout>(Vk::PipelineLayout{.sets = {layout}}));
   for (uint64_t id = 1; id <= 2; id++)
   {
      Vk::AddSampler(objects, Fake<VkSampler>(id), {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO});
      objects.image_views.Add(Fake<VkImageView>(id), std::make_shared<Vk::ImageView>(Vk::ImageView{.handle = Fake<VkImageView>(id)}));
   }
   const VkDescriptorImageInfo images[] = {{Fake<VkSampler>(1), Fake<VkImageView>(1)}, {Fake<VkSampler>(1), Fake<VkImageView>(2)}, {Fake<VkSampler>(2), Fake<VkImageView>(1)}};
   const VkDescriptorImageInfo ignored = {Fake<VkSampler>(77), Fake<VkImageView>(1)};
   const VkWriteDescriptorSet writes[] = {{.dstBinding = 0, .descriptorCount = 3, .descriptorType = TYPE, .pImageInfo = images},
      {.dstBinding = 1, .descriptorCount = 1, .descriptorType = TYPE, .pImageInfo = &ignored}};
   Vk::OnPushDescriptors(test.dispatch, test.commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout, 0, writes, {});
   objects.image_views.Remove(Fake<VkImageView>(2));
   objects.samplers.Remove(Fake<VkSampler>(2));
   std::string gone;
   for (const auto& [slot, descriptors] : test.State().sets[VK_PIPELINE_BIND_POINT_COMPUTE][0].set->GetBindings(objects))
   {
      for (const Vk::Descriptor& descriptor : descriptors)
         gone += descriptor.is_gone ? '1' : '0';
   }
   Expect("the descriptors whose view or sampler is gone", gone, std::string("0110"));
   test.AddPipeline(9);
   Vk::OnBindPipeline(test.dispatch, test.commands, VK_PIPELINE_BIND_POINT_COMPUTE, Fake<VkPipeline>(9), nullptr, {});
   Expect("they aren't pushed again", test.Restore(VK_PIPELINE_BIND_POINT_COMPUTE).contains("push 0: 1; push 1: 1; "), true);
}

// A handle that a driver gives to two alike
void CheckAlike(Vk::Objects& objects)
{
   const auto layout = Fake<VkPipelineLayout>(3);
   Vk::AddPipelineLayout(objects, layout, {});
   const std::weak_ptr<Vk::PipelineLayout> first = objects.pipeline_layouts.Find(layout);
   Vk::AddPipelineLayout(objects, layout, {});
   Expect("the first one stays, a thread may be using it", objects.pipeline_layouts.Get(layout) == first.lock().get() && !first.expired(), true);
   objects.pipeline_layouts.Remove(layout);
   Expect("until both are gone", !first.expired() && objects.pipeline_layouts.Get(layout) != nullptr, true);
   objects.pipeline_layouts.Remove(layout);
   Expect("and no longer", first.expired() && objects.pipeline_layouts.Get(layout) == nullptr, true);
}

// The set must know which samplers of Luma's the device got, though they are looked up later
void CheckSamplers(Device& test)
{
   Vk::Objects& objects = *test.dispatch.objects;
   constexpr VkDescriptorType TYPE = VK_DESCRIPTOR_TYPE_SAMPLER;
   constexpr VkSamplerCreateInfo INFO = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
   const auto game = Fake<VkSampler>(5);
   Vk::AddSampler(objects, game, INFO);
   const std::shared_ptr<Vk::Sampler> sampler = objects.samplers.Find(game);
   const std::shared_ptr<const Vk::Sampler> near_one = Vk::MakeSampler(INFO), far_one = Vk::MakeSampler(INFO);
   sampler->mirrors = {{-1.f, near_one}, {-2.f, far_one}};
   Vk::AddSampler(objects, game, INFO);
   Expect("a sampler's upgrades after one alike", objects.samplers.Find(game) == sampler, true);

   const Vk::SamplerSelection first = {&test.dispatch, true, -1.f}, second = {&test.dispatch, true, -2.f};
   const auto layout = std::make_shared<Vk::SetLayout>();
   layout->bindings = {{0, {.type = TYPE, .count = 1}}, {1, {.type = TYPE, .count = 1}}};
   const std::shared_ptr<Vk::DescriptorSet> set = Vk::MakeSet(layout);
   const auto write = [&](uint32_t binding, const Vk::SamplerSelection& selection) {
      const VkDescriptorImageInfo info = {.sampler = game};
      set->Write(objects, VkWriteDescriptorSet{.dstBinding = binding, .descriptorCount = 1, .descriptorType = TYPE, .pImageInfo = &info}, selection);
   };
   Expect("a set without samplers has those of any selection", set->HasSamplersOf(first) && set->HasSamplersOf(second), true);
   write(0, first);
   Expect("one with samplers has those of its own", set->HasSamplersOf(first) && !set->HasSamplersOf(second) && !set->HasSamplersOf({}), true);
   write(1, second);
   Expect("one with two selections isn't known", set->HasSamplersOf(first) || set->HasSamplersOf(second), false);
   const Vk::DescriptorSet::Bindings& bindings = set->GetBindings(objects);
   Expect("each sampler is the one of its write", bindings.at(0)[0].mirror == near_one && bindings.at(1)[0].mirror == far_one, true);
   set->Clear();
   write(0, second);
   Expect("a cleared one is known again", set->HasSamplersOf(second), true);
   const Vk::SamplerSelection inexact = {&test.dispatch, true, -2.f, false};
   write(1, inexact);
   Expect("one that got a sampler of another offset isn't", set->HasSamplersOf(second), false);
   set->Clear();
   write(0, second);
   set->SetDescriptor(objects, 1, 0, {.sampler = sampler, .mirror = near_one});
   Expect("one with a copied descriptor isn't", set->HasSamplersOf(second), false);

   // Something can read a cleared set, before the game allocates it with another layout
   const auto immutable = std::make_shared<Vk::SetLayout>();
   immutable->bindings = {{0, {.type = TYPE, .count = 1, .immutable_samplers = {sampler}, .immutable_mirrors = {nullptr}}}};
   set->Clear();
   set->GetBindings(objects);
   set->SetLayout(immutable);
   const auto& found = set->GetBindings(objects);
   Expect("a set has its new layout's samplers", found.contains(0) && !found.at(0).empty() && found.at(0)[0].sampler == sampler, true);
}

// A copy of a set with another view in each descriptor, as after an image was made again
void CheckCopiedGone()
{
   Device test;
   Vk::Objects& objects = *test.dispatch.objects;
   Hooks::Vulkan::DeviceFunctions& functions = test.dispatch.functions;
   functions.CreateDescriptorPool = [](VkDevice, const VkDescriptorPoolCreateInfo*, const VkAllocationCallbacks*, VkDescriptorPool* pool) {
      *pool = Fake<VkDescriptorPool>(1);
      return VK_SUCCESS;
   };
   functions.DestroyDescriptorPool = [](VkDevice, VkDescriptorPool, const VkAllocationCallbacks*) {};
   functions.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo*, VkDescriptorSet* sets) {
      *sets = Fake<VkDescriptorSet>(2);
      return VK_SUCCESS;
   };
   functions.UpdateDescriptorSets = [](VkDevice, uint32_t count, const VkWriteDescriptorSet* writes, uint32_t copy_count, const VkCopyDescriptorSet*) {
      for (const VkWriteDescriptorSet& write : std::span(writes, count))
         Tell("write {}: sampler {}, view {}", write.dstArrayElement, Vk::ToId(write.pImageInfo->sampler), Vk::ToId(write.pImageInfo->imageView));
      Tell("{} copies", copy_count);
   };
   constexpr VkDescriptorType TYPE = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
   const auto layout = std::make_shared<Vk::SetLayout>();
   layout->bindings = {{0, {.type = TYPE, .count = 2}}};
   layout->pool_sizes = {{TYPE, 2}};
   layout->copy = Fake<VkDescriptorSetLayout>(1);
   const auto view = Fake<VkImageView>(1);
   objects.image_views.Add(view, std::make_shared<Vk::ImageView>(Vk::ImageView{.handle = view}));
   for (uint64_t id = 1; id <= 2; id++)
      Vk::AddSampler(objects, Fake<VkSampler>(id), {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO});
   const std::shared_ptr<Vk::DescriptorSet> set = Vk::MakeSet(layout);
   const VkDescriptorImageInfo images[] = {{Fake<VkSampler>(1), view}, {Fake<VkSampler>(2), view}};
   set->Write(objects, VkWriteDescriptorSet{.descriptorCount = 2, .descriptorType = TYPE, .pImageInfo = images}, {});
   objects.samplers.Remove(Fake<VkSampler>(1));

   const auto edit = [](uint32_t, uint32_t, VkDescriptorType, const Vk::Descriptor& descriptor) -> Resources::Vulkan::SetWrite {
      return {.image = VkDescriptorImageInfo{descriptor.sampler ? descriptor.sampler->handle : VkSampler(VK_NULL_HANDLE), Fake<VkImageView>(9), descriptor.layout}};
   };
   told.clear();
   const auto copy = Resources::Vulkan::CopySet(std::make_shared<Resources::Vulkan::Owner>(test.dispatch), test.dispatch, Fake<VkDescriptorSet>(1), *set, edit);
   Expect("a copy leaves out the descriptor whose sampler is gone", std::exchange(told, {}), std::string("write 1: sampler 2, view 9; 0 copies; "));
}

// A set gets its new layout in place, while another thread may be reading the last one (Objects::sets.GetAll)
void CheckLayoutLock()
{
   Device test;
   Vk::Objects& objects = *test.dispatch.objects;
   const VkDescriptorSetLayout layouts[] = {Fake<VkDescriptorSetLayout>(1), Fake<VkDescriptorSetLayout>(2)};
   for (const VkDescriptorSetLayout layout : layouts)
      objects.set_layouts.AddAlike(layout, std::make_shared<Vk::SetLayout>());
   const auto pool = Fake<VkDescriptorPool>(1);
   const auto handle = Fake<VkDescriptorSet>(1);
   const auto add = [&](const VkDescriptorSetLayout& layout) { Vk::AddSets(objects, {.descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &layout}, &handle); };
   add(layouts[0]);
   // Without a reference, which would keep the set from being used again
   Vk::DescriptorSet* const set = objects.sets.Find(handle).get();
   const Vk::SetLayout* const first = set->layout.get();
   Vk::ResetDescriptorPool(objects, pool);
   std::unique_lock reading(set->mutex);
   std::jthread allocating([&] { add(layouts[1]); });
   constexpr std::chrono::milliseconds LONG_ENOUGH(50); // For the thread to get to the lock
   std::this_thread::sleep_for(LONG_ENOUGH);
   Expect("a set's layout stays while it's read", set->layout.get() == first, true);
   reading.unlock();
   allocating.join();
   Expect("then the same set has the new one", objects.sets.Find(handle).get() == set && set->layout.get() == objects.set_layouts.Get(layouts[1]), true);
}

// The device ignores the sampler of a write in place of an immutable one, so another thread may be destroying it
void CheckDestroyedSampler()
{
   Device test;
   Vk::Objects& objects = *test.dispatch.objects;
   constexpr VkSamplerCreateInfo INFO = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
   constexpr float OFFSET = -1.f;
   const auto game = Fake<VkSampler>(1);
   const Vk::SamplerSelection selection = {&test.dispatch, true, OFFSET};
   const auto add = [&](uint64_t mirror_id) {
      const std::shared_ptr<Vk::Sampler> mirror = Vk::MakeSampler(INFO), sampler = Vk::MakeSampler(INFO);
      mirror->handle = Fake<VkSampler>(mirror_id);
      sampler->handle = game;
      sampler->mirrors = {{OFFSET, mirror}};
      objects.samplers.AddAlike(game, sampler);
   };
   const auto choose = [&] { return Vk::ToId(selection.Choose(game)); };
   add(2);
   choose();
   Expect("the upgrade of a sampler looked up before", choose(), uint64_t(2));
   objects.samplers.Remove(game);
   Expect("a destroyed one has none", choose(), uint64_t(1));
   add(3);
   Expect("one with its handle has its own", choose(), uint64_t(3));
   objects.samplers.Remove(game);

   std::jthread destroying([&](const std::stop_token& stop) {
      while (!stop.stop_requested())
      {
         add(2);
         objects.samplers.Remove(game);
      }
   });
   constexpr uint32_t LOOKUPS = 200'000; // Tens of ms
   uint32_t wrong = 0;
   for (uint32_t i = 0; i < LOOKUPS; i++)
   {
      const uint64_t chosen = choose();
      wrong += chosen != 1 && chosen != 2;
   }
   destroying.request_stop();
   destroying.join();
   Expect("wrong samplers while another thread destroys them", wrong, 0u);
}

// What is known of the game's sets, which are read long after they were written, and whose memory is used again
void CheckSets()
{
   Device test;
   Vk::Objects& objects = *test.dispatch.objects;
   constexpr VkDescriptorType TYPE = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
   const auto add_layout = [&](uint64_t id, uint32_t count) {
      const auto layout = std::make_shared<Vk::SetLayout>();
      layout->bindings = {{0, {.type = TYPE, .count = count}}, {1, {.type = TYPE, .count = count}}};
      objects.set_layouts.Add(Fake<VkDescriptorSetLayout>(id), layout);
      return layout;
   };
   const std::shared_ptr<const Vk::SetLayout> two = add_layout(1, 2);
   const std::shared_ptr<const Vk::SetLayout> hundred = add_layout(2, 100);
   for (uint64_t id = 1; id <= 3; id++)
      Vk::AddBuffer(objects, Fake<VkBuffer>(id), {.size = 64});
   const auto add = [&](uint64_t pool, std::initializer_list<uint64_t> ids, uint64_t layout = 1) {
      std::vector<VkDescriptorSet> sets;
      for (const uint64_t id : ids)
         sets.push_back(Fake<VkDescriptorSet>(id));
      const std::vector layouts(sets.size(), Fake<VkDescriptorSetLayout>(layout));
      Vk::AddSets(objects, {.descriptorPool = Fake<VkDescriptorPool>(pool), .descriptorSetCount = uint32_t(sets.size()), .pSetLayouts = layouts.data()}, sets.data());
   };
   const auto find = [&](uint64_t id) { return objects.sets.Find(Fake<VkDescriptorSet>(id)); };
   const auto write = [&](uint64_t id, uint32_t binding, uint32_t element, uint64_t buffer) {
      const VkDescriptorBufferInfo info = {.buffer = Fake<VkBuffer>(buffer), .range = VK_WHOLE_SIZE};
      const VkWriteDescriptorSet written = {.dstSet = Fake<VkDescriptorSet>(id), .dstBinding = binding, .dstArrayElement = element, .descriptorCount = 1, .descriptorType = TYPE, .pBufferInfo = &info};
      Vk::UpdateSets(objects, {&written, 1}, {}, {});
   };
   const auto describe = [&](const std::shared_ptr<Vk::DescriptorSet>& set) {
      std::string text;
      if (!set)
         return std::string("none");
      for (const auto& [slot, descriptors] : set->GetBindings(objects))
      {
         for (size_t i = 0; i < descriptors.size(); i++)
         {
            if (descriptors[i].buffer)
               text += std::format("{}.{}: {} of {}; ", slot, i, Vk::ToId(descriptors[i].buffer->handle), descriptors[i].range);
         }
      }
      return text;
   };

   add(1, {1, 2, 3});
   write(1, 0, 0, 1);
   write(1, 1, 1, 2);
   Expect("a set's descriptors", describe(find(1)), std::string("0.0: 1 of 64; 1.1: 2 of 64; "));
   write(1, 0, 0, 2);
   write(1, 0, 0, 3);
   Expect("one written twice after a read", describe(find(1)), std::string("0.0: 3 of 64; 1.1: 2 of 64; "));
   write(2, 1, 0, 1);
   write(2, 0, 2, 2);
   Expect("one written by its place from an earlier binding", describe(find(2)), std::string("1.0: 2 of 64; "));
   write(2, 0, 2, 3);
   write(2, 1, 0, 1);
   write(2, 0, 2, 2);
   Expect("and by both in turns", describe(find(2)), std::string("1.0: 2 of 64; "));

   write(3, 0, 0, 1);
   write(3, 0, 1, 2);
   Vk::RemoveBuffer(objects, Fake<VkBuffer>(1));
   Vk::AddBuffer(objects, Fake<VkBuffer>(1), {.size = 128});
   Expect("a buffer with the handle of one destroyed since the write", describe(find(3)), std::string("0.1: 2 of 64; "));
   write(3, 0, 0, 1);
   Expect("and once it's written", describe(find(3)), std::string("0.0: 1 of 128; 0.1: 2 of 64; "));
   write(3, 0, 0, 2);
   const std::shared_ptr<const Vk::Buffer> first = objects.buffers.Find(Fake<VkBuffer>(2));
   Vk::AddBuffer(objects, Fake<VkBuffer>(2), {.size = 64});
   Expect("a buffer whose handle another one got is known to be gone", first->is_removed.load() && !objects.buffers.Find(Fake<VkBuffer>(2))->is_removed.load(), true);
   Vk::RemoveBuffer(objects, Fake<VkBuffer>(2));
   Expect("a handle that two alike had, after one is gone", describe(find(3)), std::string("0.0: 2 of 64; 0.1: 2 of 64; "));

   const VkCopyDescriptorSet copy = {.srcSet = Fake<VkDescriptorSet>(3), .srcBinding = 0, .srcArrayElement = 1, .dstSet = Fake<VkDescriptorSet>(1), .dstBinding = 0, .dstArrayElement = 1, .descriptorCount = 1};
   Vk::UpdateSets(objects, {}, {&copy, 1}, {});
   Expect("a copied descriptor", describe(find(1)), std::string("0.0: 3 of 64; 0.1: 2 of 64; 1.1: 2 of 64; "));

   const VkDescriptorSet removed = Fake<VkDescriptorSet>(1);
   Vk::RemoveSets(objects, Fake<VkDescriptorPool>(1), {&removed, 1});
   Expect("a set the game freed", describe(find(1)), std::string("none"));
   Expect("the others of its pool", describe(find(2)) + describe(find(3)), std::string("1.0: 2 of 64; 0.0: 2 of 64; 0.1: 2 of 64; "));
   add(1, {4});
   Expect("one in its place", describe(find(4)), std::string());
   const VkDescriptorSet both[] = {Fake<VkDescriptorSet>(4), Fake<VkDescriptorSet>(3)};
   Vk::RemoveSets(objects, Fake<VkDescriptorPool>(1), both);
   Expect("the last ones freed", describe(find(4)) + describe(find(3)) + describe(find(2)), std::string("nonenone1.0: 2 of 64; "));

   const std::shared_ptr<Vk::DescriptorSet> kept = find(2);
   add(1, {5});
   write(5, 0, 0, 2);
   Vk::ResetDescriptorPool(objects, Fake<VkDescriptorPool>(1));
   Expect("a set of a reset pool that something still has", describe(kept), std::string("1.0: 2 of 64; "));
   add(1, {2, 5});
   Expect("those with the handles after the reset", describe(find(2)) + describe(find(5)), std::string());
   Expect("the one that something has isn't used again", find(2) != kept, true);
   write(5, 0, 0, 2);
   const Vk::DescriptorSet* const last = find(5).get();
   Vk::ResetDescriptorPool(objects, Fake<VkDescriptorPool>(1));
   add(1, {2, 5});
   Expect("one that nothing has is", find(5).get() == last, true);
   Expect("empty", describe(find(5)), std::string());

   Vk::ResetDescriptorPool(objects, Fake<VkDescriptorPool>(1));
   add(1, {2, 5}, 2);
   Expect("one with another layout", find(5)->layout == hundred, true);
   // Only 64 writes wait for a read
   add(1, {6}, 2);
   const auto read = [&](uint64_t id, uint32_t binding) {
      const std::optional<Vk::Descriptor> descriptor = find(id)->Read(objects, binding, 0);
      return descriptor && descriptor->buffer ? Vk::ToId(descriptor->buffer->handle) : 0;
   };
   for (uint32_t i = 0; i < 65; i++)
      write(2, 0, i, i == 64 ? 1 : 3);
   Expect("the first one of an array of 65", read(2, 0), uint64_t(3));
   for (uint32_t i = 0; i < 64; i++)
      write(6, 1, i, 3);
   write(6, 0, 3, 1);
   Expect("one never written, of an array written after 64 others", read(6, 0), uint64_t(0));
   for (uint32_t i = 0; i < 200; i++)
      write(5, 0, i, 3);
   size_t count = 0;
   for (const auto& [slot, descriptors] : find(5)->GetBindings(objects))
      count += std::ranges::count_if(descriptors, [](const Vk::Descriptor& descriptor) { return descriptor.buffer != nullptr; });
   Expect("many writes without a read", count, size_t(200));
   Vk::ResetDescriptorPool(objects, Fake<VkDescriptorPool>(1));
   Vk::AddOwnSet(objects, Fake<VkDescriptorSet>(5), Vk::MakeSet(two));
   objects.sets.Remove(Fake<VkDescriptorSet>(5));
   Expect("a copy of Luma's with the handle of a reset one, once it's gone", describe(find(5)), std::string("none"));
   add(1, {2, 5});
   Expect("the game's with it again", describe(find(5)), std::string());
   Vk::RemoveDescriptorPool(objects, Fake<VkDescriptorPool>(1));
   Expect("the sets of a destroyed pool", describe(find(2)) + describe(find(5)), std::string("nonenone"));

   // A push goes on with the last one's descriptors, but what a call was recorded with stays
   const auto layout = Fake<VkPipelineLayout>(1);
   objects.pipeline_layouts.Add(layout, std::make_shared<Vk::PipelineLayout>(Vk::PipelineLayout{.sets = {two}}));
   const auto push = [&](uint32_t binding, uint64_t buffer) -> const std::shared_ptr<Vk::DescriptorSet>& {
      const VkDescriptorBufferInfo info = {.buffer = Fake<VkBuffer>(buffer), .range = VK_WHOLE_SIZE};
      const VkWriteDescriptorSet written = {.dstBinding = binding, .descriptorCount = 1, .descriptorType = TYPE, .pBufferInfo = &info};
      Vk::OnPushDescriptors(test.dispatch, test.commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, {&written, 1}, {});
      return test.State().sets[VK_PIPELINE_BIND_POINT_GRAPHICS][0].set;
   };
   push(0, 1);
   const std::shared_ptr<Vk::DescriptorSet> recorded = push(1, 2);
   Expect("the second push", describe(push(0, 3)), std::string("0.0: 3 of 64; 1.0: 2 of 64; "));
   Expect("the one a call was recorded with", describe(recorded), std::string("0.0: 1 of 128; 1.0: 2 of 64; "));
   CheckGone(test);
   CheckAlike(objects);
   CheckSamplers(test);
   CheckCopiedGone();
   CheckLayoutLock();
   CheckDestroyedSampler();
}

void CheckLayouts()
{
   Device test;
   const auto image = Fake<VkImage>(1);
   constexpr VkImageSubresourceRange RANGE = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
   const auto get_barrier = [&](VkImageLayout from, VkImageLayout to) { return VkImageMemoryBarrier{.oldLayout = from, .newLayout = to, .image = image, .subresourceRange = RANGE}; };
   const auto find = [&] { return uint32_t(Vk::FindLayout(*test.dispatch.objects, test.State(), image, RANGE).value_or(VK_IMAGE_LAYOUT_UNDEFINED)); };
   const VkImageMemoryBarrier moved = get_barrier(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
   Vk::OnBarriers(test.dispatch, test.secondary, {&moved, 1});
   Vk::OnExecuteCommands(test.dispatch, test.commands, {&test.secondary, 1});
   Expect("the layout a secondary command buffer left an image in", find(), uint32_t(VK_IMAGE_LAYOUT_GENERAL));
   const VkImageMemoryBarrier kept = get_barrier(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_UNDEFINED);
   Vk::OnBarriers(test.dispatch, test.commands, {&kept, 1});
   Expect("the layout after a barrier that doesn't tell it", find(), uint32_t(VK_IMAGE_LAYOUT_GENERAL));
}

void CheckRenderPasses()
{
   Device test;
   Vk::Objects& objects = *test.dispatch.objects;
   constexpr VkSubpassDescriptionFlags FLAGS = VK_SUBPASS_DESCRIPTION_SHADER_RESOLVE_BIT_QCOM;
   constexpr VkAttachmentReference USED = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, UNUSED = {VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED};
   const auto add = [&](uint64_t id, std::vector<VkAttachmentReference> colors) {
      constexpr VkAttachmentDescription ATTACHMENT = {.format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT, .finalLayout = VK_IMAGE_LAYOUT_GENERAL};
      const VkSubpassDescription subpass = {.flags = FLAGS, .colorAttachmentCount = uint32_t(colors.size()), .pColorAttachments = colors.data()};
      const VkRenderPassCreateInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1, .pAttachments = &ATTACHMENT, .subpassCount = 1, .pSubpasses = &subpass};
      Vk::AddRenderPass(objects, Fake<VkRenderPass>(id), info);
      return objects.render_passes.Find(Fake<VkRenderPass>(id))->compatibility;
   };
   const uint64_t compatibility = add(1, {USED});
   Expect("a pass with an unused reference at the end is compatible", add(2, {USED, UNUSED}) == compatibility, true);
   Expect("one with it at the start is", add(3, {UNUSED, USED}) == compatibility, false);

   objects.event_passes.insert(compatibility);
   const auto view = std::make_shared<Vk::ImageView>(Vk::ImageView{.image = std::make_shared<Vk::Image>()});
   // Whether it is split, at its first time
   const auto begin = [&](uint64_t id, std::vector<std::shared_ptr<const Vk::ImageView>> views) {
      objects.framebuffers.Remove(Fake<VkFramebuffer>(1));
      objects.framebuffers.Add(Fake<VkFramebuffer>(1), std::make_shared<Vk::Framebuffer>(Vk::Framebuffer{.views = std::move(views)}));
      Vk::OnBegin(test.dispatch, test.commands, {});
      Vk::OnBeginRenderPass(test.dispatch, test.commands, {.renderPass = Fake<VkRenderPass>(id), .framebuffer = Fake<VkFramebuffer>(1)}, VK_SUBPASS_CONTENTS_INLINE);
      created_flags.clear();
      created_passes.clear();
      Vk::GetPassToBegin(test.dispatch, test.commands, Fake<VkRenderPass>(id));
      return !created_passes.empty();
   };
   Expect("a pass with an image Luma doesn't know is split", begin(1, {std::make_shared<Vk::ImageView>()}) || begin(1, {nullptr}), false);
   begin(1, {view});
   Expect("the subpass' flags in the passes that split it", created_flags == std::vector{FLAGS, FLAGS}, true);

   // Depth that's only read, and one attachment that may share its memory with another
   const auto add_depth = [&](uint64_t id, VkImageLayout layout, VkAttachmentStoreOp store, VkAttachmentDescriptionFlags flags) {
      const VkAttachmentDescription attachment = {.flags = flags, .format = VK_FORMAT_D32_SFLOAT_S8_UINT, .samples = VK_SAMPLE_COUNT_1_BIT, .storeOp = store, .stencilStoreOp = store, .finalLayout = layout};
      const VkAttachmentDescription attachments[] = {attachment, attachment};
      const VkAttachmentReference depth = {0, layout}, input = {1, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      const VkSubpassDescription subpass = {.inputAttachmentCount = 1, .pInputAttachments = &input, .pDepthStencilAttachment = &depth};
      const VkRenderPassCreateInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 2, .pAttachments = attachments, .subpassCount = 1, .pSubpasses = &subpass};
      Vk::AddRenderPass(objects, Fake<VkRenderPass>(id), info);
      objects.event_passes.insert(objects.render_passes.Find(Fake<VkRenderPass>(id))->compatibility);
      return begin(id, {view, view});
   };
   constexpr int STORE = VK_ATTACHMENT_STORE_OP_STORE, NONE = VK_ATTACHMENT_STORE_OP_NONE;
   const auto get_stores = [](int depth, int stencil, int input) {
      const std::string stores = std::format("{} {}, {} {}, ; ", depth, stencil, input, input);
      return stores + stores;
   };
   add_depth(4, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL, VK_ATTACHMENT_STORE_OP_NONE, 0);
   Expect("the stores of a depth that's only read", created_passes, get_stores(NONE, STORE, NONE));
   add_depth(5, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_ATTACHMENT_STORE_OP_NONE, 0);
   Expect("those of one that's written", created_passes, get_stores(STORE, STORE, NONE));
   add_depth(6, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_ATTACHMENT_STORE_OP_DONT_CARE, 0);
   Expect("those the game doesn't care for", created_passes, get_stores(STORE, STORE, STORE));
   Expect("a pass whose attachments may share memory is split", add_depth(7, VK_IMAGE_LAYOUT_GENERAL, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_DESCRIPTION_MAY_ALIAS_BIT), false);

   // The same with dynamic rendering
   const auto get_rendering_stores = [&](VkImageLayout layout) {
      const VkRenderingAttachmentInfo attachment = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageLayout = layout, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_NONE};
      const VkRenderingInfo info = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &attachment, .pDepthAttachment = &attachment, .pStencilAttachment = &attachment};
      const VkRenderingInfo* const begun = Vk::GetRenderingToBegin(test.dispatch, test.commands, &info);
      return std::format("{} {} {}", int(begun->pColorAttachments->storeOp), int(begun->pDepthAttachment->storeOp), int(begun->pStencilAttachment->storeOp));
   };
   Expect("the stores of a rendering whose stencil is only read", get_rendering_stores(VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL), std::format("{} {} {}", STORE, STORE, NONE));

   // An input of which the shader reads the depth alone
   const VkAttachmentDescription2 attachment = {.sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, .format = VK_FORMAT_D32_SFLOAT_S8_UINT, .samples = VK_SAMPLE_COUNT_1_BIT, .finalLayout = VK_IMAGE_LAYOUT_GENERAL};
   for (const VkImageAspectFlags read : std::initializer_list<VkImageAspectFlags>{VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT})
   {
      const VkAttachmentReference2 input = {.sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, .layout = VK_IMAGE_LAYOUT_GENERAL, .aspectMask = read};
      const VkSubpassDescription2 subpass = {.sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2, .inputAttachmentCount = 1, .pInputAttachments = &input};
      const VkRenderPassCreateInfo2 info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2, .attachmentCount = 1, .pAttachments = &attachment, .subpassCount = 1, .pSubpasses = &subpass};
      const uint64_t id = 8 + read;
      Vk::AddRenderPass(objects, Fake<VkRenderPass>(id), info);
      objects.event_passes.insert(objects.render_passes.Find(Fake<VkRenderPass>(id))->compatibility);
      begin(id, {view});
      const std::string one = read == VK_IMAGE_ASPECT_DEPTH_BIT ? "0 0, aspects 2 of 0.0; " : "0 0, ; ";
      Expect("what the shaders read of an input", created_passes, one + one);
   }
}

template <typename Function>
bool Crashes(const Function& function)
{
   __try
   {
      function();
      return false;
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return true;
   }
}

// Vulkan let the pointers to the states that a pipeline doesn't use be garbage until 2023
void CheckPipelines()
{
   Device test;
   Vk::Objects& objects = *test.dispatch.objects;
   constexpr VkAttachmentReference UNUSED = {VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED}, USED = {0, VK_IMAGE_LAYOUT_GENERAL};
   constexpr VkAttachmentDescription ATTACHMENT = {.format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT};
   const VkSubpassDescription subpasses[] = {{.colorAttachmentCount = 1, .pColorAttachments = &UNUSED, .pDepthStencilAttachment = &UNUSED}, {.colorAttachmentCount = 1, .pColorAttachments = &USED}, {.pDepthStencilAttachment = &USED}};
   Vk::AddRenderPass(objects, Fake<VkRenderPass>(1), VkRenderPassCreateInfo{.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1, .pAttachments = &ATTACHMENT, .subpassCount = 3, .pSubpasses = subpasses});
   const auto* const garbage_depth = reinterpret_cast<const VkPipelineDepthStencilStateCreateInfo*>(uintptr_t(16));
   const auto* const garbage_blend = reinterpret_cast<const VkPipelineColorBlendStateCreateInfo*>(uintptr_t(16));
   constexpr VkPipelineColorBlendAttachmentState TARGET = {.colorWriteMask = 15};
   const VkPipelineColorBlendStateCreateInfo blend = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &TARGET};
   const VkPipelineDepthStencilStateCreateInfo depth = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .depthTestEnable = VK_TRUE};
   uint64_t id = 0;
   // What is known of it then
   const auto add = [&](VkGraphicsPipelineCreateInfo info) -> std::string {
      info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
      const auto pipeline = Fake<VkPipeline>(++id);
      if (Crashes([&] { Vk::AddPipeline(objects, pipeline, info, false); }))
         return "a crash";
      const std::shared_ptr<const Vk::Pipeline> added = objects.pipelines.Find(pipeline);
      return std::format("{} targets, depth {}", added->blend.targets.size(), added->state.depth_stencil.depthTestEnable);
   };
   const std::string none = "0 targets, depth 0", colors = "1 targets, depth 0", depths = "0 targets, depth 1";
   const auto pass = Fake<VkRenderPass>(1);
   Expect("a subpass without attachments", add({.pDepthStencilState = garbage_depth, .pColorBlendState = garbage_blend, .renderPass = pass, .subpass = 0}), none);
   Expect("one with colors", add({.pDepthStencilState = garbage_depth, .pColorBlendState = &blend, .renderPass = pass, .subpass = 1}), colors);
   Expect("one with depth", add({.pDepthStencilState = &depth, .pColorBlendState = garbage_blend, .renderPass = pass, .subpass = 2}), depths);
   VkFormat format = VK_FORMAT_UNDEFINED;
   VkPipelineRenderingCreateInfo rendering = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &format};
   Expect("a rendering without attachments", add({.pNext = &rendering, .pDepthStencilState = garbage_depth, .pColorBlendState = garbage_blend}), none);
   Expect("one without formats", add({.pDepthStencilState = garbage_depth, .pColorBlendState = garbage_blend}), none);
   format = VK_FORMAT_R8G8B8A8_UNORM;
   Expect("a rendering with colors", add({.pNext = &rendering, .pDepthStencilState = garbage_depth, .pColorBlendState = &blend}), colors);
   format = VK_FORMAT_UNDEFINED;
   rendering.stencilAttachmentFormat = VK_FORMAT_S8_UINT;
   Expect("a rendering with stencil", add({.pNext = &rendering, .pDepthStencilState = &depth, .pColorBlendState = garbage_blend}), depths);
   // The blending of the targets is ignored when all of it is dynamic
   constexpr VkDynamicState BLENDING[] = {VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT, VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT, VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT};
   const VkPipelineDynamicStateCreateInfo dynamic = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 3, .pDynamicStates = BLENDING};
   VkPipelineColorBlendStateCreateInfo dynamic_blend = blend;
   dynamic_blend.pAttachments = reinterpret_cast<const VkPipelineColorBlendAttachmentState*>(uintptr_t(16));
   Expect("dynamic blending", add({.pColorBlendState = &dynamic_blend, .pDynamicState = &dynamic, .renderPass = pass, .subpass = 1}), none);
   // One that doesn't say which parts it has has none
   const auto* const garbage_dynamic = reinterpret_cast<const VkPipelineDynamicStateCreateInfo*>(uintptr_t(16));
   Expect("a library without parts",
      add({.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR, .pDepthStencilState = garbage_depth, .pColorBlendState = garbage_blend, .pDynamicState = garbage_dynamic, .renderPass = pass, .subpass = 1}), none);
}

// The descriptors of a driver that has an address in each: none are alike
void CheckDescriptorMemory()
{
   Device test;
   Vk::Objects& objects = *test.dispatch.objects;
   constexpr uint32_t COUNT = 20'000, KEPT = 100;
   const auto image = std::make_shared<Vk::Image>(Vk::Image{.handle = Fake<VkImage>(1)});
   objects.images.Add(image->handle, image);
   std::vector<std::weak_ptr<Vk::ImageView>> views;
   std::vector<uint64_t> memory(COUNT);
   for (uint32_t i = 0; i < COUNT; i++)
   {
      const auto handle = Fake<VkImageView>(i + 1);
      const auto view = std::make_shared<Vk::ImageView>(Vk::ImageView{.handle = handle, .image = image});
      objects.image_views.Add(handle, view);
      views.push_back(view);
      memory[i] = i + 1;
      const VkDescriptorImageInfo image_info = {.imageView = handle};
      Vk::AddDescriptor(objects, {.type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .data = {.pSampledImage = &image_info}}, std::as_bytes(std::span(&memory[i], 1)));
      if (i >= KEPT)
         objects.image_views.Remove(handle);
   }
   const auto left = std::ranges::count_if(views, [](const auto& view) { return !view.expired(); });
   Expect("the views that the descriptors keep are few", left < 10'000, true);
   const auto buffer = Fake<VkBuffer>(1);
   Vk::AddBuffer(objects, buffer, {.size = COUNT * sizeof(uint64_t)});
   Vk::BindBuffer(objects, buffer, Fake<VkDeviceMemory>(1), 0);
   Vk::MapMemory(objects, Fake<VkDeviceMemory>(1), 0, VK_WHOLE_SIZE, memory.data());
   objects.descriptors.AddBuffer(objects.buffers.Find(buffer), 4096);
   uint32_t found = 0;
   for (uint32_t i = 0; i < KEPT; i++)
   {
      const std::optional<Vk::Descriptor> read = objects.descriptors.ReadDescriptor(VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 4096 + i * sizeof(uint64_t));
      found += read && read->image && read->image->handle == Fake<VkImageView>(i + 1);
   }
   Expect("those of the views that are there", found, KEPT);
}

void CheckObjects()
{
   Device first, second;
   std::array<std::byte, 16> memories[] = {{std::byte(1)}, {std::byte(2)}};
   const auto memory = Fake<VkDeviceMemory>(1);
   const auto buffer = Fake<VkBuffer>(1);
   for (size_t i = 0; i < 2; i++)
   {
      Vk::Objects& objects = *(i == 0 ? first : second).dispatch.objects;
      Vk::AddBuffer(objects, buffer, {.size = 16});
      Vk::BindBuffer(objects, buffer, memory, 0);
      Vk::MapMemory(objects, memory, 0, VK_WHOLE_SIZE, memories[i].data());
   }
   const auto read = [&](Device& test) {
      const std::vector<std::byte> bytes = Vk::ReadMapped(*test.dispatch.objects->buffers.Find(buffer), 0, 1);
      return bytes.empty() ? 0 : int(bytes[0]);
   };
   Expect("the memory of a device whose handle another one has too", read(first), 1);
   Vk::UnmapMemory(*second.dispatch.objects, memory);
   Expect("the same after the other one unmapped its own", read(first), 1);
   Expect("unmapped memory", read(second), 0);

   // The driver gave two pipelines the same handle
   first.AddPipeline(1);
   first.AddPipeline(1);
   Vk::RemovePipeline(*first.dispatch.objects, Fake<VkPipeline>(1));
   Expect("a pipeline whose handle was destroyed once of twice", first.dispatch.objects->pipelines.Find(Fake<VkPipeline>(1)) != nullptr, true);
   Vk::RemovePipeline(*first.dispatch.objects, Fake<VkPipeline>(1));
   Expect("a pipeline destroyed as often as it was made", first.dispatch.objects->pipelines.Find(Fake<VkPipeline>(1)) != nullptr, false);
}

void CheckSurfaces()
{
   const auto first = Fake<VkSurfaceKHR>(1), second = Fake<VkSurfaceKHR>(2);
   Hooks::Vulkan::RegisterSurface(first, Fake<HWND>(10));
   Hooks::Vulkan::RegisterSurface(second, Fake<HWND>(20));
   Expect("the window of the last surface", uint64_t(Hooks::Vulkan::GetLastSurfaceWindow()), 20u);
   Hooks::Vulkan::UnregisterSurface(second);
   Expect("the one once that surface is destroyed", uint64_t(Hooks::Vulkan::GetLastSurfaceWindow()), 10u);
   Hooks::Vulkan::UnregisterSurface(first);
   Expect("the one without surfaces", uint64_t(Hooks::Vulkan::GetLastSurfaceWindow()), 0u);
}

// The disk takes nothing: a lock on the file's bytes stands for a full one
void CheckFiles()
{
   const std::filesystem::path path = std::filesystem::path(L"TrackingTest.txt");
   constexpr std::string_view OLD = "old", NEW = "new";
   Expect("a file is written", Utils::Files::WriteAtomically(path, OLD).value(), 0);
   std::filesystem::path temporary = path;
   temporary += std::format(L".{}.tmp", GetCurrentThreadId());
   const HANDLE file = CreateFileW(temporary.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
   Expect("the bytes are locked", file != INVALID_HANDLE_VALUE && LockFile(file, 0, 0, 1024, 0), true);
   const std::error_code error = Utils::Files::WriteAtomically(path, NEW);
   CloseHandle(file);
   Expect("a file that can't be written is an error", error == std::errc::io_error, true);
   std::ifstream stream(path);
   Expect("the old one stays", std::string((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>()), std::string(OLD));
   Expect("the unfinished one stays", std::filesystem::exists(temporary), false);
}
} // namespace

// A line for each failure
extern "C" __declspec(dllexport) const char* LumaTrackingCheck()
{
   failed.clear();
   CheckDynamicState();
   CheckVertexBuffers();
   CheckDescriptorBuffers();
   CheckHeaps();
   CheckUnknownLayout();
   CheckReplacedSets();
   CheckDriver();
   CheckExecutedAgain();
   CheckSuspended();
   CheckPushes();
   CheckSets();
   CheckLayouts();
   CheckRenderPasses();
   CheckPipelines();
   CheckDescriptorMemory();
   CheckObjects();
   CheckSurfaces();
   CheckFiles();
   return failed.c_str();
}

// The game's commands with functions of the driver's that only tell what they got: the device needs none of their extensions. In a recording with a compute
// pipeline and its set bound. A line for each failure.
extern "C" __declspec(dllexport) const char* LumaTrackingCheckCommands(VkCommandBuffer commands, VkBuffer indices)
{
   failed.clear();
   told.clear();
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   Hooks::Vulkan::DeviceFunctions& functions = dispatch->functions;
   const Hooks::Vulkan::DeviceFunctions driver = functions;
   Vk::CommandBuffer::State& state = Vk::FindCommandBuffer(*dispatch, commands)->state;
   const auto get = [](auto function, const char* name) { return reinterpret_cast<decltype(function)>(Hooks::Vulkan::LookupFeatureDetour(name)); };

   functions.CmdDispatchBase = [](VkCommandBuffer, uint32_t x, uint32_t y, uint32_t z, uint32_t, uint32_t, uint32_t) { Tell("dispatch from {} {} {}", x, y, z); };
   get(functions.CmdDispatchBase, "vkCmdDispatchBase")(commands, 1, 2, 3, 4, 5, 6);
   Expect("the first groups the event is told", std::format("{} {} {}", result.base[0], result.base[1], result.base[2]), std::string("1 2 3"));
   Expect("those the driver gets", std::exchange(told, {}), std::string("dispatch from 1 2 3; "));

   functions.CmdTraceRaysIndirect2KHR = [](VkCommandBuffer traced, VkDeviceAddress) {
      const std::array<bool, 2> clobbered = Vk::FindCommandBuffer(*Hooks::Vulkan::FindDevice(device), traced)->state.clobbered;
      Tell("rays with {}", clobbered[0] || clobbered[1] ? "Luma's state" : "the game's");
   };
   step = TrackingStep::Event;
   get(functions.CmdBindIndexBuffer, "vkCmdBindIndexBuffer")(commands, indices, 0, VK_INDEX_TYPE_UINT16);
   step = TrackingStep::None;
   Expect("a pass at an event leaves its state", state.clobbered[0] || state.clobbered[1], true);
   get(functions.CmdTraceRaysIndirect2KHR, "vkCmdTraceRaysIndirect2KHR")(commands, 4096);
   Expect("ray tracing after it", std::exchange(told, {}), std::string("rays with the game's; "));

   functions.CmdPreprocessGeneratedCommandsEXT = [](VkCommandBuffer, const VkGeneratedCommandsInfoEXT*, VkCommandBuffer state_commands) {
      const std::array<bool, 2> clobbered = Vk::FindCommandBuffer(*Hooks::Vulkan::FindDevice(device), state_commands)->state.clobbered;
      Tell("preprocessing with {}", clobbered[0] || clobbered[1] ? "Luma's state" : "the game's");
   };
   const auto clobber = [&] {
      step = TrackingStep::Event;
      get(functions.CmdBindIndexBuffer, "vkCmdBindIndexBuffer")(commands, indices, 0, VK_INDEX_TYPE_UINT16);
      step = TrackingStep::None;
      Expect("a pass at an event leaves its state again", state.clobbered[0] || state.clobbered[1], true);
   };
   clobber();
   const VkGeneratedCommandsInfoEXT generated = {.sType = VK_STRUCTURE_TYPE_GENERATED_COMMANDS_INFO_EXT, .shaderStages = VK_SHADER_STAGE_COMPUTE_BIT};
   void* loader_data = *reinterpret_cast<void**>(commands); // Another command buffer, of the same device
   get(functions.CmdPreprocessGeneratedCommandsEXT, "vkCmdPreprocessGeneratedCommandsEXT")(reinterpret_cast<VkCommandBuffer>(&loader_data), &generated, commands);
   Expect("generated commands that take the state of the command buffer", std::exchange(told, {}), std::string("preprocessing with the game's; "));

   functions.CmdDispatchBase = [](VkCommandBuffer dispatched, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {
      const std::array<bool, 2> clobbered = Vk::FindCommandBuffer(*Hooks::Vulkan::FindDevice(device), dispatched)->state.clobbered;
      Tell("dispatch with {}", clobbered[0] || clobbered[1] ? "Luma's state" : "the game's");
   };
   clobber();
   const std::shared_ptr<const Vk::Pipeline> bound = std::exchange(state.pipelines[VK_PIPELINE_BIND_POINT_COMPUTE], nullptr);
   get(functions.CmdDispatchBase, "vkCmdDispatchBase")(commands, 0, 0, 0, 1, 1, 1);
   state.pipelines[VK_PIPELINE_BIND_POINT_COMPUTE] = bound;
   Vk::Restore(*dispatch, *Vk::FindCommandBuffer(*dispatch, commands), VK_PIPELINE_BIND_POINT_COMPUTE); // For the app's next
   Expect("a dispatch with a pipeline Luma doesn't know", std::exchange(told, {}), std::string("dispatch with the game's; "));

   // Its first half is in another command buffer, and nothing may run between them
   functions.CmdBeginRendering = [](VkCommandBuffer, const VkRenderingInfo*) { Tell("rendering"); };
   functions.CmdEndRendering = [](VkCommandBuffer) { Tell("its end"); };
   const uint32_t dispatches = result.dispatches;
   step = TrackingStep::Event;
   const VkRenderingInfo resumed = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .flags = VK_RENDERING_RESUMING_BIT, .renderArea = {{}, {1, 1}}, .layerCount = 1};
   get(functions.CmdBeginRendering, "vkCmdBeginRendering")(commands, &resumed);
   step = TrackingStep::None;
   get(functions.CmdEndRendering, "vkCmdEndRendering")(commands);
   Expect("the passes at the event of a resumed rendering", result.dispatches, dispatches);
   Expect("the rendering", std::exchange(told, {}), std::string("rendering; its end; "));

   functions.CmdSetDepthBias2EXT = [](VkCommandBuffer, const VkDepthBiasInfoEXT* info) {
      const auto* representation = static_cast<const VkDepthBiasRepresentationInfoEXT*>(info->pNext);
      Tell("bias {} as {}", info->depthBiasConstantFactor, representation ? int(representation->depthBiasRepresentation) : -1);
   };
   {
      const VkDepthBiasRepresentationInfoEXT representation = {
         .sType = VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT, .depthBiasRepresentation = VK_DEPTH_BIAS_REPRESENTATION_FLOAT_EXT};
      const VkDepthBiasInfoEXT info = {.sType = VK_STRUCTURE_TYPE_DEPTH_BIAS_INFO_EXT, .pNext = &representation, .depthBiasConstantFactor = 2.f};
      get(functions.CmdSetDepthBias2EXT, "vkCmdSetDepthBias2EXT")(commands, &info);
   }
   told.clear();
   for (const Vk::DynamicState& dynamic : state.dynamic)
   {
      if (dynamic.state == VK_DYNAMIC_STATE_DEPTH_BIAS)
         dynamic.replay(functions, commands);
   }
   Expect("the depth bias that is set again", std::exchange(told, {}), std::string("bias 2 as 2; "));
   std::erase_if(state.dynamic, [](const Vk::DynamicState& dynamic) { return dynamic.state == VK_DYNAMIC_STATE_DEPTH_BIAS; });
   functions = driver;
   return failed.c_str();
}
