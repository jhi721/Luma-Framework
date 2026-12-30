// The replaced shaders of pipelines that games make and bind in rarer ways: on two threads at once, from nested libraries, from a module with two entry
// points, with one handle for two of them, with descriptor heaps next to ray tracing, and with sets bound ahead. The game's shaders write a number of
// their own, Luma's 2. Those that read Luma's textures and static samplers too get them with sets, descriptor buffers and descriptor heaps. Then what Development's checks accept, and what a pipeline's copy reads.
// Usage: VariantsTest.exe nvidia|amd <the module's vulkan-1.dll>. Exit code: the failures.

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <latch>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <Windows.h>

#include "../VulkanCaptureTest/VulkanApp.hpp"
#include "Hooks/Vulkan/VulkanNewExtensions.hpp"
#include "PresentLayer.hpp"

namespace {
// clang-format off
#define VK_VARIANTS_FUNCTIONS(X) X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkGetBufferDeviceAddress)
#define VK_HEAP_FUNCTIONS(X) X(vkCmdPushDataEXT) X(vkCmdBindResourceHeapEXT) X(vkCmdBindSamplerHeapEXT)
#define VK_RAYS_FUNCTIONS(X) X(vkCreateRayTracingPipelinesKHR) X(vkGetRayTracingShaderGroupHandlesKHR) X(vkCmdTraceRaysKHR)
#define VK_DESCRIPTOR_BUFFER_FUNCTIONS(X) X(vkGetDescriptorSetLayoutSizeEXT) X(vkGetDescriptorSetLayoutBindingOffsetEXT) X(vkGetDescriptorEXT) \
   X(vkCmdBindDescriptorBuffersEXT) X(vkCmdSetDescriptorBufferOffsetsEXT)
// clang-format on
VK_VARIANTS_FUNCTIONS(DECLARE)
VK_HEAP_FUNCTIONS(DECLARE)
VK_RAYS_FUNCTIONS(DECLARE)
VK_DESCRIPTOR_BUFFER_FUNCTIONS(DECLARE)

#ifndef VK_EXT_descriptor_heap
struct VkPhysicalDeviceDescriptorHeapFeaturesEXT
{
   VkStructureType sType = VkStructureType(1000135009);
   void* pNext = nullptr;
   VkBool32 descriptorHeap = VK_FALSE;
   VkBool32 descriptorHeapCaptureReplay = VK_FALSE;
};
#endif

constexpr uint32_t REPLACED = 2;
constexpr uint32_t GAMES = 8; // What the game's shaders write where Luma's read its textures
constexpr uint32_t SECOND_WORD = 16; // Of the result: a second dispatch's
constexpr uint32_t TARGET_SIZE = 4;
constexpr VkFormat TARGET_FORMAT = VK_FORMAT_R32_UINT;
constexpr VkPipelineRenderingCreateInfo RENDERING = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &TARGET_FORMAT};

template <typename Function>
Function Get(HMODULE module, const char* name)
{
   const auto function = reinterpret_cast<Function>(GetProcAddress(module, name));
   if (!function)
      Fail(name, 0);
   return function;
}

void Expect(const std::string& what, uint32_t found, uint32_t wanted)
{
   Report(found == wanted, what, found == wanted ? "" : std::to_string(found) + " instead of " + std::to_string(wanted));
}

// The number of a shader with Luma's textures and samplers, when test_sized has the width
constexpr uint32_t GetTexturesResult(uint32_t width)
{
   return REPLACED + 16 * width;
}

template <typename Properties>
Properties GetProperties(VkStructureType type)
{
   Properties properties = {.sType = type};
   VkPhysicalDeviceProperties2 all = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &properties};
   reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties2"))(physical_device, &all);
   return properties;
}

VkDeviceAddress GetAddress(VkBuffer buffer)
{
   const VkBufferDeviceAddressInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buffer};
   return vkGetBufferDeviceAddress(device, &info);
}

constexpr VkDeviceSize Align(VkDeviceSize value, VkDeviceSize alignment)
{
   return (value + alignment - 1) / alignment * alignment;
}

// After the shaders and before them, and before the CPU
void WaitForShaders(VkCommandBuffer commands)
{
   constexpr VkMemoryBarrier BARRIER = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT};
   vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &BARRIER, 0, nullptr, 0, nullptr);
}

struct Test
{
   // What the first word of the buffer is after the commands
   uint32_t Run(const std::function<void(VkCommandBuffer)>& record) { return Run(Record(record)); }

   VkCommandBuffer Record(const std::function<void(VkCommandBuffer)>& record) const
   {
      const VkCommandBuffer commands = AllocateCommands(pool);
      Begin(commands);
      record(commands);
      WaitForShaders(commands);
      End(commands);
      return commands;
   }

   uint32_t Run(VkCommandBuffer commands)
   {
      memset(result.data, 0, RESULT_SIZE);
      Submit(queue, commands, VK_NULL_HANDLE, VK_NULL_HANDLE, fence);
      WaitAndReset(fence);
      return Read(0);
   }

   uint32_t Read(size_t word) const
   {
      uint32_t value = 0;
      memcpy(&value, result.data + word * sizeof(value), sizeof(value));
      return value;
   }

   void Dispatch(VkCommandBuffer commands, VkPipeline pipeline) const
   {
      vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
      vkCmdDispatch(commands, 1, 1, 1);
   }

   // The first texel of a triangle over the whole target. `bind`: what the pipeline needs of the game's.
   // `again`: what follows the draw, which is made twice then.
   uint32_t Draw(VkPipeline pipeline, const std::function<void(VkCommandBuffer)>& bind = {}, const std::function<void(VkCommandBuffer)>& again = {})
   {
      return Run([&](VkCommandBuffer commands) {
         if (bind)
            bind(commands);
         Transition(commands, target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
         const VkRenderingAttachmentInfo attachment = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = view,
            .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
         constexpr VkRect2D AREA = {{0, 0}, {TARGET_SIZE, TARGET_SIZE}};
         constexpr VkViewport VIEWPORT = {.width = TARGET_SIZE, .height = TARGET_SIZE, .maxDepth = 1.f};
         const VkRenderingInfo rendering = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = AREA, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &attachment};
         vkCmdBeginRendering(commands, &rendering);
         vkCmdSetViewport(commands, 0, 1, &VIEWPORT);
         vkCmdSetScissor(commands, 0, 1, &AREA);
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
         vkCmdDraw(commands, 3, 1, 0, 0);
         if (again)
            vkCmdDraw(commands, 3, 1, 0, 0);
         vkCmdEndRendering(commands);
         if (again)
            again(commands);
         Transition(commands, target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
         CopyToBuffer(commands, target, TARGET_SIZE, TARGET_SIZE, result);
      });
   }

   static constexpr VkDeviceSize RESULT_SIZE = 256;
   VkQueue queue = VK_NULL_HANDLE;
   VkCommandPool pool = VK_NULL_HANDLE;
   VkFence fence = VK_NULL_HANDLE;
   Buffer result;
   VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
   VkPipelineLayout layout = VK_NULL_HANDLE, other_layout = VK_NULL_HANDLE; // Incompatible from the first set on
   VkDescriptorSet set = VK_NULL_HANDLE, other_set = VK_NULL_HANDLE;
   VkImage target = VK_NULL_HANDLE;
   VkImageView view = VK_NULL_HANDLE;
};

// The first pipelines of the device: one gets a variant while that of the other, which reads what isn't Luma's, is refused
void TestThreads(Test& test)
{
   const VkShaderModule replaced_module = LoadShader("ReplacedCS"), refused_module = LoadShader("UnknownCS");
   VkPipeline replaced = VK_NULL_HANDLE, refused = VK_NULL_HANDLE;
   const auto create = [&](VkShaderModule module, const char* name, VkPipeline* pipeline) {
      const VkComputePipelineCreateInfo info = {
         .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .stage = GetStage(VK_SHADER_STAGE_COMPUTE_BIT, module, name), .layout = test.layout};
      Check(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, pipeline), name);
   };
   constexpr int ROUNDS = 8;
   int replaced_rounds = 0, refused_rounds = 0;
   for (int round = 0; round < ROUNDS; round++)
   {
      std::latch start(2);
      std::thread other([&] {
         start.arrive_and_wait();
         create(refused_module, "UnknownCS", &refused);
      });
      start.arrive_and_wait();
      create(replaced_module, "ReplacedCS", &replaced);
      other.join();
      for (const VkPipeline pipeline : {replaced, refused})
         cleanup.push_back([pipeline] { vkDestroyPipeline(device, pipeline, nullptr); });
      replaced_rounds += test.Run([&](VkCommandBuffer commands) { test.Dispatch(commands, replaced); }) == REPLACED;
      refused_rounds += test.Run([&](VkCommandBuffer commands) { test.Dispatch(commands, refused); }) == 7;
   }
   Expect("pipelines made on two threads: the rounds with the replaced one", replaced_rounds, ROUNDS);
   Expect("the other one, whose patch reads what isn't Luma's: the rounds with the game's", refused_rounds, ROUNDS);

