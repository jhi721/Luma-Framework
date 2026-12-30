// What following a game's calls costs the CPU: the time of each kind of call, on 1, 4 and 8 threads at once, and in frames of their own the allocations and
// locks of Luma's. Check.py starts it with several builds in turns, and without Luma for the driver's own time.
// Usage: CostTest.exe nvidia|amd <the module's vulkan-1.dll>|none [validate]. Exit code: the failures.
// It prints "result <motion vectors> <threads> <phase> <ns> <allocations> <bytes> <locks> <waits> <ns waited>", all per operation, and "value <name> <number>".

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <Windows.h>

#include <Psapi.h>
#include <malloc.h>

#include "../VulkanCaptureTest/VulkanApp.hpp"
#include "Motion.hpp"

namespace {
// clang-format off
#define VK_COST_FUNCTIONS(X) X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdPushDescriptorSetKHR) X(vkResetDescriptorPool) X(vkCreateDescriptorUpdateTemplate) \
   X(vkDestroyDescriptorUpdateTemplate) X(vkUpdateDescriptorSetWithTemplate) X(vkCmdWriteTimestamp) X(vkCmdUpdateBuffer) \
   X(vkCmdSetCullMode) X(vkCmdSetFrontFace) X(vkCmdSetDepthTestEnable) X(vkCmdSetDepthWriteEnable) X(vkCmdSetDepthCompareOp)
// clang-format on
VK_COST_FUNCTIONS(DECLARE)

constexpr uint32_t SIZE = 64, IMAGES = 4, MAX_THREADS = 8;
constexpr uint32_t DESCRIPTORS = 2 + IMAGES; // Of a set
constexpr uint32_t KEPT_SETS = 4096; // No frame changes them, like a game's materials. They make the tables as large as in a game.
constexpr uint32_t LAYOUTS = 32; // Of the mixed sets, one for each combination of the other stages with the fragment one
constexpr uint32_t PIPELINES = 256; // That the threads bind in turns, as many as a game's frame has
constexpr VkDeviceSize SLOT = 256; // The constants of a draw
constexpr VkFormat COLOR = VK_FORMAT_R32_SFLOAT, DEPTH = VK_FORMAT_D32_SFLOAT;

constexpr float QUAD[4][3] = {{-0.05f, -0.05f, 0.5f}, {0.05f, -0.05f, 0.5f}, {0.05f, 0.05f, 0.5f}, {-0.05f, 0.05f, 0.5f}};
constexpr uint16_t INDICES[] = {0, 1, 2, 0, 2, 3};

// ---- What Luma allocates and locks, by its imports ----

// Of this thread
struct Counts
{
   uint64_t allocations = 0, allocated = 0, freed = 0; // The last two in bytes
   uint64_t locks = 0, waits = 0, waited = 0; // The last one in ticks
};

thread_local constinit Counts counts;

int64_t GetTicks()
{
   LARGE_INTEGER ticks;
   QueryPerformanceCounter(&ticks);
   return ticks.QuadPart;
}

void* Added(void* memory)
{
   if (memory)
   {
      counts.allocations++;
      counts.allocated += _msize(memory);
   }
   return memory;
}

void* __cdecl CountedMalloc(size_t size) { return Added(malloc(size)); }

void* __cdecl CountedCalloc(size_t count, size_t size) { return Added(calloc(count, size)); }

void __cdecl CountedFree(void* memory)
{
   if (memory)
      counts.freed += _msize(memory);
   free(memory);
}

void* __cdecl CountedRealloc(void* memory, size_t size)
{
   const size_t before = memory ? _msize(memory) : 0;
   void* const moved = realloc(memory, size);
   if (moved || size == 0)
      counts.freed += before;
   return Added(moved);
}

// Tries the lock first, to count and time only the waits for another thread
template <typename Try, typename Wait>
void CountLock(Try&& try_lock, Wait&& wait)
{
   counts.locks++;
   if (try_lock())
      return;
   counts.waits++;
   const int64_t start = GetTicks();
   wait();
   counts.waited += uint64_t(GetTicks() - start);
}

void WINAPI CountedExclusive(PSRWLOCK lock)
{
   CountLock([&] { return TryAcquireSRWLockExclusive(lock) != 0; }, [&] { AcquireSRWLockExclusive(lock); });
}

void WINAPI CountedShared(PSRWLOCK lock)
{
   CountLock([&] { return TryAcquireSRWLockShared(lock) != 0; }, [&] { AcquireSRWLockShared(lock); });
}

using MutexFunction = int(__cdecl*)(void*); // 0: it's locked
MutexFunction lock_mutex = nullptr, try_mutex = nullptr;

int __cdecl CountedMutex(void* mutex)
{
   int result = 0;
   CountLock([&] { return try_mutex(mutex) == 0; }, [&] { result = lock_mutex(mutex); });
   return result;
}

struct Import
{
   const char* name = nullptr;
   void* counted = nullptr;
   std::vector<std::pair<void**, void*>> entries = {}; // With what they had
};

Import imports[] = {{"malloc", reinterpret_cast<void*>(&CountedMalloc)}, {"calloc", reinterpret_cast<void*>(&CountedCalloc)}, {"realloc", reinterpret_cast<void*>(&CountedRealloc)},
   {"free", reinterpret_cast<void*>(&CountedFree)}, {"AcquireSRWLockExclusive", reinterpret_cast<void*>(&CountedExclusive)}, {"AcquireSRWLockShared", reinterpret_cast<void*>(&CountedShared)},
   {"_Mtx_lock", reinterpret_cast<void*>(&CountedMutex)}};

void FindImports(HMODULE module)
{
   const HMODULE library = GetModuleHandleW(L"msvcp140.dll");
   lock_mutex = library ? reinterpret_cast<MutexFunction>(GetProcAddress(library, "_Mtx_lock")) : nullptr;
   try_mutex = library ? reinterpret_cast<MutexFunction>(GetProcAddress(library, "_Mtx_trylock")) : nullptr;
   if (!lock_mutex || !try_mutex)
      Fail("msvcp140.dll's mutexes", GetLastError());
   auto* const base = reinterpret_cast<std::byte*>(module);
   const auto* const headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
   const auto* library_entry = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);
   for (; library_entry->Name != 0; library_entry++)
   {
      const auto* name = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + library_entry->OriginalFirstThunk);
      auto* function = reinterpret_cast<void**>(base + library_entry->FirstThunk);
      for (; name->u1.AddressOfData != 0; name++, function++)
      {
         if (IMAGE_SNAP_BY_ORDINAL(name->u1.Ordinal))
            continue;
         const std::string_view found = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + name->u1.AddressOfData)->Name;
         for (Import& import : imports)
         {
            if (found == import.name)
               import.entries.emplace_back(function, *function);
         }
      }
   }
   for (const Import& import : imports)
      Report(!import.entries.empty(), std::string("Luma imports ") + import.name);
}

