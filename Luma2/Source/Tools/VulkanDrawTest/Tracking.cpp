#include "Tracking.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "Luma.hpp"
#include "Splits.hpp"
#include "Settings/Settings.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"
#include "Tracking/Vulkan/VulkanPasses.hpp"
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
   events.on_begin_rendering = [](VkCommandBuffer, const VkRenderingInfo&, const Game::Vulkan::RenderingAttachments& attachments) {
      if (step == TrackingStep::Edit)
         attachments.colors[0].clearValue.color.float32[0] = EDITED_CLEAR;
      if (step == TrackingStep::View)
         attachments.colors[0].imageView = edited_view;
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
         Tell("{} set {} at {}", bind_point == VK_PIPELINE_BIND_POINT_COMPUTE ? "compute" : "graphics", set, *offsets);
      };
      functions.CmdPushConstants = [](VkCommandBuffer, VkPipelineLayout, VkShaderStageFlags, uint32_t, uint32_t, const void*) { Tell("constants"); };
      functions.CmdPushDataEXT = [](VkCommandBuffer, const VkPushDataInfoEXT*) { Tell("data"); };
      functions.CmdBindVertexBuffers2 = [](VkCommandBuffer, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets, const VkDeviceSize* sizes, const VkDeviceSize* strides) {
         for (uint32_t i = 0; i < count; i++)
            Tell("slot {}: {} at {} of {} by {}", first + i, Vk::ToId(buffers[i]), offsets[i], sizes ? sizes[i] : 0, strides[i]);
      };
      functions.CreateRenderPass = [](VkDevice, const VkRenderPassCreateInfo* info, const VkAllocationCallbacks*, VkRenderPass* pass) {
         created_flags.push_back(info->pSubpasses[0].flags);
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

   void AddPipeline(uint64_t id, std::vector<VkDynamicState> dynamic = {})
   {
      dispatch.objects->pipelines.Add(Fake<VkPipeline>(id), std::make_shared<Vk::Pipeline>(Vk::Pipeline{.handle = Fake<VkPipeline>(id), .dynamic = std::move(dynamic)}));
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
      return test.State().sets[VK_PIPELINE_BIND_POINT_GRAPHICS][0].set->bindings.size();
   };
   push(1, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
   Expect("descriptors pushed with an identical layout", push(2, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER), 2u);
   Expect("descriptors pushed with another layout", push(3, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER), 1u);

   constexpr std::array<std::byte, 16> VALUES = {};
   Device constants;
   Vk::OnPushConstants(constants.dispatch, constants.commands, Fake<VkPipelineLayout>(1), VK_SHADER_STAGE_ALL, 0, VALUES);
   Vk::OnPushConstants(constants.dispatch, constants.commands, VK_NULL_HANDLE, 0, 0, std::span(VALUES).first(8));
   Expect("push data after push constants", constants.Restore(), std::string("data; "));
   Expect("the size of the push data", constants.State().push_constants.size(), 8u);
   Vk::OnPushConstants(constants.dispatch, constants.commands, Fake<VkPipelineLayout>(1), VK_SHADER_STAGE_ALL, 0, VALUES);
   Expect("push constants after push data", constants.Restore(), std::string("constants; "));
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
   objects.framebuffers.Add(Fake<VkFramebuffer>(1), std::make_shared<Vk::Framebuffer>(Vk::Framebuffer{.views = {std::make_shared<Vk::ImageView>()}}));
   Vk::OnBeginRenderPass(test.dispatch, test.commands, {.renderPass = Fake<VkRenderPass>(1), .framebuffer = Fake<VkFramebuffer>(1)}, VK_SUBPASS_CONTENTS_INLINE);
   created_flags.clear();
   Vk::GetPassToBegin(test.dispatch, test.commands, Fake<VkRenderPass>(1));
   Expect("the subpass' flags in the passes that split it", created_flags == std::vector{FLAGS, FLAGS}, true);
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
   CheckPushes();
   CheckLayouts();
   CheckRenderPasses();
   CheckObjects();
   CheckFiles();
   return failed.c_str();
}