   // The sets of the next pipeline are bound while the replaced one still is
   const VkPipeline next = CreateComputePipeline(test.other_layout, LoadShader("PlainCS"), "PlainCS");
   const auto bind_ahead = [&](VkCommandBuffer commands) {
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, replaced);
      vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, test.other_layout, 0, 1, &test.other_set, 0, nullptr);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, next);
      vkCmdDispatch(commands, 1, 1, 1);
   };
   Expect("sets bound ahead of their pipeline, over a replaced one", test.Run(bind_ahead), 3);
   Expect("the replaced one after them", test.Run([&](VkCommandBuffer commands) {
      bind_ahead(commands);
      WaitForShaders(commands);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, replaced);
      vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, test.layout, 0, 1, &test.set, 0, nullptr);
      vkCmdDispatch(commands, 1, 1, 1);
   }),
      REPLACED);
}

void TestPatch(Test& test)
{
   const VkPipeline pipeline = CreateComputePipeline(test.layout, LoadShader("PatchCS"), "PatchCS");
   Expect("a patch that reads Luma's cbuffers", test.Run([&](VkCommandBuffer commands) { test.Dispatch(commands, pipeline); }), REPLACED);
}

// The driver gives the same handle for pipelines created alike
void TestSharedHandle(Test& test, PresentLayerSharePipelines share)
{
   const VkShaderModule module = LoadShader("SharedCS");
   share(module);
   const VkPipeline first = CreateComputePipeline(test.layout, module, "SharedCS");
   const VkCommandBuffer recorded = AllocateCommands(test.pool);
   Begin(recorded);
   test.Dispatch(recorded, first);
   WaitForShaders(recorded);
   End(recorded);
   const VkPipeline second = CreateComputePipeline(test.layout, module, "SharedCS");
   const VkComputePipelineCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .stage = GetStage(VK_SHADER_STAGE_COMPUTE_BIT, module, "SharedCS"), .layout = test.layout};
   VkPipeline last = VK_NULL_HANDLE;
   Check(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &last), "vkCreateComputePipelines");
   Report(first == second && first == last, "pipelines with one handle");
   Expect("commands recorded before the others were made", test.Run(recorded), REPLACED);
   vkDestroyPipeline(device, last, nullptr);
   Expect("the pipeline after one of them is destroyed", test.Run([&](VkCommandBuffer commands) { test.Dispatch(commands, first); }), REPLACED);
}

void TestCaches(Test& test, HMODULE luma)
{
   std::array<VkComputePipelineCreateInfo, 3> infos = {};
   for (size_t i = 0; const char* name : {"ReplacedCS", "PlainCS", "SharedCS"})
      infos[i++] = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .stage = GetStage(VK_SHADER_STAGE_COMPUTE_BIT, LoadShader(name), name), .layout = i == 1 ? test.other_layout : test.layout};
   char error[256] = {};
   Get<void (*)(VkDevice, const VkComputePipelineCreateInfo*, const char*, const char*, char*, size_t)>(luma, "LumaVariantsThreads")(device, infos.data(), "ReplacedCS", "SharedCS", error, sizeof(error));
   Report(!error[0], "what threads find while others make and destroy pipelines, and variants come and go", error);
   const char* const changed = Get<const char* (*)(VkDevice, const char*, const char*)>(luma, "LumaVariantsUnchanged")(device, "SharedCS", "EmptyCS");
   Report(!changed, "publications that change nothing, and a shader that isn't patched", changed ? changed : "");
}

void TestEntryPoints(Test& test, HMODULE luma, VkPipelineLayout layout)
{
   const VkShaderModule module = LoadShader("Both");
   GraphicsPipelineState state(layout, VK_NULL_HANDLE, GetStage(VK_SHADER_STAGE_VERTEX_BIT, module, "BothVS"), GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, module, "BothPS"));
   state.info.pNext = &RENDERING;
   Expect("the pixel shader of a module with a vertex shader too", test.Draw(state.Create()), REPLACED);
   Report(Get<bool (*)()>(luma, "LumaVariantsOfferedPixel")(), "the game's patches get each of its stages");
}

// Its vertex shader only has a name the driver doesn't know: DXVK makes its pipelines that way again
void TestIdentifiers(HMODULE luma, VkPipelineLayout layout)
{
   GraphicsPipelineState state(layout, VK_NULL_HANDLE, GetStage(VK_SHADER_STAGE_VERTEX_BIT, VK_NULL_HANDLE, "TriangleVS"), GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader("LibraryPS"), "LibraryPS"));
   state.info.pNext = &RENDERING;
   Report(Get<bool (*)(VkDevice, const VkGraphicsPipelineCreateInfo*, const char*)>(luma, "LumaVariantsIdentified")(device, &state.info, "TriangleVS"), "the pixel shader next to one that's only identified is replaced");
}

// The caller's to destroy
VkPipeline CreateLibrary(const GraphicsPipelineState& state, VkPipelineRenderingCreateInfo rendering, VkGraphicsPipelineLibraryFlagsEXT subsets,
   std::span<const VkPipeline> libraries, uint32_t first_stage, uint32_t stage_count) // `rendering`: a copy, the validation layer writes to a library's
{
   const VkPipelineLibraryCreateInfoKHR linked = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, .pNext = &rendering, .libraryCount = uint32_t(libraries.size()), .pLibraries = libraries.data()};
   const VkGraphicsPipelineLibraryCreateInfoEXT library = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, .pNext = &linked, .flags = subsets};
   VkGraphicsPipelineCreateInfo info = state.info;
   info.pNext = subsets ? static_cast<const void*>(&library) : &linked;
   info.flags = subsets ? VK_PIPELINE_CREATE_LIBRARY_BIT_KHR : 0u;
   info.stageCount = stage_count;
   info.pStages = state.stages + first_stage;
   VkPipeline pipeline = VK_NULL_HANDLE;
   Check(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline), "a pipeline library");
   return pipeline;
}

constexpr VkGraphicsPipelineLibraryFlagsEXT VERTEX_SUBSETS =
   VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT | VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;

// A library linked from another, whose module the game destroys before it links the pipeline. The library itself has to stay.
void TestLibraries(Test& test, VkPipelineLayout layout)
{
   const VkShaderModule vertex = LoadOwnShader("TriangleVS");
   const GraphicsPipelineState state(layout, VK_NULL_HANDLE, GetStage(VK_SHADER_STAGE_VERTEX_BIT, vertex, "TriangleVS"), GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader("LibraryPS"), "LibraryPS"));
   const VkPipeline inner = CreateLibrary(state, RENDERING, VERTEX_SUBSETS, {}, 0, 1);
   const VkPipeline outer = CreateLibrary(state, RENDERING, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT, {&inner, 1}, 0, 0);
   vkDestroyShaderModule(device, vertex, nullptr);
   const VkPipeline pixel = CreateLibrary(state, RENDERING, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, {}, 1, 1);
   const VkPipeline libraries[] = {outer, pixel};
   const VkPipeline pipeline = CreateLibrary(state, RENDERING, 0, libraries, 0, 0);
   for (const VkPipeline made : {inner, outer, pixel, pipeline})
      cleanup.push_back([made] { vkDestroyPipeline(device, made, nullptr); });
   Expect("a pipeline from nested libraries whose module is gone", test.Draw(pipeline), REPLACED);
}