// Safe while Luma's threads run: the counted functions work on the same memory and locks as the original ones
void SetCounting(bool counting)
{
   for (const Import& import : imports)
   {
      for (const auto& [entry, original] : import.entries)
      {
         DWORD protection = 0;
         if (!VirtualProtect(entry, sizeof(*entry), PAGE_READWRITE, &protection))
            Fail("VirtualProtect", GetLastError());
         InterlockedExchangePointer(entry, counting ? import.counted : original);
         VirtualProtect(entry, sizeof(*entry), protection, &protection);
      }
   }
}

// ---- The scene ----

enum Phase : uint32_t
{
   Reset, // Of the pool with the last frame's sets
   AllocateSets, // One at a time
   Write, // All the descriptors of a set, a write each
   WriteOne, // One of them
   Template, // All of them
   MixedAllocate, // Like a game with many layouts: a handle has another one than in the last frame
   MixedWrite, // With samplers, which Luma upgrades
   MixedBind, // The first one since the write
   States, // Five of Vulkan 1.3's dynamic states, set in turns
   BindPipeline, // Of PIPELINES, half of which have a shader that the module patched
   BindFewPipelines, // The same few of them again and again
   Draw, // Again and again with the same state
   BoundDraw, // With a set and a dynamic offset of its own
   StateDraw, // With a viewport and a scissor of its own
   PushDraw, // With two pushed descriptors
   PHASES
};

constexpr const char* PHASE_NAMES[PHASES] = {"reset", "allocate", "write", "write_one", "template", "mixed_alloc", "mixed_write", "mixed_bind", "states", "bind_pipe", "bind_few", "draw", "bound_draw", "state_draw", "push_draw"};
constexpr uint32_t DRAWING_PHASES = PHASES - Draw;

// Starts each phase on all the threads at once. It spins, as waking a thread takes as long as some phases.
class Barrier
{
public:
   explicit Barrier(uint32_t count) : count(count) {}

   void Wait()
   {
      const uint32_t current = generation;
      if (++arrived == count)
      {
         arrived = 0;
         ++generation;
         return;
      }
      while (generation == current)
         YieldProcessor();
   }

private:
   const uint32_t count;
   std::atomic<uint32_t> arrived = 0, generation = 0;
};

struct TemplateData
{
   VkDescriptorBufferInfo buffers[2];
   VkDescriptorImageInfo images[IMAGES];
};

struct Worker
{
   VkDescriptorPool sets_pool = VK_NULL_HANDLE;
   VkCommandBuffer commands = VK_NULL_HANDLE;
   VkDescriptorPool mixed_pool = VK_NULL_HANDLE;
   std::vector<VkDescriptorSet> sets, mixed_sets;
   uint32_t frame = 0;
   uint32_t first_slot = 0;
   std::array<std::vector<double>, PHASES> ticks; // Of each frame
   std::array<Counts, PHASES> counted;
};

