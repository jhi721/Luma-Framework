#include "Trace/Vulkan/VulkanStats.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <array>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>

#include <Windows.h>

#include "Resources/ResourceBindings.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Shaders/ShaderVariants.hpp"
#include "Trace/Stats.hpp"

namespace Luma {
namespace Trace {
namespace Stats {
namespace Vulkan {
namespace {
FrameCounters<Counter> counters({"draws", "dispatches", "trace_rays", "submits", "command_buffers",
   "secondary_command_buffers", "render_passes", "dynamic_renderings", "pipeline_binds", "shader_object_binds", "set_binds", "descriptor_buffer_offsets",
   "pushed_descriptors", "push_constants", "set_writes", "recording_threads"});

// Never held with another lock
std::mutex mutex;
std::string device_info;
std::set<std::string> extensions;
std::map<std::string, uint32_t> pipeline_counts;
std::map<std::string, uint32_t> layout_counts; // "2 sets, 128 push constant bytes"
std::map<std::string, uint32_t> descriptor_counts; // Declared in the set layouts
uint32_t layouts_without_luma_set = 0;
uint64_t written_capture = 0; // Presenting thread: the last frame capture written with the report

std::string GetName(VkDescriptorType type)
{
   constexpr std::array<std::string_view, 11> NAMES = {"sampler", "combined image sampler", "sampled image", "storage image", "uniform texel buffer",
      "storage texel buffer", "uniform buffer", "storage buffer", "dynamic uniform buffer", "dynamic storage buffer", "input attachment"};
   return size_t(type) < NAMES.size() ? std::string(NAMES[type]) : std::format("VkDescriptorType {}", uint32_t(type));
}

// Under `mutex`
std::string BuildReport()
{
   std::string names;
   for (const std::string& extension : extensions)
      names += std::format("{}{}", names.empty() ? "" : ", ", Quote(extension));
   std::string text = std::format("{{\n  \"frames\": {},\n  \"device\": {},\n  \"extensions\": [{}],\n", counters.GetFrames(), Quote(device_info), names);
   text += counters.Describe();
   text += std::format("  \"pipelines\": {},\n", ToObject(pipeline_counts));
   text += SHADERS_MARKER;
   text += std::format("  \"pipeline_layouts\": {},\n  \"pipeline_layouts_without_room_for_luma\": {},\n  \"declared_descriptors\": {}\n}}\n", ToObject(layout_counts),
      layouts_without_luma_set, ToObject(descriptor_counts));
   return text;
}
} // namespace

void Add(Counter counter, uint64_t value)
{
   counters.Add(counter, value);
}

void RecordDevice(VkPhysicalDevice physical_device, const VkDeviceCreateInfo& info)
{
   VkPhysicalDeviceProperties properties = {};
   if (const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(physical_device))
      instance->get_physical_device_properties(physical_device, &properties);
   std::scoped_lock lock(mutex);
   device_info = std::format("{}, Vulkan {}.{}.{}, driver {:#x}, {} bound sets at most", properties.deviceName, VK_VERSION_MAJOR(properties.apiVersion),
      VK_VERSION_MINOR(properties.apiVersion), VK_VERSION_PATCH(properties.apiVersion), properties.driverVersion, properties.limits.maxBoundDescriptorSets);
   for (uint32_t i = 0; i < info.enabledExtensionCount; i++)
      extensions.insert(info.ppEnabledExtensionNames[i]);
}

void RecordSetLayout(const VkDescriptorSetLayoutCreateInfo& info)
{
   std::scoped_lock lock(mutex);
   for (uint32_t i = 0; i < info.bindingCount; i++)
      descriptor_counts[GetName(info.pBindings[i].descriptorType)] += info.pBindings[i].descriptorCount;
}

void RecordPipelineLayout(const VkPipelineLayoutCreateInfo& info)
{
   uint32_t push_constants = 0;
   for (uint32_t i = 0; i < info.pushConstantRangeCount; i++)
      push_constants = std::max(push_constants, info.pPushConstantRanges[i].offset + info.pPushConstantRanges[i].size);
   std::scoped_lock lock(mutex);
   layout_counts[std::format("{} sets, {} push constant bytes", info.setLayoutCount, push_constants)]++;
   layouts_without_luma_set += info.setLayoutCount > Resources::Bindings::VULKAN_SET;
}

void RecordPipeline(const Tracking::Vulkan::Pipeline& pipeline, const VkGraphicsPipelineCreateInfo* info)
{
   bool replaced = false;
   for (const std::shared_ptr<Shaders::Store>& store : Shaders::GetStores())
      replaced |= std::ranges::any_of(pipeline.shaders, [&](const Shaders::Database::Shader* shader) { return shader && Shaders::Variants::HasVariant(*store, shader->hash); });
   std::scoped_lock lock(mutex);
   pipeline_counts[info ? "graphics" : "compute"]++;
   if (info && info->renderPass == VK_NULL_HANDLE)
      pipeline_counts["without a render pass"]++;
   if (pipeline.uses_heaps)
      pipeline_counts["with descriptor heaps"]++;
   if (pipeline.stages.Has(ShaderStage::Mesh))
      pipeline_counts["mesh shaders"]++;
   if (replaced)
      pipeline_counts["with a replaced shader"]++;
}

void RecordBegin()
{
   std::scoped_lock lock(mutex);
   counters.AddRecordingThread(GetCurrentThreadId());
}

void CountFrame()
{
   const bool write = HasNewCapture(written_capture);
   {
      std::scoped_lock lock(mutex);
      counters.CountFrame();
   }
   if (write)
      Write();
}

std::filesystem::path Write()
{
   std::string report;
   {
      std::scoped_lock lock(mutex);
      report = BuildReport();
   }
   return WriteReport(L"VulkanStats.json", std::move(report), &DescribeShaders);
}

bool HasData()
{
   std::scoped_lock lock(mutex);
   return !device_info.empty();
}
} // namespace Vulkan
} // namespace Stats
} // namespace Trace
} // namespace Luma
#endif