// What the trace draws with to disable a call's blending: the blending of these pipelines throws away what the shader writes
void TestUnblended(Test& test, HMODULE luma, VkPipelineLayout layout)
{
   const auto get_unblended = Get<VkPipeline (*)(VkDevice, VkPipeline)>(luma, "LumaVariantsUnblended");
   constexpr VkFormat FORMAT = VK_FORMAT_R32_SFLOAT;
   VkPipelineRenderingCreateInfo rendering = RENDERING;
   rendering.pColorAttachmentFormats = &FORMAT;
   const VkImage game_target = std::exchange(test.target, CreateBoundImage(GetImageInfo(TARGET_SIZE, TARGET_SIZE, FORMAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)));
   const VkImageView game_view = std::exchange(test.view, CreateView(test.target, FORMAT));
   GraphicsPipelineState state(layout, VK_NULL_HANDLE, GetStage(VK_SHADER_STAGE_VERTEX_BIT, LoadShader("TriangleVS"), "TriangleVS"), GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader("BlendedPS"), "BlendedPS"));
   state.info.pNext = &rendering;
   state.targets[0] = {.blendEnable = VK_TRUE, .srcColorBlendFactor = VK_BLEND_FACTOR_ZERO, .dstColorBlendFactor = VK_BLEND_FACTOR_ONE, .colorWriteMask = 0xF};
   const VkPipeline whole = state.Create();
   const VkPipeline libraries[] = {CreateLibrary(state, rendering, VERTEX_SUBSETS, {}, 0, 1), CreateLibrary(state, rendering, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, {}, 1, 1),
      CreateLibrary(state, rendering, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT, {}, 0, 0)};
   const VkPipeline linked = CreateLibrary(state, rendering, 0, libraries, 0, 0);
   for (const VkPipeline made : {libraries[0], libraries[1], libraries[2], linked})
      cleanup.push_back([made] { vkDestroyPipeline(device, made, nullptr); });
   constexpr uint32_t WRITTEN = std::bit_cast<uint32_t>(4.f);
   for (const auto& [pipeline, name] : {std::pair(whole, std::string("a pipeline")), std::pair(linked, std::string("a pipeline from libraries"))})
   {
      Expect(name + " with its blending", test.Draw(pipeline), 0);
      const VkPipeline unblended = get_unblended(device, pipeline);
      Report(unblended && unblended != pipeline && get_unblended(device, pipeline) == unblended, name + " without blending is made once");
      if (unblended)
         Expect(name + " without blending", test.Draw(unblended), WRITTEN);
   }
   test.target = game_target;
   test.view = game_view;
}

// The next test_sized
void SetWidth(HMODULE luma, uint32_t width)
{
   static const auto set_size = Get<bool (*)(VkDevice, uint32_t)>(luma, "LumaVariantsSize");
   if (!set_size(device, width))
      Fail("Luma's texture isn't made", width);
}

VkPipeline CreateTexturesPipeline(VkPipelineLayout layout, const void* chain = nullptr, VkPipelineCreateFlags flags = 0)
{
   GraphicsPipelineState state(layout, VK_NULL_HANDLE, GetStage(VK_SHADER_STAGE_VERTEX_BIT, LoadShader("TriangleVS"), "TriangleVS"), GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader("TexturesPS"), "TexturesPS"));
   VkPipelineRenderingCreateInfo rendering = RENDERING;
   rendering.pNext = chain;
   state.info.pNext = &rendering;
   state.info.flags = flags;
   return state.Create();
}

// Luma's passes before each of the calls, which have to find all of the game's and Luma's bindings again: nothing is bound between them.
// `bind`: what the dispatch needs, whose result is the word SECOND_WORD, and the draw.
void TestPasses(Test& test, HMODULE luma, const std::string& model, VkPipeline compute, VkPipeline graphics, const std::function<void(VkCommandBuffer)>& bind, uint32_t width, uint32_t pushes = 0)
{
   const auto switch_passes = Get<int (*)(bool)>(luma, "LumaVariantsPasses");
   switch_passes(true);
   const auto bind_all = [&](VkCommandBuffer commands) {
      bind(commands);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, compute);
   };
   test.Run([&](VkCommandBuffer commands) {
      bind_all(commands);
      vkCmdDispatch(commands, 1, 1, 1);
   });
   Expect(model + ": a dispatch after Luma's passes", test.Read(SECOND_WORD), GetTexturesResult(width));
   test.Run([&](VkCommandBuffer commands) {
      bind_all(commands);
      vkCmdDispatch(commands, 1, 1, 1);
      WaitForShaders(commands);
      vkCmdFillBuffer(commands, test.result.buffer, 0, VK_WHOLE_SIZE, 0);
      constexpr VkMemoryBarrier BARRIER = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT};
      vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &BARRIER, 0, nullptr, 0, nullptr);
      vkCmdDispatch(commands, 1, 1, 1);
   });
   Expect(model + ": a second dispatch after more of them", test.Read(SECOND_WORD), GetTexturesResult(width));
   Expect(model + ": two draws after them", test.Draw(graphics, bind_all, [](VkCommandBuffer commands) { vkCmdDispatch(commands, 1, 1, 1); }), GetTexturesResult(width));
   Expect(model + ": the dispatch after the draws, bound before them", test.Read(SECOND_WORD), GetTexturesResult(width));
   Expect(model + ": Luma's passes", uint32_t(switch_passes(false)), 12 + pushes); // Two for each of six calls
}

void TestSetTextures(Test& test, HMODULE luma, VkPipelineLayout empty_layout)
{
   SetWidth(luma, 3);
   const VkPipeline compute = CreateComputePipeline(test.layout, LoadShader("TexturesCS"), "TexturesCS");
   Expect("sets: a dispatch with Luma's textures and samplers", test.Run([&](VkCommandBuffer commands) { test.Dispatch(commands, compute); }), GetTexturesResult(3));
   const VkPipeline graphics = CreateTexturesPipeline(empty_layout);
   Expect("sets: a draw with them", test.Draw(graphics), GetTexturesResult(3));
   const VkDescriptorPool pool = CreateSetPool(1, std::array{VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}});
   const VkDescriptorSet second = AllocateSet(pool, test.set_layout);
   const VkDescriptorBufferInfo info = {.buffer = test.result.buffer, .offset = SECOND_WORD * sizeof(uint32_t), .range = VK_WHOLE_SIZE};
   const VkWriteDescriptorSet write = {
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = second, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &info};
   vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
   TestPasses(
      test, luma, "sets", compute, graphics, [&](VkCommandBuffer commands) { vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, test.layout, 0, 1, &second, 0, nullptr); }, 3);
}