struct Test
{
   uint32_t operations = 1000; // Of each phase, on each thread
   VkQueue queue = VK_NULL_HANDLE;
   VkFence fence = VK_NULL_HANDLE;
   VkCommandBuffer first = VK_NULL_HANDLE, last = VK_NULL_HANDLE; // Of a frame, around the threads' ones
   VkQueryPool queries = VK_NULL_HANDLE;
   VkImage color = VK_NULL_HANDLE, depth = VK_NULL_HANDLE;
   VkImageView color_view = VK_NULL_HANDLE, depth_view = VK_NULL_HANDLE;
   VkDescriptorSetLayout set_layout = VK_NULL_HANDLE, push_set_layout = VK_NULL_HANDLE;
   VkPipelineLayout layout = VK_NULL_HANDLE, push_layout = VK_NULL_HANDLE;
   std::array<VkDescriptorSetLayout, LAYOUTS> mixed_set_layouts = {};
   std::array<VkPipelineLayout, LAYOUTS> mixed_layouts = {};
   VkSampler sampler = VK_NULL_HANDLE;
   VkPipeline pipeline = VK_NULL_HANDLE, push_pipeline = VK_NULL_HANDLE;
   std::array<VkPipeline, PIPELINES> pipelines = {};
   VkDescriptorUpdateTemplate update_template = VK_NULL_HANDLE;
   VkBuffer vertices = VK_NULL_HANDLE;
   Buffer indices, uniforms, storage;
   TemplateData descriptors = {};
   std::array<Worker, MAX_THREADS> workers;
};

struct
{
   void (*set)(const MotionOptions*) = nullptr;
   bool (*end_frame)(bool) = nullptr;
   bool (*end_scene)(MotionScene*) = nullptr;
   void (*stats)(MotionStats*) = nullptr;
   int64_t (*video_memory)() = nullptr; // In MB
} luma;

bool has_luma = false;

VkDescriptorPool CreateFramePool(uint32_t sets)
{
   const VkDescriptorPoolSize sizes[] = {
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, sets}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, sets}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, sets * IMAGES}};
   return CreateSetPool(sets, sizes);
}

std::array<VkWriteDescriptorSet, DESCRIPTORS> GetWrites(const Test& test)
{
   std::array<VkWriteDescriptorSet, DESCRIPTORS> writes;
   for (uint32_t i = 0; i < DESCRIPTORS; i++)
   {
      writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = i, .descriptorCount = 1};
      if (i < 2)
      {
         writes[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
         writes[i].pBufferInfo = &test.descriptors.buffers[i];
      }
      else
      {
         writes[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
         writes[i].pImageInfo = &test.descriptors.images[i - 2];
      }
   }
   return writes;
}

void WriteSet(std::array<VkWriteDescriptorSet, DESCRIPTORS>& writes, VkDescriptorSet set)
{
   for (VkWriteDescriptorSet& write : writes)
      write.dstSet = set;
   vkUpdateDescriptorSets(device, DESCRIPTORS, writes.data(), 0, nullptr);
}

VkPipeline CreateScenePipeline(VkPipelineLayout layout)
{
   constexpr VkVertexInputBindingDescription BINDING = {0, sizeof(QUAD[0]), VK_VERTEX_INPUT_RATE_VERTEX};
   constexpr VkVertexInputAttributeDescription ATTRIBUTE = {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0};
   const VkPipelineRenderingCreateInfo rendering = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &COLOR, .depthAttachmentFormat = DEPTH};
   GraphicsPipelineState state(layout, VK_NULL_HANDLE, GetStage(VK_SHADER_STAGE_VERTEX_BIT, LoadShader("MotionUniformVS"), "MotionUniformVS"),
      GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader("MotionPS"), "MotionPS"));
   state.vertex_input.vertexBindingDescriptionCount = state.vertex_input.vertexAttributeDescriptionCount = 1;
   state.vertex_input.pVertexBindingDescriptions = &BINDING;
   state.vertex_input.pVertexAttributeDescriptions = &ATTRIBUTE;
   state.depth_stencil.depthTestEnable = state.depth_stencil.depthWriteEnable = VK_TRUE;
   state.depth_stencil.depthCompareOp = VK_COMPARE_OP_LESS;
   state.info.pNext = &rendering;
   return state.Create();
}

// Each with a depth bias of its own, so that no two are alike
void CreatePipelines(Test& test)
{
   constexpr VkVertexInputBindingDescription BINDING = {0, sizeof(float) * 2, VK_VERTEX_INPUT_RATE_VERTEX};
   constexpr VkVertexInputAttributeDescription ATTRIBUTE = {0, 0, VK_FORMAT_R32G32_SFLOAT, 0};
   const VkPipelineRenderingCreateInfo rendering = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &COLOR, .depthAttachmentFormat = DEPTH};
   const VkPipelineLayout layout = CreatePipelineLayout({}, {VK_SHADER_STAGE_VERTEX_BIT, 0, 32});
   const VkShaderModule vertex = LoadShader("QuadVS"), patched = LoadShader("SaturatePS"), other = LoadShader("AsyncPS");
   for (uint32_t i = 0; i < PIPELINES; i++)
   {
      const bool is_patched = i & 1;
      GraphicsPipelineState state(layout, VK_NULL_HANDLE, GetStage(VK_SHADER_STAGE_VERTEX_BIT, vertex, "QuadVS"),
         GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, is_patched ? patched : other, is_patched ? "SaturatePS" : "AsyncPS"));
      state.vertex_input.vertexBindingDescriptionCount = state.vertex_input.vertexAttributeDescriptionCount = 1;
      state.vertex_input.pVertexBindingDescriptions = &BINDING;
      state.vertex_input.pVertexAttributeDescriptions = &ATTRIBUTE;
      state.rasterization.depthBiasEnable = VK_TRUE;
      state.rasterization.depthBiasConstantFactor = float(i + 1);
      state.info.pNext = &rendering;
      test.pipelines[i] = state.Create();
   }
   std::array<VkPipeline, PIPELINES> sorted = test.pipelines;
   std::ranges::sort(sorted);
   Report(std::ranges::adjacent_find(sorted) == sorted.end(), "the pipelines have handles of their own");
}

// In the GPU's memory: the motion vectors do more work for what the CPU could write each frame
VkBuffer CreateVertices()
{
   const VkBufferCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = sizeof(QUAD), .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
   const VkBuffer buffer = CREATE(Buffer, info);
   VkMemoryRequirements requirements = {};
   vkGetBufferMemoryRequirements(device, buffer, &requirements);
   const VkDeviceMemory memory = Allocate(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   cleanup.push_back([memory] { vkFreeMemory(device, memory, nullptr); });
   Check(vkBindBufferMemory(device, buffer, memory, 0), "vkBindBufferMemory");
   return buffer;
}

void CreateLayouts(Test& test)
{
   std::vector<VkDescriptorSetLayoutBinding> bindings = {
      {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT}, {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT}};
   for (uint32_t i = 0; i < IMAGES; i++)
      bindings.push_back({2 + i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT});
   test.set_layout = CreateSetLayout(bindings);
   test.layout = CreatePipelineLayout({&test.set_layout, 1});
   bindings.resize(2);
   bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; // A pushed one can't be dynamic
   test.push_set_layout = CreateSetLayout(bindings, VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR);
   test.push_layout = CreatePipelineLayout({&test.push_set_layout, 1});

   constexpr VkShaderStageFlagBits STAGES[] = {
      VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, VK_SHADER_STAGE_GEOMETRY_BIT, VK_SHADER_STAGE_COMPUTE_BIT};
   static_assert(LAYOUTS == 1 << std::size(STAGES));
   for (uint32_t i = 0; i < LAYOUTS; i++)
   {
      VkShaderStageFlags stages = VK_SHADER_STAGE_FRAGMENT_BIT;
      for (uint32_t j = 0; j < std::size(STAGES); j++)
         stages |= i >> j & 1 ? STAGES[j] : 0;
      std::array<VkDescriptorSetLayoutBinding, IMAGES> images;
      for (uint32_t j = 0; j < IMAGES; j++)
         images[j] = {j, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, stages};
      test.mixed_set_layouts[i] = CreateSetLayout(images);
      test.mixed_layouts[i] = CreatePipelineLayout({&test.mixed_set_layouts[i], 1});
   }
   constexpr VkSamplerCreateInfo SAMPLER = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
      .magFilter = VK_FILTER_LINEAR,
      .minFilter = VK_FILTER_LINEAR,
      .mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
      .maxLod = VK_LOD_CLAMP_NONE};
   test.sampler = CREATE(Sampler, SAMPLER);

   std::array<VkDescriptorUpdateTemplateEntry, DESCRIPTORS> entries;
   for (uint32_t i = 0; i < DESCRIPTORS; i++)
   {
      if (i < 2)
         entries[i] = {i, 0, 1, i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, offsetof(TemplateData, buffers) + i * sizeof(VkDescriptorBufferInfo), 0};
      else
         entries[i] = {i, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, offsetof(TemplateData, images) + (i - 2) * sizeof(VkDescriptorImageInfo), 0};
   }
   const VkDescriptorUpdateTemplateCreateInfo info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
      .descriptorUpdateEntryCount = DESCRIPTORS,
      .pDescriptorUpdateEntries = entries.data(),
      .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET,
      .descriptorSetLayout = test.set_layout};
   test.update_template = CREATE(DescriptorUpdateTemplate, info);
}

// The sets no frame changes. Prints how much memory Luma keeps for each.
void CreateKeptSets(const Test& test)
{
   const VkDescriptorPool pool = CreateFramePool(KEPT_SETS);
   std::array<VkWriteDescriptorSet, DESCRIPTORS> writes = GetWrites(test);
   SetCounting(true);
   const Counts before = counts;
   for (uint32_t i = 0; i < KEPT_SETS; i++)
      WriteSet(writes, AllocateSet(pool, test.set_layout));
   const Counts after = counts;
   SetCounting(false);
   const int64_t kept = int64_t(after.allocated - before.allocated) - int64_t(after.freed - before.freed);
   printf("value set_bytes %.1f\n", double(kept) / KEPT_SETS);
}