// Luma pushes its descriptors, next to the game's in descriptor buffers
void TestDescriptorBuffers(Test& test, HMODULE luma, VkPipelineLayout empty_layout)
{
   const auto properties = GetProperties<VkPhysicalDeviceDescriptorBufferPropertiesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT);
   constexpr VkDescriptorSetLayoutBinding BINDING[] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
   const VkDescriptorSetLayout set_layout = CreateSetLayout(BINDING, VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT);
   const VkDescriptorSetLayoutCreateInfo set_info = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT, .bindingCount = 1, .pBindings = BINDING};
   Report(Get<bool (*)(VkDevice, VkDescriptorSetLayout, const VkDescriptorSetLayoutCreateInfo*)>(luma, "LumaVariantsShareSetLayout")(device, set_layout, &set_info),
      "descriptor buffers: a set layout with the handle of a destroyed one");
   const VkPipelineLayout layout = CreatePipelineLayout({&set_layout, 1});
   VkDeviceSize size = 0, offset = 0;
   vkGetDescriptorSetLayoutSizeEXT(device, set_layout, &size);
   vkGetDescriptorSetLayoutBindingOffsetEXT(device, set_layout, 0, &offset);
   size = Align(size, properties.descriptorBufferOffsetAlignment);

   // Two sets in each of two buffers: the first word and the second dispatch's
   constexpr VkBufferUsageFlags USAGE = VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
   const Buffer buffers[] = {CreateBuffer(size * 2, USAGE), CreateBuffer(size * 2, USAGE)};
   std::vector<std::byte> written(size * 2);
   for (uint32_t i = 0; i < 2; i++)
   {
      const VkDeviceSize start = i * SECOND_WORD * sizeof(uint32_t);
      const VkDescriptorAddressInfoEXT address = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT, .address = GetAddress(test.result.buffer) + start, .range = Test::RESULT_SIZE - start};
      const VkDescriptorGetInfoEXT info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT, .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .data = {.pStorageBuffer = &address}};
      vkGetDescriptorEXT(device, &info, properties.storageBufferDescriptorSize, written.data() + i * size + offset);
   }
   for (const Buffer& buffer : buffers)
      memcpy(buffer.data, written.data(), written.size());
   const auto bind = [&](VkCommandBuffer commands, uint32_t buffer) {
      const VkDescriptorBufferBindingInfoEXT binding = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT, .address = GetAddress(buffers[buffer].buffer), .usage = USAGE};
      vkCmdBindDescriptorBuffersEXT(commands, 1, &binding);
   };
   const auto set_offset = [&](VkCommandBuffer commands, uint32_t set) {
      constexpr uint32_t FIRST = 0;
      const VkDeviceSize start = set * size;
      vkCmdSetDescriptorBufferOffsetsEXT(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &FIRST, &start);
   };
   const auto dispatch = [&](VkCommandBuffer commands, uint32_t set) {
      set_offset(commands, set);
      vkCmdDispatch(commands, 1, 1, 1);
   };

   const VkPipeline compute = CreateComputePipeline(layout, LoadShader("TexturesCS"), "TexturesCS", nullptr, VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT);
   SetWidth(luma, 4);
   const VkCommandBuffer recorded = test.Record([&](VkCommandBuffer commands) {
      bind(commands, 0);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, compute);
      dispatch(commands, 0);
   });
   const uint32_t first = test.Run([&](VkCommandBuffer commands) {
      bind(commands, 0);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, compute);
      dispatch(commands, 0);
      SetWidth(luma, 5);
      dispatch(commands, 1);
   });
   Expect("descriptor buffers: a dispatch with Luma's textures and samplers", first, GetTexturesResult(4));
   Expect("descriptor buffers: the next one, with another texture and offset", test.Read(SECOND_WORD), GetTexturesResult(5));
   Expect("descriptor buffers: commands recorded before the texture changed", test.Run(recorded), GetTexturesResult(4));
   const uint32_t before = test.Run([&](VkCommandBuffer commands) {
      bind(commands, 0);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, compute);
      dispatch(commands, 0);
      bind(commands, 1);
      dispatch(commands, 1);
   });
   Expect("descriptor buffers: a dispatch before other buffers are bound", before, GetTexturesResult(5));
   Expect("descriptor buffers: the one after them", test.Read(SECOND_WORD), GetTexturesResult(5));
   const VkPipeline graphics = CreateTexturesPipeline(empty_layout, nullptr, VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT);
   Expect("descriptor buffers: a draw with them", test.Draw(graphics, [&](VkCommandBuffer commands) { bind(commands, 0); }), GetTexturesResult(5));
   const auto bind_second = [&](VkCommandBuffer commands) {
      bind(commands, 0);
      set_offset(commands, 1);
   };
   TestPasses(test, luma, "descriptor buffers", compute, graphics, bind_second, 5);
   Report(memcmp(buffers[0].data, written.data(), written.size()) == 0 && memcmp(buffers[1].data, written.data(), written.size()) == 0, "descriptor buffers: the game's descriptors are as it wrote them");
}

constexpr VkPipelineCreateFlags2CreateInfoKHR HEAP_PIPELINE = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR, .flags = VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT};

// How the game maps the memory of a heap
enum class Mapping
{
   Whole,
   OwnBytes,
   None,
};

// A heap that is all of its buffer, as DXVK's
struct GameHeap
{
   // `size`: of the game's descriptors, before the reserved range
   GameHeap(VkDeviceSize size, VkDeviceSize reserved, Mapping mapping) : descriptors(size, std::byte(0xCD))
   {
      const VkBufferCreateInfo info = {
         .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size + reserved, .usage = VK_BUFFER_USAGE_DESCRIPTOR_HEAP_BIT_EXT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
      buffer = CREATE(Buffer, info);
      VkMemoryRequirements requirements = {};
      vkGetBufferMemoryRequirements(device, buffer, &requirements);
      constexpr VkMemoryAllocateFlagsInfo WITH_ADDRESS = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
      const VkDeviceMemory memory = Allocate(requirements, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &WITH_ADDRESS);
      cleanup.push_back([memory] { vkFreeMemory(device, memory, nullptr); });
      Check(vkBindBufferMemory(device, buffer, memory, 0), "vkBindBufferMemory");
      if (mapping != Mapping::None)
      {
         Check(vkMapMemory(device, memory, 0, mapping == Mapping::Whole ? VK_WHOLE_SIZE : info.size, 0, &data), "vkMapMemory");
         memcpy(data, descriptors.data(), descriptors.size());
      }
      bind = {.sType = VK_STRUCTURE_TYPE_BIND_HEAP_INFO_EXT, .heapRange = {GetAddress(buffer), info.size}, .reservedRangeOffset = size, .reservedRangeSize = reserved};
   }

   bool IsUntouched() const { return memcmp(data, descriptors.data(), descriptors.size()) == 0; }

   VkBuffer buffer = VK_NULL_HANDLE;
   void* data = nullptr;
   std::vector<std::byte> descriptors;
   VkBindHeapInfoEXT bind;
};

struct GameHeaps
{
   GameHeap resources;
   GameHeap samplers;