void CreateTest(Test& test, uint32_t family)
{
   const uint32_t slots = MAX_THREADS * DRAWING_PHASES * test.operations;
   test.queue = GetQueue(family);
   test.fence = CreateFence();
   constexpr VkQueryPoolCreateInfo QUERIES = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
   test.queries = CREATE(QueryPool, QUERIES);
   const VkCommandPool pool = CreateCommandPool(family);
   test.first = AllocateCommands(pool);
   test.last = AllocateCommands(pool);
   CreateLayouts(test);
   test.pipeline = CreateScenePipeline(test.layout);
   test.push_pipeline = CreateScenePipeline(test.push_layout);
   CreatePipelines(test);
   test.color = CreateBoundImage(GetImageInfo(SIZE, SIZE, COLOR, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT));
   test.color_view = CreateView(test.color, COLOR);
   test.depth = CreateBoundImage(GetImageInfo(SIZE, SIZE, DEPTH, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT));
   test.depth_view = CreateView(test.depth, DEPTH, VK_IMAGE_ASPECT_DEPTH_BIT);
   test.vertices = CreateVertices();
   test.indices = CreateBuffer(sizeof(INDICES), VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
   memcpy(test.indices.data, INDICES, sizeof(INDICES));
   test.storage = CreateBuffer(4096, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   test.uniforms = CreateBuffer(slots * SLOT, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
   for (uint32_t i = 0; i < slots; i++)
   {
      Object object; // Each at its own place, by which the motion vectors find it in the last frame
      object.world[3] = float(i % 211) / 211.f * 1.8f - 0.9f;
      object.world[7] = float(i / 211) / float(slots / 211 + 1) * 1.8f - 0.9f;
      memcpy(test.uniforms.data + i * SLOT, &object, sizeof(object));
   }
   test.descriptors.buffers[0] = {test.uniforms.buffer, 0, sizeof(Object)};
   test.descriptors.buffers[1] = {test.storage.buffer, 0, 4096};

   Begin(test.first);
   vkCmdUpdateBuffer(test.first, test.vertices, 0, sizeof(QUAD), QUAD);
   const VkMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT};
   vkCmdPipelineBarrier(test.first, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
   for (VkDescriptorImageInfo& image : test.descriptors.images)
   {
      const VkImage texture = CreateBoundImage(GetImageInfo(4, 4, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT));
      image = {VK_NULL_HANDLE, CreateView(texture, VK_FORMAT_R8G8B8A8_UNORM), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      Transition(test.first, texture, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
   }
   End(test.first);
   Submit(test.queue, test.first, VK_NULL_HANDLE, VK_NULL_HANDLE, test.fence);
   WaitAndReset(test.fence);

   for (uint32_t i = 0; i < MAX_THREADS; i++)
   {
      Worker& worker = test.workers[i];
      worker.commands = AllocateCommands(CreateCommandPool(family));
      worker.sets_pool = CreateFramePool(test.operations);
      worker.sets.resize(test.operations);
      const VkDescriptorPoolSize images = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, test.operations * IMAGES};
      worker.mixed_pool = CreateSetPool(test.operations, {&images, 1});
      worker.mixed_sets.resize(test.operations);
      worker.first_slot = i * DRAWING_PHASES * test.operations;
   }
   CreateKeptSets(test);
}

// ---- A frame ----

void BeginPass(const Test& test, VkCommandBuffer commands, VkAttachmentLoadOp load)
{
   constexpr VkImageLayout COLOR_LAYOUT = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, DEPTH_LAYOUT = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
   const bool clears = load == VK_ATTACHMENT_LOAD_OP_CLEAR;
   Transition(commands, test.color, clears ? VK_IMAGE_LAYOUT_UNDEFINED : COLOR_LAYOUT, COLOR_LAYOUT);
   Transition(commands, test.depth, clears ? VK_IMAGE_LAYOUT_UNDEFINED : DEPTH_LAYOUT, DEPTH_LAYOUT, VK_IMAGE_ASPECT_DEPTH_BIT);
   const VkRenderingAttachmentInfo color = {
      .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = test.color_view, .imageLayout = COLOR_LAYOUT, .loadOp = load, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
   const VkRenderingAttachmentInfo depth = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = test.depth_view,
      .imageLayout = DEPTH_LAYOUT,
      .loadOp = load,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .clearValue = {.depthStencil = {1.f, 0}}};
   const VkRenderingInfo rendering = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
      .renderArea = {{0, 0}, {SIZE, SIZE}},
      .layerCount = 1,
      .colorAttachmentCount = 1,
      .pColorAttachments = &color,
      .pDepthAttachment = &depth};
   vkCmdBeginRendering(commands, &rendering);
}

void SetRects(VkCommandBuffer commands)
{
   constexpr VkViewport VIEWPORT = {.width = float(SIZE), .height = float(SIZE), .maxDepth = 1.f};
   constexpr VkRect2D AREA = {{0, 0}, {SIZE, SIZE}};
   vkCmdSetViewport(commands, 0, 1, &VIEWPORT);
   vkCmdSetScissor(commands, 0, 1, &AREA);
}

enum class Kind
{
   Warm, // Nothing of it is kept
   Timed,
   Counted, // The counting itself takes time
};

template <typename Work>
void RunPhase(Worker& worker, Phase phase, Kind kind, Barrier& barrier, Work&& work)
{
   barrier.Wait();
   const Counts before = counts;
   const int64_t start = GetTicks();
   work();
   const int64_t end = GetTicks();
   if (kind == Kind::Timed)
      worker.ticks[phase].push_back(double(end - start));
   if (kind != Kind::Counted)
      return;
   Counts& counted = worker.counted[phase];
   counted.allocations += counts.allocations - before.allocations;
   counted.allocated += counts.allocated - before.allocated;
   counted.locks += counts.locks - before.locks;
   counted.waits += counts.waits - before.waits;
   counted.waited += counts.waited - before.waited;
}

void RecordFrame(const Test& test, Worker& worker, Kind kind, Barrier& barrier)
{
   const uint32_t operations = test.operations;
   const auto run = [&](Phase phase, auto&& work) { RunPhase(worker, phase, kind, barrier, work); };
   // The offset of a draw's constants
   const auto get_offset = [&](Phase phase, uint32_t i) { return uint32_t((worker.first_slot + (phase - Draw) * operations + i) * SLOT); };
   std::array<VkWriteDescriptorSet, DESCRIPTORS> writes = GetWrites(test);
   run(Reset, [&] { Check(vkResetDescriptorPool(device, worker.sets_pool, 0), "vkResetDescriptorPool"); });
   run(AllocateSets, [&] {
      for (VkDescriptorSet& set : worker.sets)
         set = AllocateSet(worker.sets_pool, test.set_layout);
   });
   run(Write, [&] {
      for (const VkDescriptorSet set : worker.sets)
         WriteSet(writes, set);
   });
   run(WriteOne, [&] {
      for (const VkDescriptorSet set : worker.sets)
      {
         writes[2].dstSet = set;
         vkUpdateDescriptorSets(device, 1, &writes[2], 0, nullptr);
      }
   });
   run(Template, [&] {
      for (const VkDescriptorSet set : worker.sets)
         vkUpdateDescriptorSetWithTemplate(device, set, test.update_template, &test.descriptors);
   });

   Check(vkResetDescriptorPool(device, worker.mixed_pool, 0), "vkResetDescriptorPool");
   worker.frame++;
   const auto get_mixed = [&](uint32_t i) { return (i + worker.frame) % LAYOUTS; };
   run(MixedAllocate, [&] {
      for (uint32_t i = 0; i < operations; i++)
         worker.mixed_sets[i] = AllocateSet(worker.mixed_pool, test.mixed_set_layouts[get_mixed(i)]);
   });
   run(MixedWrite, [&] {
      VkDescriptorImageInfo images[IMAGES];
      VkWriteDescriptorSet mixed_writes[IMAGES];
      for (uint32_t i = 0; i < IMAGES; i++)
      {
         images[i] = test.descriptors.images[i];
         images[i].sampler = test.sampler;
         mixed_writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstBinding = i,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .pImageInfo = &images[i]};
      }
      for (const VkDescriptorSet set : worker.mixed_sets)
      {
         for (VkWriteDescriptorSet& write : mixed_writes)
            write.dstSet = set;
         vkUpdateDescriptorSets(device, IMAGES, mixed_writes, 0, nullptr);
      }
   });

   const VkCommandBuffer commands = worker.commands;
   const auto bind_set = [&](uint32_t set, uint32_t offset) { vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, test.layout, 0, 1, &worker.sets[set], 1, &offset); };
   Begin(commands);
   BeginPass(test, commands, VK_ATTACHMENT_LOAD_OP_LOAD);
   vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, test.pipeline);
   constexpr VkDeviceSize START = 0;
   vkCmdBindVertexBuffers(commands, 0, 1, &test.vertices, &START);
   vkCmdBindIndexBuffer(commands, test.indices.buffer, 0, VK_INDEX_TYPE_UINT16);
   SetRects(commands);
   bind_set(0, get_offset(Draw, 0));
   run(Draw, [&] {
      for (uint32_t i = 0; i < operations; i++)
         vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
   });
   run(BoundDraw, [&] {
      for (uint32_t i = 0; i < operations; i++)
      {
         bind_set(i, get_offset(BoundDraw, i));
         vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
      }
   });
   run(StateDraw, [&] {
      for (uint32_t i = 0; i < operations; i++)
      {
         SetRects(commands);
         vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
      }
   });
   vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, test.push_pipeline);
   run(PushDraw, [&] {
      VkDescriptorBufferInfo uniform = test.descriptors.buffers[0];
      const VkWriteDescriptorSet pushes[] = {{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                                .dstBinding = 0,
                                                .descriptorCount = 1,
                                                .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                                .pBufferInfo = &uniform},
         {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstBinding = 1,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &test.descriptors.buffers[1]}};
      for (uint32_t i = 0; i < operations; i++)
      {
         uniform.offset = get_offset(PushDraw, i);
         vkCmdPushDescriptorSetKHR(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, test.push_layout, 0, uint32_t(std::size(pushes)), pushes);
         vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
      }
   });
   // Last, as no draw may follow with these sets and states
   run(MixedBind, [&] {
      for (uint32_t i = 0; i < operations; i++)
         vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, test.mixed_layouts[get_mixed(i)], 0, 1, &worker.mixed_sets[i], 0, nullptr);
   });
   run(States, [&] {
      for (uint32_t i = 0; i < operations; i++)
      {
         const VkBool32 enable = i & 1;
         switch (i % 5)
         {
         case 0: vkCmdSetCullMode(commands, enable ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE); break;
         case 1: vkCmdSetFrontFace(commands, enable ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE); break;
         case 2: vkCmdSetDepthTestEnable(commands, enable); break;
         case 3: vkCmdSetDepthWriteEnable(commands, enable); break;
         default: vkCmdSetDepthCompareOp(commands, enable ? VK_COMPARE_OP_LESS : VK_COMPARE_OP_ALWAYS);
         }
      }
   });
   // Not in the order they were made in, and the threads don't bind the same one at once
   run(BindPipeline, [&] {
      for (uint32_t i = 0; i < operations; i++)
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, test.pipelines[(worker.first_slot + i * 37) % PIPELINES]);
   });
   run(BindFewPipelines, [&] {
      constexpr uint32_t FEW = 8;
      for (uint32_t i = 0; i < operations; i++)
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, test.pipelines[i % FEW * 37 % PIPELINES]);
   });
   vkCmdEndRendering(commands);
   End(commands);
}

void BeginFrame(const Test& test, bool motion)
{
   if (has_luma)
      luma.end_frame(motion);
   Begin(test.first);
   vkCmdResetQueryPool(test.first, test.queries, 0, 2);
   vkCmdWriteTimestamp(test.first, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, test.queries, 0);
   BeginPass(test, test.first, VK_ATTACHMENT_LOAD_OP_CLEAR);
   vkCmdEndRendering(test.first);
   End(test.first);
}

// Returns the GPU's time in the timestamps' unit
uint64_t EndFrame(const Test& test, uint32_t threads)
{
   MotionScene scene;
   if (has_luma)
      luma.end_scene(&scene);
   Begin(test.last);
   vkCmdWriteTimestamp(test.last, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, test.queries, 1);
   End(test.last);
   std::vector<VkCommandBuffer> commands = {test.first};
   for (uint32_t i = 0; i < threads; i++)
      commands.push_back(test.workers[i].commands);
   commands.push_back(test.last);
   const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = uint32_t(commands.size()), .pCommandBuffers = commands.data()};
   Check(vkQueueSubmit(test.queue, 1, &submit, test.fence), "vkQueueSubmit");
   WaitAndReset(test.fence);
   uint64_t times[2] = {};
   Check(vkGetQueryPoolResults(device, test.queries, 0, 2, sizeof(times), times, sizeof(times[0]), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT), "vkGetQueryPoolResults");
   return times[1] - times[0];
}