   void Bind(VkCommandBuffer commands) const
   {
      vkCmdBindResourceHeapEXT(commands, &resources.bind);
      vkCmdBindSamplerHeapEXT(commands, &samplers.bind);
   }
};

constexpr VkDeviceSize HEAP_ALIGNMENT = 0x1000; // More than a device wants

GameHeaps CreateHeaps(const VkPhysicalDeviceDescriptorHeapPropertiesEXT& properties, Mapping mapping = Mapping::Whole)
{
   return {.resources = GameHeap(HEAP_ALIGNMENT, Align(properties.minResourceHeapReservedRange, HEAP_ALIGNMENT), mapping),
      .samplers = GameHeap(HEAP_ALIGNMENT, Align(properties.minSamplerHeapReservedRange, HEAP_ALIGNMENT), mapping)};
}

void PushTarget(VkCommandBuffer commands, VkDeviceAddress target)
{
   const VkPushDataInfoEXT pushed = {.sType = VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT, .data = {&target, sizeof(target)}};
   vkCmdPushDataEXT(commands, &pushed);
}

// Luma's descriptors are behind the game's, in the buffers of its heaps
void TestHeapTextures(Test& test, HMODULE luma)
{
   const auto properties = GetProperties<VkPhysicalDeviceDescriptorHeapPropertiesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_PROPERTIES_EXT);
   const auto get_blocks = Get<uint32_t (*)(char*, size_t)>(luma, "LumaVariantsHeapBlocks");
   const VkPipeline compute = CreateComputePipeline(VK_NULL_HANDLE, LoadShader("HeapTexturesCS"), "HeapTexturesCS", &HEAP_PIPELINE);
   const VkDeviceAddress address = GetAddress(test.result.buffer);
   const auto dispatch = [&](VkCommandBuffer commands, uint32_t word = 0) {
      PushTarget(commands, address + word * sizeof(uint32_t));
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, compute);
      vkCmdDispatch(commands, 1, 1, 1);
   };
   const auto run = [&](const GameHeaps& heaps) {
      return test.Run([&](VkCommandBuffer commands) {
         heaps.Bind(commands);
         dispatch(commands);
      });
   };

   const GameHeaps heaps = CreateHeaps(properties), others = CreateHeaps(properties, Mapping::OwnBytes);
   SetWidth(luma, 6);
   const VkCommandBuffer recorded = test.Record([&](VkCommandBuffer commands) {
      heaps.Bind(commands);
      dispatch(commands);
   });
   const uint32_t first = test.Run([&](VkCommandBuffer commands) {
      heaps.Bind(commands);
      dispatch(commands);
      SetWidth(luma, 7);
      dispatch(commands, SECOND_WORD);
   });
   Expect("heaps: a dispatch with Luma's textures and samplers", first, GetTexturesResult(6));
   Expect("heaps: the next one, with another texture", test.Read(SECOND_WORD), GetTexturesResult(7));
   Expect("heaps: commands recorded before the texture changed", test.Run(recorded), GetTexturesResult(6));
   const uint32_t before = test.Run([&](VkCommandBuffer commands) {
      heaps.Bind(commands);
      dispatch(commands);
      others.Bind(commands);
      dispatch(commands, SECOND_WORD);
   });
   Expect("heaps: a dispatch before others are bound", before, GetTexturesResult(7));
   Expect("heaps: the one after them, whose memory the game maps to its own size", test.Read(SECOND_WORD), GetTexturesResult(7));
   VkPipelineCreateFlags2CreateInfoKHR flags = HEAP_PIPELINE;
   const VkPipeline graphics = CreateTexturesPipeline(VK_NULL_HANDLE, &flags);
   Expect("heaps: a draw with them", test.Draw(graphics, [&](VkCommandBuffer commands) { heaps.Bind(commands); }), GetTexturesResult(7));
   const auto bind_second = [&](VkCommandBuffer commands) {
      heaps.Bind(commands);
      PushTarget(commands, address + SECOND_WORD * sizeof(uint32_t));
   };
   TestPasses(test, luma, "heaps", compute, graphics, bind_second, 7, 4); // With push data of the module's own before each dispatch

   const VkCommandBufferInheritanceDescriptorHeapInfoEXT inherited = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_DESCRIPTOR_HEAP_INFO_EXT,
      .pSamplerHeapBindInfo = &heaps.samplers.bind,
      .pResourceHeapBindInfo = &heaps.resources.bind};
   // With what NVIDIA's driver lets a game have before them, off
   const VkCommandBufferInheritanceViewportScissorInfoNV rects = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_VIEWPORT_SCISSOR_INFO_NV, .pNext = &inherited};
   const VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO,
      .pNext = HasExtension(VK_NV_INHERITED_VIEWPORT_SCISSOR_EXTENSION_NAME) ? static_cast<const void*>(&rects) : &inherited};
   const VkCommandBuffer secondary = AllocateCommands(test.pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
   Begin(secondary, &inheritance, false);
   dispatch(secondary);
   End(secondary);
   Expect("heaps: a secondary command buffer that inherits them", test.Run([&](VkCommandBuffer commands) {
      heaps.Bind(commands);
      vkCmdExecuteCommands(commands, 1, &secondary);
   }),
      GetTexturesResult(7));

   // Filled by the GPU to their ends, after Luma wrote its samplers
   Expect("heaps: the game's fill of others", test.Run([&](VkCommandBuffer commands) {
      vkCmdFillBuffer(commands, others.resources.buffer, 0, VK_WHOLE_SIZE, 0xCDCDCDCD);
      vkCmdFillBuffer(commands, others.samplers.buffer, 0, VK_WHOLE_SIZE, 0xCDCDCDCD);
      constexpr VkMemoryBarrier BARRIER = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
      vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &BARRIER, 0, nullptr, 0, nullptr);
      others.Bind(commands);
      dispatch(commands);
   }),
      GetTexturesResult(7));

   // The game's shader runs where Luma's can't have its descriptors, and the reason is known
   const auto refuse = [&](const std::string& what, uint32_t found, std::string_view reason) {
      char error[256] = {};
      get_blocks(error, sizeof(error));
      Expect("heaps: " + what + ": the game's shader", found, GAMES);
      Report(std::string_view(error).contains(reason), "heaps: " + what + ": the reason", error);
   };
   refuse("none is bound", test.Run([&](VkCommandBuffer commands) {
      dispatch(commands);
      // Bound now, under the same pipeline
      heaps.Bind(commands);
      PushTarget(commands, address + SECOND_WORD * sizeof(uint32_t));
      vkCmdDispatch(commands, 1, 1, 1);
   }),
      "none is bound");
   Expect("heaps: the next dispatch, with them bound", test.Read(SECOND_WORD), GetTexturesResult(7));
   refuse("memory that isn't mapped", run(CreateHeaps(properties, Mapping::None)), "resource heap: the CPU doesn't have its memory mapped");
   GameHeaps halves = CreateHeaps(properties);
   halves.resources = GameHeap(halves.resources.bind.heapRange.size * 2, halves.resources.bind.reservedRangeSize, Mapping::Whole);
   halves.resources.bind.heapRange.size /= 2;
   halves.resources.bind.reservedRangeOffset = halves.resources.bind.heapRange.size - halves.resources.bind.reservedRangeSize;
   refuse("a heap in the first half of its buffer", run(halves), "resource heap: it isn't at the end of its buffer");
   GameHeaps full = CreateHeaps(properties);
   full.samplers = GameHeap(properties.maxSamplerHeapSize - full.samplers.bind.reservedRangeSize, full.samplers.bind.reservedRangeSize, Mapping::Whole);
   refuse("a sampler heap of the largest size", run(full), "sampler heap: it would be larger than the device's");

   // Blocks that recorded commands read aren't written again
   constexpr uint32_t BLOCKS = 256;
   const GameHeaps crowded = CreateHeaps(properties);
   char error[256] = {};
   const uint32_t others_blocks = get_blocks(error, sizeof(error));
   std::vector<VkCommandBuffer> all;
   for (uint32_t width = 1; width <= BLOCKS + 1; width++)
   {
      SetWidth(luma, width);
      all.push_back(test.Record([&](VkCommandBuffer commands) {
         crowded.Bind(commands);
         dispatch(commands);
      }));
   }
   Expect("heaps: the blocks in use", get_blocks(error, sizeof(error)) - others_blocks, BLOCKS);
   refuse("more textures than there are blocks", test.Run(all.back()), "256 blocks of textures in the game's resource heap are all in use");
   uint32_t right = 0;
   for (uint32_t width = 1; width <= BLOCKS; width += BLOCKS - 1)
      right += test.Run(all[width - 1]) == GetTexturesResult(width);
   Expect("heaps: the first and the last commands with one", right, 2);
   vkFreeCommandBuffers(device, test.pool, uint32_t(all.size()), all.data());
   Expect("heaps: the blocks in use after their commands are freed", get_blocks(error, sizeof(error)), others_blocks);
   Expect("heaps: a dispatch after that", run(crowded), GetTexturesResult(BLOCKS + 1));

   // Commands that switch between two views all the time
   const uint32_t blocks_unswitched = get_blocks(error, sizeof(error));
   bool written = false;
   const VkCommandBuffer switched = test.Record([&](VkCommandBuffer commands) {
      crowded.Bind(commands);
      written = Get<bool (*)(VkCommandBuffer, uint32_t)>(luma, "LumaVariantsSwitchBlocks")(commands, 8);
   });
   Report(written, "heaps: commands that switch between two views", error);
   Expect("heaps: the blocks they use", get_blocks(error, sizeof(error)) - blocks_unswitched, 2);
   vkFreeCommandBuffers(device, test.pool, 1, &switched);

   // Nor those of commands with two, each for a half of them where Luma split them
   const uint32_t blocks_before = get_blocks(error, sizeof(error));
   const VkCommandBuffer halved = test.Record([&](VkCommandBuffer commands) {
      crowded.Bind(commands);
      SetWidth(luma, 11);
      dispatch(commands);
      SetWidth(luma, 12);
      dispatch(commands, SECOND_WORD);
   });
   all.assign(1, halved);
   for (uint32_t width = 1; width <= BLOCKS; width++)
   {
      SetWidth(luma, 100 + width);
      all.push_back(test.Record([&](VkCommandBuffer commands) {
         crowded.Bind(commands);
         dispatch(commands);
      }));
   }
   Expect("heaps: the blocks in use, two of them by one command buffer", get_blocks(error, sizeof(error)) - others_blocks, BLOCKS);
   Expect("heaps: its first dispatch", test.Run(halved), GetTexturesResult(11));
   Expect("heaps: its second", test.Read(SECOND_WORD), GetTexturesResult(12));
   vkFreeCommandBuffers(device, test.pool, uint32_t(all.size()), all.data());
   Expect("heaps: the blocks in use after it's freed too", get_blocks(error, sizeof(error)), blocks_before);
   Report(heaps.resources.IsUntouched() && heaps.samplers.IsUntouched() && others.resources.IsUntouched() && others.samplers.IsUntouched(), "heaps: the game's descriptors are as it wrote them");
}

// Luma's addresses and indices are in the last push data, which a ray tracing pipeline of the game's may read. `heaps`: null where `shader` needs none.
void TestHeapRays(Test& test, const char* shader, const GameHeaps* heaps, uint32_t wanted)
{
   constexpr uint32_t PUSH_WORDS = 64, LUMA_WORD = 58;
   constexpr uint32_t RESULTS[] = {8, 9, 4, 5, 6, 7}; // Where the rays write those from LUMA_WORD on
   constexpr uint32_t THIRD_WORD = 32; // For other rays
   static constexpr uint32_t PART[] = {200, 201};
   const VkPipeline game = CreateComputePipeline(VK_NULL_HANDLE, LoadShader("HeapPlainCS"), "HeapPlainCS", &HEAP_PIPELINE);
   const VkPipeline compute = CreateComputePipeline(VK_NULL_HANDLE, LoadShader(shader), shader, &HEAP_PIPELINE);
   const VkPipelineShaderStageCreateInfo stage = GetStage(VK_SHADER_STAGE_RAYGEN_BIT_KHR, LoadShader("HeapRays"), "HeapRays");
   const VkRayTracingShaderGroupCreateInfoKHR group = {.sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR,
      .type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR,
      .generalShader = 0,
      .closestHitShader = VK_SHADER_UNUSED_KHR,
      .anyHitShader = VK_SHADER_UNUSED_KHR,
      .intersectionShader = VK_SHADER_UNUSED_KHR};
   const VkRayTracingPipelineCreateInfoKHR info = {.sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR,
      .pNext = &HEAP_PIPELINE,
      .stageCount = 1,
      .pStages = &stage,
      .groupCount = 1,
      .pGroups = &group,
      .maxPipelineRayRecursionDepth = 1};
   VkPipeline rays = VK_NULL_HANDLE;
   Check(vkCreateRayTracingPipelinesKHR(device, VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &info, nullptr, &rays), "vkCreateRayTracingPipelinesKHR");
   cleanup.push_back([rays] { vkDestroyPipeline(device, rays, nullptr); });
   constexpr VkDeviceSize ALIGNMENT = 64, HANDLE_SIZE = 32; // The largest base alignment and the only handle size there is
   const Buffer table = CreateBuffer(ALIGNMENT * 2, VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
   const VkDeviceAddress table_address = Align(GetAddress(table.buffer), ALIGNMENT);
   Check(vkGetRayTracingShaderGroupHandlesKHR(device, rays, 0, 1, HANDLE_SIZE, table.data + (table_address - GetAddress(table.buffer))), "vkGetRayTracingShaderGroupHandlesKHR");

   const VkDeviceAddress address = GetAddress(test.result.buffer);
   std::array<uint32_t, PUSH_WORDS> data = {};
   for (uint32_t i = 0; i < PUSH_WORDS; i++)
      data[i] = 100 + i;
   const auto push = [](VkCommandBuffer commands, VkDeviceAddress target, std::span<uint32_t> words) {
      memcpy(words.data(), &target, sizeof(target));
      const VkPushDataInfoEXT pushed = {.sType = VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT, .data = {words.data(), words.size_bytes()}};
      vkCmdPushDataEXT(commands, &pushed);
   };
   const uint32_t first = test.Run([&](VkCommandBuffer commands) {
      if (heaps)
         heaps->Bind(commands);
      push(commands, address, data);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, compute);
      vkCmdDispatch(commands, 1, 1, 1);
      WaitForShaders(commands);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, rays);
      const VkStridedDeviceAddressRegionKHR raygen = {table_address, ALIGNMENT, ALIGNMENT}, none = {};
      vkCmdTraceRaysKHR(commands, &raygen, &none, &none, &none, 1, 1, 1);
      WaitForShaders(commands);
      push(commands, address + SECOND_WORD * sizeof(uint32_t), std::span(data).first(2));
      vkCmdDispatch(commands, 1, 1, 1);
      // Two of the words Luma's are in, while a pipeline that doesn't have them is bound
      WaitForShaders(commands);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, game);
      const VkPushDataInfoEXT part = {
         .sType = VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT, .offset = LUMA_WORD * sizeof(uint32_t), .data = {PART, sizeof(PART)}};
      vkCmdPushDataEXT(commands, &part);
      const VkDeviceAddress third = address + THIRD_WORD * sizeof(uint32_t);
      push(commands, third, std::span(data).first(2));
      vkCmdTraceRaysKHR(commands, &raygen, &none, &none, &none, 1, 1, 1);
   });
   Expect(std::string(shader) + "'s replacement with descriptor heaps", first, wanted);
   for (uint32_t i = 0; i < std::size(RESULTS); i++)
      Expect("the game's push data after it wrote a part of it, word " + std::to_string(LUMA_WORD + i), test.Read(THIRD_WORD + RESULTS[i]), i < std::size(PART) ? PART[i] : 100 + LUMA_WORD + i);
   for (uint32_t i = 0; i < std::size(RESULTS); i++)
      Expect("ray tracing reads the game's push data, word " + std::to_string(LUMA_WORD + i), test.Read(RESULTS[i]), 100 + LUMA_WORD + i);
   Expect("the replaced shader after it, without another bind", test.Read(SECOND_WORD), wanted);
}

// Luma's push data goes behind the game's, in the last 24 bytes: a block may end right where they begin
void TestPushDataEnd(Test& test)
{
   const VkDeviceSize size = GetProperties<VkPhysicalDeviceDescriptorHeapPropertiesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_PROPERTIES_EXT).maxPushDataSize;
   if (size != 256)
      return Report(false, "the heaps' push data", std::to_string(size) + " bytes, the shaders are for 256");
   for (const auto& [shader, bytes, wanted] : {std::tuple("HeapFullCS", 232, REPLACED), std::tuple("HeapOverCS", 240, 1u)})
   {
      const VkPipeline pipeline = CreateComputePipeline(VK_NULL_HANDLE, LoadShader(shader), shader, &HEAP_PIPELINE);
      const uint32_t result = test.Run([&](VkCommandBuffer commands) {
         std::array<uint32_t, 64> data;
         data.fill(7);
         const VkDeviceAddress target = GetAddress(test.result.buffer);
         memcpy(data.data(), &target, sizeof(target));
         const VkPushDataInfoEXT pushed = {.sType = VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT, .data = {data.data(), size_t(bytes)}};
         vkCmdPushDataEXT(commands, &pushed);
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
         vkCmdDispatch(commands, 1, 1, 1);
      });
      Expect("heaps: a push constant block of " + std::to_string(bytes) + " bytes", result, wanted);
   }
}