// A core of its own for each, without its second thread where there are enough of them. The first one has most of Windows' interrupts: it's the last choice.
void Pin(uint32_t thread)
{
   const uint32_t processors = std::min(GetActiveProcessorCount(0), DWORD(64));
   const uint32_t processor = processors >= MAX_THREADS * 2 ? (thread + 1) * 2 % (MAX_THREADS * 2) : (thread + 1) % processors;
   if (SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR(1) << processor) == 0)
      Fail("SetThreadAffinityMask", GetLastError());
}

// Returns the GPU's time of each frame
std::vector<double> RunFrames(Test& test, uint32_t threads, bool motion, Kind kind, uint32_t frames)
{
   Barrier barrier(threads);
   std::vector<double> gpu;
   const auto work = [&](uint32_t thread) {
      Pin(thread);
      for (uint32_t frame = 0; frame < frames; frame++)
      {
         if (thread == 0)
            BeginFrame(test, motion);
         RecordFrame(test, test.workers[thread], kind, barrier);
         barrier.Wait();
         if (thread == 0)
            gpu.push_back(double(EndFrame(test, threads)));
         barrier.Wait(); // The next frame resets what this one used
      }
   };
   std::vector<std::jthread> others;
   for (uint32_t i = 1; i < threads; i++)
      others.emplace_back(work, i);
   work(0);
   return gpu;
}

// ---- The measurement ----

double GetMedian(std::vector<double> values)
{
   std::ranges::nth_element(values, values.begin() + values.size() / 2);
   return values[values.size() / 2];
}