void TestRays(Test& test, HMODULE luma)
{
   TestHeapRays(test, "HeapCS", nullptr, REPLACED);
   SetWidth(luma, 9);
   const GameHeaps heaps = CreateHeaps(GetProperties<VkPhysicalDeviceDescriptorHeapPropertiesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_PROPERTIES_EXT));
   TestHeapRays(test, "HeapTexturesCS", &heaps, GetTexturesResult(9));
}

void TestChecks(HMODULE luma)
{
   const auto reflect = Get<bool (*)(const char*, bool, uint32_t*, uint32_t*)>(luma, "LumaVariantsReflect");
   const auto fits = Get<bool (*)(const char*, const char*)>(luma, "LumaVariantsFits");
   uint32_t inputs = 0, targets = 0;
   const bool reflected = reflect("VariantsGame", true, &inputs, &targets) && inputs == 0x37E && targets == 0b110;
   Report(reflected, "the locations of a block, an array, a matrix and doubles", reflected ? "" : std::to_string(inputs) + " and " + std::to_string(targets));
   Report(!reflect("VariantsGame", false, &inputs, &targets), "a pixel shader's module has no vertex shader");
   Report(reflect("Both", true, &inputs, &targets) && inputs == 1 && targets == 1 && reflect("Both", false, &inputs, &targets) && inputs == 0 && targets == 0,
      "each entry point of a module has its own inputs and outputs");
   // Many of these in one struct took forever to count
   constexpr uint32_t OWN_TYPE[] = {0x07230203, 0x10000, 0, 7, 0, 5u << 16 | 15, 4, 1, 'm', 3, 4u << 16 | 71, 3, 30, 0, 3u << 16 | 30, 5, 5, 4u << 16 | 32, 6, 3, 5, 4u << 16 | 59, 6, 3, 3};
   if (FILE* file = nullptr; fopen_s(&file, "OwnType.spv", "wb") == 0)
   {
      fwrite(OWN_TYPE, 1, sizeof(OWN_TYPE), file);
      fclose(file);
   }
   Report(!reflect("OwnType", true, &inputs, &targets), "a module with a struct of itself is refused");
   Report(fits("VariantsGame", "FittingPS"), "a shader that reads the game's inputs and its writable buffer may replace it");
   char error[256] = {};
   Get<void (*)(const char*, char*, size_t)>(luma, "LumaVariantsPurple")("Both", error, sizeof(error));
   Report(std::string_view(error) == "it writes no color of 32 bit floats", "the trace's purple isn't written to another entry point's outputs", error);
   for (const auto& [name, what] : {std::pair("OtherInputPS", "an input the game's doesn't have"), std::pair("WritingPS", "a write to a buffer the game's only reads"),
           std::pair("ImagePS", "a storage image where the game's has a texture"), std::pair("MissingPS", "a buffer the game's doesn't have"), std::pair("PlainCS", "a stage the game's module doesn't have")})
      Report(!fits("VariantsGame", name), std::string(what) + " is refused");
}

// State that Vulkan let games leave as garbage, which a page that can't be read stands for
void TestUnusedState(HMODULE luma, VkPipelineLayout layout)
{
   const auto copy = Get<bool (*)(VkDevice, const VkGraphicsPipelineCreateInfo*)>(luma, "LumaVariantsCopy");
   const void* const garbage = VirtualAlloc(nullptr, 1, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS);
   const VkPipelineShaderStageCreateInfo vertex = GetStage(VK_SHADER_STAGE_VERTEX_BIT, LoadShader("TriangleVS"), "TriangleVS");
   static constexpr VkSubpassDescription SUBPASS = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS};
   constexpr VkRenderPassCreateInfo PASS_INFO = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .subpassCount = 1, .pSubpasses = &SUBPASS};
   const VkRenderPass pass = CREATE(RenderPass, PASS_INFO);
   constexpr VkPipelineRenderingCreateInfo NO_TARGETS = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
   for (const bool dynamic_rendering : {false, true})
   {
      GraphicsPipelineState state(layout, dynamic_rendering ? VK_NULL_HANDLE : pass, vertex, vertex);
      state.info.pNext = dynamic_rendering ? &NO_TARGETS : nullptr;
      state.info.stageCount = 1;
      state.info.pDepthStencilState = static_cast<const VkPipelineDepthStencilStateCreateInfo*>(garbage);
      state.info.pColorBlendState = static_cast<const VkPipelineColorBlendStateCreateInfo*>(garbage);
      Report(copy(device, &state.info), std::string("the state of targets that ") + (dynamic_rendering ? "dynamic rendering" : "a subpass") + " doesn't have isn't read");
   }
   GraphicsPipelineState state(layout, VK_NULL_HANDLE, vertex, vertex);
   state.info.stageCount = 1;
   constexpr VkDynamicState BLENDING[] = {VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT, VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT, VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT};
   state.info.pNext = &RENDERING;
   state.blend.pAttachments = static_cast<const VkPipelineColorBlendAttachmentState*>(garbage);
   state.dynamic = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = uint32_t(std::size(BLENDING)), .pDynamicStates = BLENDING};
   Report(copy(device, &state.info), "blending that is all dynamic isn't read");
   state.dynamic.dynamicStateCount--;
   Report(!copy(device, &state.info), "blending with a static write mask is");

   GraphicsPipelineState sampled(layout, VK_NULL_HANDLE, vertex, vertex);
   sampled.info.stageCount = 1;
   sampled.info.pNext = &RENDERING;
   sampled.multisample.pSampleMask = static_cast<const VkSampleMask*>(garbage);
   Report(!copy(device, &sampled.info), "a static sample mask is read");
   constexpr VkDynamicState SAMPLE_MASK = VK_DYNAMIC_STATE_SAMPLE_MASK_EXT;
   sampled.dynamic = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 1, .pDynamicStates = &SAMPLE_MASK};
   Report(copy(device, &sampled.info), "a dynamic one isn't");
   VkPipelineSampleLocationsStateCreateInfoEXT locations = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT,
      .sampleLocationsEnable = VK_TRUE,
      .sampleLocationsInfo = {.sType = VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT, .sampleLocationsCount = 1, .pSampleLocations = static_cast<const VkSampleLocationEXT*>(garbage)}};
   sampled.multisample.pNext = &locations;
   Report(!copy(device, &sampled.info), "sample locations are read");
   locations.sampleLocationsEnable = VK_FALSE;
   Report(copy(device, &sampled.info), "disabled ones aren't");

   const auto share = Get<void (*)(VkDevice, VkRenderPass, const VkRenderPassCreateInfo*)>(luma, "LumaVariantsSharePass");
   share(device, pass, &PASS_INFO);
   GraphicsPipelineState shared(layout, pass, vertex, vertex);
   shared.info.stageCount = 1;
   shared.info.pDepthStencilState = static_cast<const VkPipelineDepthStencilStateCreateInfo*>(garbage);
   shared.info.pColorBlendState = static_cast<const VkPipelineColorBlendStateCreateInfo*>(garbage);
   Report(copy(device, &shared.info), "nor is that of targets a subpass doesn't have, once another pass with its handle is destroyed");
}
} // namespace

int main(int argc, char** argv)
{
   if (argc < 3)
      Fail("usage: nvidia|amd <the module's vulkan-1.dll>", argc);
   SetEnvironmentVariableA("LUMA_TEST_VARIANTS", "1");
   const HMODULE luma = LoadLibraryA(argv[2]);
   if (!luma)
      Fail("the module's vulkan-1.dll", GetLastError());
   const auto is_ready = Get<bool (*)(VkDevice, const char*)>(luma, "LumaVariantsReady");

   CreateInstance("Luma variants test", VK_API_VERSION_1_3, &OnMessage, {"VK_LAYER_LUMA_present", VALIDATION_LAYER});
   const auto share = Get<PresentLayerSharePipelines>(GetModuleHandleW(L"PresentLayer.dll"), "SharePipelines");
   FindGpu(argv[1]);
   const uint32_t family = FindGraphicsFamily();
   WindowSwapchain swapchain = {.window = CreateAppWindow(L"Luma Vulkan variants test", 160, 90)};
   swapchain.surface = CreateSurface(swapchain.window, family);
   const bool heaps = HasExtension(VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME);
   const bool rays = heaps && HasExtension(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME); // NVIDIA's 32 bit driver has none
   const bool descriptor_buffers = HasExtension(VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME);
   std::vector<const char*> extensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME, VK_KHR_MAINTENANCE_5_EXTENSION_NAME};
   if (heaps)
      extensions.insert(extensions.end(), {VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME, "VK_KHR_shader_untyped_pointers"});
   if (rays)
      extensions.insert(extensions.end(), {VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME, VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME});
   if (heaps && HasExtension(VK_NV_INHERITED_VIEWPORT_SCISSOR_EXTENSION_NAME))
      extensions.push_back(VK_NV_INHERITED_VIEWPORT_SCISSOR_EXTENSION_NAME);
   if (descriptor_buffers)
      extensions.push_back(VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME);
   const bool identifiers = HasExtension(VK_EXT_SHADER_MODULE_IDENTIFIER_EXTENSION_NAME);
   if (identifiers)
      extensions.push_back(VK_EXT_SHADER_MODULE_IDENTIFIER_EXTENSION_NAME);
   VkPhysicalDeviceDescriptorHeapFeaturesEXT heap_features = {.descriptorHeap = VK_TRUE};
   VkPhysicalDeviceAccelerationStructureFeaturesKHR structures = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, .pNext = &heap_features, .accelerationStructure = VK_TRUE};
   VkPhysicalDeviceRayTracingPipelineFeaturesKHR rays_features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR, .pNext = &structures, .rayTracingPipeline = VK_TRUE};
   VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT libraries = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT, .pNext = rays ? static_cast<void*>(&rays_features) : (heaps ? &heap_features : nullptr), .graphicsPipelineLibrary = VK_TRUE};
   VkPhysicalDeviceMaintenance5FeaturesKHR maintenance5 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR, .pNext = &libraries, .maintenance5 = VK_TRUE};
   VkPhysicalDeviceDescriptorBufferFeaturesEXT buffer_features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT, .pNext = &maintenance5, .descriptorBuffer = VK_TRUE};
   VkPhysicalDeviceShaderModuleIdentifierFeaturesEXT identifier_features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MODULE_IDENTIFIER_FEATURES_EXT,
      .pNext = descriptor_buffers ? static_cast<void*>(&buffer_features) : &maintenance5,
      .shaderModuleIdentifier = VK_TRUE};
   VkPhysicalDeviceVulkan13Features features13 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = identifiers ? &identifier_features : identifier_features.pNext, .pipelineCreationCacheControl = VK_TRUE, .dynamicRendering = VK_TRUE};
   const VkPhysicalDeviceVulkan12Features features12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &features13, .bufferDeviceAddress = VK_TRUE};
   constexpr VkPhysicalDeviceFeatures FEATURES = {.shaderFloat64 = VK_TRUE, .shaderInt64 = VK_TRUE};
   const VkDeviceQueueCreateInfo queue_info = GetQueueInfo(family);
   CreateDevice({.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &features12,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queue_info,
      .enabledExtensionCount = uint32_t(extensions.size()),
      .ppEnabledExtensionNames = extensions.data(),
      .pEnabledFeatures = &FEATURES});
   VK_VARIANTS_FUNCTIONS(LOAD_DEVICE)
   if (heaps)
   {
      VK_HEAP_FUNCTIONS(LOAD_DEVICE)
   }
   if (rays)
   {
      VK_RAYS_FUNCTIONS(LOAD_DEVICE)
   }
   if (descriptor_buffers)
   {
      VK_DESCRIPTOR_BUFFER_FUNCTIONS(LOAD_DEVICE)
   }

   Test test = {.queue = GetQueue(family), .pool = CreateCommandPool(family), .fence = CreateFence()};
   swapchain.Create(160, 90);
   const VkCommandBuffer frame = AllocateCommands(test.pool);
   const VkSemaphore acquired = CreateSemaphoreObject();
   const auto is_missing = [&](const char* name) { return !is_ready(device, name); };
   constexpr const char* REPLACED_SHADERS[] = {"ReplacedCS", "SharedCS", "HeapCS", "Both", "LibraryPS", "TexturesCS", "HeapTexturesCS", "TexturesPS"};
   const uint64_t start = GetTickCount64();
   while (std::ranges::any_of(REPLACED_SHADERS, is_missing))
   {
      if (GetTickCount64() - start > 60'000) // As in TrackingTest.cpp
         Fail("Luma's shaders aren't compiled", 0);
      PumpMessages();
      const uint32_t image = swapchain.Acquire(acquired);
      Begin(frame);
      ClearForPresent(frame, swapchain.images[image]);
      End(frame);
      Submit(test.queue, frame, acquired, swapchain.rendered[image], test.fence);
      Present(test.queue, swapchain.handle, image, swapchain.rendered[image]);
      WaitAndReset(test.fence);
   }

   constexpr VkDescriptorSetLayoutBinding BINDINGS[] = {
      {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT}, {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
   constexpr VkDescriptorPoolSize SIZES[] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3}};
   const VkDescriptorSetLayout set_layout = CreateSetLayout(std::span(BINDINGS).first(1)), other_set_layout = CreateSetLayout(BINDINGS);
   const VkDescriptorPool set_pool = CreateSetPool(2, SIZES);
   test.result = CreateBuffer(Test::RESULT_SIZE, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
   test.set_layout = set_layout;
   test.layout = CreatePipelineLayout({&set_layout, 1});
   test.other_layout = CreatePipelineLayout({&other_set_layout, 1});
   test.set = AllocateSet(set_pool, set_layout);
   test.other_set = AllocateSet(set_pool, other_set_layout);
   const VkDescriptorBufferInfo buffer_info = {.buffer = test.result.buffer, .range = VK_WHOLE_SIZE};
   for (const VkDescriptorSet set : {test.set, test.other_set})
   {
      const VkWriteDescriptorSet write = {
         .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &buffer_info};
      vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
   }
   test.target = CreateBoundImage(GetImageInfo(TARGET_SIZE, TARGET_SIZE, TARGET_FORMAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT));
   test.view = CreateView(test.target, TARGET_FORMAT);
   const VkPipelineLayout empty_layout = CreatePipelineLayout({});

   TestThreads(test);
   TestPatch(test);
   TestSharedHandle(test, share);
   TestCaches(test, luma);
   TestEntryPoints(test, luma, empty_layout);
   if (identifiers)
      TestIdentifiers(luma, empty_layout);
   else
      Report(false, "shader module identifiers", "both drivers should have them");
   TestLibraries(test, empty_layout);
   TestUnblended(test, luma, empty_layout);
   TestSetTextures(test, luma, empty_layout);
   if (descriptor_buffers)
      TestDescriptorBuffers(test, luma, empty_layout);
   else if (sizeof(void*) == 8)
      Report(false, "descriptor buffers", "both drivers should have them");
   else
      printf("  skipped: descriptor buffers, the device has none\n");
   const bool is_nvidia64 = sizeof(void*) == 8 && strcmp(argv[1], "nvidia") == 0;
   if (heaps)
   {
      TestPushDataEnd(test);
      TestHeapTextures(test, luma);
   }
   else if (is_nvidia64)
      Report(false, "descriptor heaps", "NVIDIA's driver should have them");
   else
      printf("  skipped: descriptor heaps, the device has none\n");
   if (rays)
      TestRays(test, luma);
   else if (is_nvidia64)
      Report(false, "ray tracing with descriptor heaps", "NVIDIA's driver should have it");
   else
      printf("  skipped: ray tracing with descriptor heaps, the device can't have both\n");
   TestChecks(luma);
   Report(Get<bool (*)(VkDevice)>(luma, "LumaVariantsArena")(device), "a command buffer's memory used again has no room for more than a page of it");
   TestUnusedState(luma, empty_layout);

   DestroyDevice(swapchain.handle);
   EndApp();
}