void WaitForPipelines(Test& test, uint32_t threads)
{
   MotionStats stats;
   const uint64_t start = GetTickCount64();
   do
   {
      if (GetTickCount64() - start > 30'000)
         Fail("the pipelines for the motion vectors aren't made", stats.draws);
      RunFrames(test, threads, true, Kind::Warm, 2);
      luma.stats(&stats);
   } while (stats.draws == 0 || stats.rejected[Create] != 0);
}

void Measure(Test& test, uint32_t threads, bool motion, uint32_t frames)
{
   constexpr uint32_t WARM_FRAMES = 5, COUNTED_FRAMES = 5;
   for (Worker& worker : test.workers)
   {
      worker.ticks = {};
      worker.counted = {};
   }
   if (motion)
      WaitForPipelines(test, threads);
   RunFrames(test, threads, motion, Kind::Warm, WARM_FRAMES);
   const std::vector<double> gpu = RunFrames(test, threads, motion, Kind::Timed, frames);
   if (has_luma)
   {
      SetCounting(true);
      RunFrames(test, threads, motion, Kind::Counted, COUNTED_FRAMES);
      SetCounting(false);
   }
   int64_t frequency = 0;
   QueryPerformanceFrequency(reinterpret_cast<LARGE_INTEGER*>(&frequency));
   const double nanoseconds = 1e9 / double(frequency);
   for (uint32_t phase = 0; phase < PHASES; phase++)
   {
      std::vector<double> means(frames);
      Counts total;
      for (const Worker& worker : std::span(test.workers).first(threads))
      {
         for (uint32_t frame = 0; frame < frames; frame++)
            means[frame] += worker.ticks[phase][frame] / threads;
         const Counts& counted = worker.counted[phase];
         total.allocations += counted.allocations;
         total.allocated += counted.allocated;
         total.locks += counted.locks;
         total.waits += counted.waits;
         total.waited += counted.waited;
      }
      const double counted = double(test.operations) * threads * COUNTED_FRAMES;
      printf("result %d %u %s %.2f %.3f %.1f %.3f %.4f %.2f\n", motion, threads, PHASE_NAMES[phase], GetMedian(means) * nanoseconds / test.operations, double(total.allocations) / counted,
         double(total.allocated) / counted, double(total.locks) / counted, double(total.waits) / counted, double(total.waited) * nanoseconds / counted);
   }
   VkPhysicalDeviceProperties properties = {};
   vkGetPhysicalDeviceProperties(physical_device, &properties);
   printf("value gpu_us_%d_%u %.1f\n", motion, threads, GetMedian(gpu) * properties.limits.timestampPeriod / 1000.);
   if (motion)
   {
      MotionStats stats;
      luma.stats(&stats);
      // At least the draws of one phase whose constants all differ
      Report(stats.matched >= threads * test.operations, "draws have their last ones, " + std::to_string(threads) + " threads", std::to_string(stats.matched) + " of " + std::to_string(stats.draws));
   }
   fflush(stdout);
}

// Luma's shaders compile on its own threads when they aren't cached yet
void WaitUntilIdle()
{
   const auto get_time = [] {
      FILETIME created, exited, kernel, user;
      GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
      return (uint64_t(kernel.dwHighDateTime) << 32 | kernel.dwLowDateTime) + (uint64_t(user.dwHighDateTime) << 32 | user.dwLowDateTime);
   };
   constexpr uint64_t BUSY = 100'000; // 10 ms, in FILETIME's unit
   const uint64_t start = GetTickCount64();
   for (int idle = 0; idle < 3;)
   {
      if (GetTickCount64() - start > 120'000)
         Fail("Luma's threads don't come to rest", 0);
      const uint64_t before = get_time();
      Sleep(100);
      idle = get_time() - before < BUSY ? idle + 1 : 0;
   }
}

template <typename Function>
void LoadLuma(HMODULE module, const char* name, Function*& function)
{
   function = reinterpret_cast<Function*>(GetProcAddress(module, name));
   if (!function)
      Fail(name, GetLastError());
}
} // namespace

int main(int argc, char** argv)
{
   if (argc < 3)
      Fail("usage: nvidia|amd <the module's vulkan-1.dll>|none [validate]", argc);
   const bool validates = argc > 3 && strcmp(argv[3], "validate") == 0;
   has_luma = strcmp(argv[2], "none") != 0;
   if (has_luma)
   {
      SetEnvironmentVariableA("LUMA_TEST_MOTION", "1");
      const HMODULE module = LoadLibraryA(argv[2]);
      if (!module)
         Fail("the module's vulkan-1.dll", GetLastError());
      LoadLuma(module, "LumaMotionSet", luma.set);
      LoadLuma(module, "LumaMotionEndFrame", luma.end_frame);
      LoadLuma(module, "LumaMotionEndScene", luma.end_scene);
      LoadLuma(module, "LumaMotionStats", luma.stats);
      LoadLuma(module, "LumaUploadVideoMemory", luma.video_memory);
      FindImports(module);
   }
   CreateInstance("Luma cost test", VK_API_VERSION_1_3, validates ? &OnMessage : nullptr);
   FindGpu(argv[1]);
   const uint32_t family = FindGraphicsFamily();
   constexpr const char* EXTENSIONS[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME}; // The first one for VulkanApp.hpp
   const VkPhysicalDeviceVulkan13Features features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .dynamicRendering = VK_TRUE};
   constexpr VkPhysicalDeviceFeatures CORE_FEATURES = {.samplerAnisotropy = VK_TRUE}; // The upgraded samplers need it
   const VkDeviceQueueCreateInfo queue = GetQueueInfo(family);
   CreateDevice({.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &features,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queue,
      .enabledExtensionCount = uint32_t(std::size(EXTENSIONS)),
      .ppEnabledExtensionNames = EXTENSIONS,
      .pEnabledFeatures = &CORE_FEATURES});
   VK_COST_FUNCTIONS(LOAD_DEVICE)

   // Some tools warn about its size on the stack
   const auto test = std::make_unique<Test>();
   if (validates)
      test->operations = 32;
   CreateTest(*test, family);
   MotionOptions options = {.scene = test->depth};
   if (has_luma)
      luma.set(&options);
   WaitUntilIdle();
   SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
   const uint32_t frames = validates ? 2 : 25;
   for (const bool motion : {false, true})
   {
      for (const uint32_t threads : {1u, 4u, MAX_THREADS})
      {
         if (!motion || has_luma)
            Measure(*test, threads, motion, frames);
      }
   }
   PROCESS_MEMORY_COUNTERS_EX memory = {.cb = sizeof(memory)};
   K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory));
   printf("value private_mb %.1f\n", double(memory.PrivateUsage) / (1 << 20));
   if (has_luma)
      printf("value video_mb %lld\n", luma.video_memory());
   DestroyDevice();
   EndApp();
}
