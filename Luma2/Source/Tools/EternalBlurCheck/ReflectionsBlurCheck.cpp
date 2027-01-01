// Runs the blur of DOOM Eternal's ray traced reflections on the GPU, with the constants and passes of ReflectionsBlur.hpp. Built and started by Check.py.
//    ReflectionsBlurCheck <gpu> <folder with the shaders> <case>...
// A case is a file of Check.py, its result goes next to it. Exit code: the failures.
#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <string>

#include "../VulkanCaptureTest/VulkanApp.hpp"

#include "ReflectionsBlur.hpp"

DECLARE(vkCmdWriteTimestamp)

namespace {
using DoomEternal::BlurImage;
using DoomEternal::BlurPass;
using DoomEternal::BlurShader;
using DoomEternal::ReflectionsBlurConstants;
using DoomEternal::TracedCompositeView;

struct CaseHeader
{
   uint32_t width, height;
   uint32_t screen_height; // Which the passes are for: the images may be a part of the screen
   uint32_t repeats; // For the time, else 1
   uint32_t undims; // With the occlusion off the reflections, in a third output
   float min_smoothness;
   TracedCompositeView view;
};

constexpr uint32_t MAX_PASSES = 20, CONSTANTS_STRIDE = 256;
constexpr std::array<VkFormat, 6> SOURCE_FORMATS = {VK_FORMAT_R32_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM};
constexpr std::array<uint32_t, 6> SOURCE_SIZES = {4, 4, 4, 2, 8, 4};

struct Texture
{
   VkImage image = VK_NULL_HANDLE;
   VkImageView view = VK_NULL_HANDLE;
};

VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
std::array<VkPipeline, 5> pipelines = {};
VkQueue queue = VK_NULL_HANDLE;
VkCommandPool command_pool = VK_NULL_HANDLE;
double timestamp_period = 0.0;

void CheckHeader()
{
   constexpr float NOT_A_NUMBER = std::numeric_limits<float>::quiet_NaN();
   const TracedCompositeView view = {.projection_matrix_z = {0.f, 0.f, -1.00001f, -0.06f}, .weapon_depth_end = 0.1f, .weapon_depth_bias = 0.9f, .frustum_top_left = {1.f, 2.f, 3.f}, .frustum_x = {4.f, 5.f, 6.f}, .frustum_y = {7.f, 8.f, 9.f}};
   const auto passes = DoomEternal::MakeBlurPasses(view, 0.4f, {1920, 1080}, true);
   const auto is_view = [](const BlurPass& pass) {
      const ReflectionsBlurConstants& constants = pass.constants;
      return constants.depth_projection.x == -1.00001f && constants.depth_projection.y == -0.06f && constants.weapon_depth.x == 0.1f && constants.weapon_depth.y == 0.9f && constants.frustum_x.y == 5.f && constants.frustum_y.z == 9.f && constants.frustum_top_left.x == 1.f && constants.min_smoothness == 0.4f;
   };
   Report(!passes.empty() && std::ranges::all_of(passes, is_view), "the constants are the view's");
   bool refuses = DoomEternal::MakeBlurPasses({}, 0.4f, {64, 64}, false).empty() && DoomEternal::MakeBlurPasses(view, 1.f, {64, 64}, false).empty() && DoomEternal::MakeBlurPasses(view, NOT_A_NUMBER, {64, 64}, false).empty() && DoomEternal::MakeBlurPasses(view, -1.f, {64, 64}, false).empty() && DoomEternal::MakeBlurPasses(view, 0.4f, {64, 0}, false).empty();
   TracedCompositeView broken = view;
   broken.frustum_x.y = NOT_A_NUMBER;
   refuses &= DoomEternal::MakeBlurPasses(broken, 0.4f, {64, 64}, false).empty();
   Report(refuses, "no passes from an empty or broken view, or a limit that isn't from 0 to 1");

   // At any size: nothing is read before it's written or written while it's read, the steps can do the widest blur, and that is the same part of the screen
   bool is_ordered = true, is_wide = true, is_even = true, fits = true;
   for (uint32_t height = 200; height <= 4400; height++)
   {
      const Luma::Math::uint2 size = {height * 16 / 9, height}, small = DoomEternal::GetSmallSize(size);
      const auto all = DoomEternal::MakeBlurPasses(view, 0.4f, size, height % 2 == 0);
      std::array<bool, size_t(BlurImage::Count)> written = {true, true, true, true, true, true};
      float small_variance = 0.f, large_variance = 0.f;
      for (const BlurPass& pass : all)
      {
         for (const BlurImage input : pass.inputs)
            is_ordered &= written[size_t(input)] && std::ranges::find(pass.outputs, input) == pass.outputs.end();
         for (const BlurImage output : pass.outputs)
            is_ordered &= size_t(output) >= DoomEternal::BLUR_SOURCES.size() && DoomEternal::IsSmall(output) == DoomEternal::IsSmall(pass.outputs[0]), written[size_t(output)] = true;
         if (pass.shader != BlurShader::Prepare && pass.shader != BlurShader::Shrink)
            (DoomEternal::IsSmall(pass.outputs[0]) ? small_variance : large_variance) += float(pass.constants.step * pass.constants.step) * 0.5f;
      }
      const ReflectionsBlurConstants &wide = all[all.size() - 2].constants, &last = all.back().constants;
      is_ordered &= written[size_t(BlurImage::Reflections)] && written[size_t(BlurImage::Mask)] && written[size_t(BlurImage::UndimmedOcclusion)] == (height % 2 == 0);
      is_wide &= small_variance + wide.block_variance >= wide.max_variance && large_variance == last.max_variance;
      const float block = float(last.block_size), deviation = std::sqrt(wide.max_variance) * block / float(height);
      is_even &= std::abs(deviation - 0.19f) < 1e-4f && std::abs(std::sqrt(all[0].constants.max_variance) / float(height) - 0.19f) < 1e-4f;
      fits &= float(small.x) >= wide.size.x && float(small.x) < wide.size.x + 1.f && float(small.y) >= wide.size.y && float(small.y) < wide.size.y + 1.f && all.size() <= MAX_PASSES;
   }
   Report(is_ordered, "every pass reads what the ones before it wrote");
   Report(is_wide, "the steps can do the widest blur");
   Report(is_even, "which is the same part of the screen at every height");
   Report(fits, "the small images have all pixels of the large ones");
   Report(DoomEternal::GetBlockSize(720) == 2 && DoomEternal::GetBlockSize(1080) == 2 && DoomEternal::GetBlockSize(1440) == 3 && DoomEternal::GetBlockSize(2160) == 4 && DoomEternal::GetBlockSize(0) == 2, "the blocks at the usual heights");
}

Texture CreateTexture(uint32_t width, uint32_t height, VkFormat format)
{
   const VkImage image = CreateBoundImage(GetImageInfo(width, height, format, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT));
   return {.image = image, .view = CreateView(image, format)};
}

void Barrier(VkCommandBuffer commands)
{
   const VkMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT};
   vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
}

void RunCase(const std::string& path)
{
   std::ifstream file(path, std::ios::binary);
   CaseHeader header = {};
   file.read(reinterpret_cast<char*>(&header), sizeof(header));
   const uint32_t width = header.width, height = header.height, pixels = width * height;
   const std::vector<BlurPass> passes = DoomEternal::MakeBlurPasses(header.view, header.min_smoothness, {width, height}, header.undims != 0, header.screen_height);
   if (!file || pixels == 0 || passes.empty() || passes.size() > MAX_PASSES)
      Fail(path.c_str(), pixels);

   const Buffer upload = CreateBuffer(VkDeviceSize(pixels) * 26 + 64, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
   const Buffer download = CreateBuffer(VkDeviceSize(pixels) * 20, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
   const Buffer uniforms = CreateBuffer(CONSTANTS_STRIDE * MAX_PASSES, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
   std::array<Texture, size_t(BlurImage::Count)> images;
   std::array<VkDeviceSize, 6> offsets = {};
   for (size_t i = 0, offset = 0; i < offsets.size(); i++)
   {
      images[i] = CreateTexture(width, height, SOURCE_FORMATS[i]);
      offsets[i] = offset;
      file.read(reinterpret_cast<char*>(upload.data + offset), std::streamsize(pixels) * SOURCE_SIZES[i]);
      offset = (offset + size_t(pixels) * SOURCE_SIZES[i] + 7) & ~size_t(7); // Whole pixels of the next one
   }
   if (!file)
      Fail("the case is too short", pixels);
   const uint32_t block = DoomEternal::GetBlockSize(header.screen_height);
   for (size_t i = offsets.size(); i < images.size(); i++)
   {
      const uint32_t side = DoomEternal::IsSmall(BlurImage(i)) ? block : 1;
      images[i] = CreateTexture((width + side - 1) / side, (height + side - 1) / side, DoomEternal::GetFormat(BlurImage(i)));
   }

   const std::array<VkDescriptorPoolSize, 4> sizes = {{{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, MAX_PASSES * 9}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, MAX_PASSES * 4}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, MAX_PASSES}, {VK_DESCRIPTOR_TYPE_SAMPLER, MAX_PASSES}}};
   const VkDescriptorPool pool = CreateSetPool(MAX_PASSES, sizes);
   std::vector<VkDescriptorSet> sets;
   for (size_t pass = 0; pass < passes.size(); pass++)
   {
      const VkDescriptorSet set = sets.emplace_back(AllocateSet(pool, set_layout));
      const auto& [shader, inputs, outputs, constants] = passes[pass];
      std::memcpy(uniforms.data + pass * CONSTANTS_STRIDE, &constants, sizeof(constants));
      std::array<VkDescriptorImageInfo, 12> infos = {};
      std::vector<VkWriteDescriptorSet> writes;
      const auto write = [&](uint32_t binding, BlurImage image, VkDescriptorType type) {
         VkDescriptorImageInfo& info = infos[writes.size()];
         info = {.imageView = images[size_t(image)].view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
         writes.push_back({.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = binding, .descriptorCount = 1, .descriptorType = type, .pImageInfo = &info});
      };
      for (uint32_t i = 0; i < inputs.size(); i++)
         write(i, inputs[i], VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
      for (uint32_t i = 0; i < outputs.size(); i++)
         write(96 + i, outputs[i], VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
      const VkDescriptorBufferInfo buffer = {.buffer = uniforms.buffer, .offset = pass * CONSTANTS_STRIDE, .range = sizeof(ReflectionsBlurConstants)};
      writes.push_back({.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 48, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &buffer});
      vkUpdateDescriptorSets(device, uint32_t(writes.size()), writes.data(), 0, nullptr);
   }

   const VkQueryPoolCreateInfo query_info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = MAX_PASSES + 1};
   VkQueryPool queries = VK_NULL_HANDLE;
   Check(vkCreateQueryPool(device, &query_info, nullptr, &queries), "vkCreateQueryPool");
   cleanup.push_back([queries] { vkDestroyQueryPool(device, queries, nullptr); });
   const VkFence fence = CreateFence();
   std::vector<std::vector<double>> times(passes.size() + 1); // Of each pass, then of all
   for (uint32_t repeat = 0; repeat < header.repeats; repeat++)
   {
      const VkCommandBuffer commands = AllocateCommands(command_pool);
      Begin(commands);
      vkCmdResetQueryPool(commands, queries, 0, MAX_PASSES + 1);
      if (repeat == 0)
      {
         for (size_t i = 0; i < offsets.size(); i++)
         {
            Transition(commands, images[i].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
            const VkBufferImageCopy copy = {.bufferOffset = offsets[i], .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {width, height, 1}};
            vkCmdCopyBufferToImage(commands, upload.buffer, images[i].image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
            Transition(commands, images[i].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
         }
         for (size_t i = offsets.size(); i < images.size(); i++)
            Transition(commands, images[i].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
      }
      vkCmdWriteTimestamp(commands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 0);
      for (uint32_t pass = 0; pass < passes.size(); pass++)
      {
         const uint32_t side = DoomEternal::IsSmall(passes[pass].outputs[0]) ? block : 1;
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipelines[size_t(passes[pass].shader)]);
         vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout, 0, 1, &sets[pass], 0, nullptr);
         vkCmdDispatch(commands, ((width + side - 1) / side + 7) / 8, ((height + side - 1) / side + 7) / 8, 1);
         Barrier(commands);
         vkCmdWriteTimestamp(commands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, pass + 1);
      }
      if (repeat + 1 == header.repeats)
      {
         for (const BlurImage image : {BlurImage::Reflections, BlurImage::Mask, BlurImage::UndimmedOcclusion})
            Transition(commands, images[size_t(image)].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
         CopyToBuffer(commands, images[size_t(BlurImage::Reflections)].image, width, height, download);
         CopyToBuffer(commands, images[size_t(BlurImage::Mask)].image, width, height, download, VkDeviceSize(pixels) * 8);
         CopyToBuffer(commands, images[size_t(BlurImage::UndimmedOcclusion)].image, width, height, download, (VkDeviceSize(pixels) * 10 + 7) & ~VkDeviceSize(7));
      }
      End(commands);
      Submit(queue, commands, VK_NULL_HANDLE, VK_NULL_HANDLE, fence);
      WaitAndReset(fence);
      std::array<uint64_t, MAX_PASSES + 1> ticks = {};
      Check(vkGetQueryPoolResults(device, queries, 0, uint32_t(passes.size()) + 1, sizeof(ticks), ticks.data(), sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT), "vkGetQueryPoolResults");
      for (size_t pass = 0; pass < passes.size(); pass++)
         times[pass].push_back(double(ticks[pass + 1] - ticks[pass]) * timestamp_period * 1e-6);
      times[passes.size()].push_back(double(ticks[passes.size()] - ticks[0]) * timestamp_period * 1e-6);
   }
   if (header.repeats > 1)
   {
      std::string line = "time " + path + " ";
      for (std::vector<double>& pass : times)
      {
         std::ranges::sort(pass);
         char number[32];
         snprintf(number, sizeof(number), "%.4f ", pass[pass.size() / 2]);
         line += number;
      }
      printf("%s\n", line.c_str());
   }
   std::ofstream output(path + ".out", std::ios::binary);
   output.write(reinterpret_cast<const char*>(download.data), std::streamsize(pixels) * 10);
   if (header.undims)
      output.write(reinterpret_cast<const char*>(download.data + ((size_t(pixels) * 10 + 7) & ~size_t(7))), std::streamsize(pixels) * 8);
   if (!output.flush())
      Fail("a write to the disk", 0);
}
} // namespace

int main(int count, char** arguments)
{
   if (count < 4)
      Fail("arguments", count);
   CheckHeader();
   CreateInstance("ReflectionsBlurCheck", VK_API_VERSION_1_1, OnMessage);
   FindGpu(arguments[1]);
   VkPhysicalDeviceProperties properties = {};
   vkGetPhysicalDeviceProperties(physical_device, &properties);
   timestamp_period = properties.limits.timestampPeriod;
   printf("gpu %s\n", properties.deviceName);
   const uint32_t family = FindGraphicsFamily();
   const VkDeviceQueueCreateInfo queue_info = GetQueueInfo(family);
   const VkPhysicalDeviceFeatures features = {.shaderStorageImageExtendedFormats = VK_TRUE, .shaderStorageImageReadWithoutFormat = VK_TRUE, .shaderStorageImageWriteWithoutFormat = VK_TRUE};
   constexpr const char* SWAPCHAIN = VK_KHR_SWAPCHAIN_EXTENSION_NAME; // Whose functions VulkanApp.hpp loads too
   const VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info, .enabledExtensionCount = 1, .ppEnabledExtensionNames = &SWAPCHAIN, .pEnabledFeatures = &features};
   CreateDevice(device_info);
   LOAD_DEVICE(vkCmdWriteTimestamp)
   queue = GetQueue(family);
   command_pool = CreateCommandPool(family);
   std::vector<VkDescriptorSetLayoutBinding> bindings;
   for (uint32_t i = 0; i < 9; i++)
      bindings.push_back({i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
   bindings.push_back({48, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
   for (uint32_t i = 0; i < 3; i++)
      bindings.push_back({96 + i, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
   // Core's linear one of a dispatch, s1
   const VkSamplerCreateInfo sampler_info = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
   VkSampler sampler = VK_NULL_HANDLE;
   Check(vkCreateSampler(device, &sampler_info, nullptr, &sampler), "vkCreateSampler");
   cleanup.push_back([sampler] { vkDestroySampler(device, sampler, nullptr); });
   bindings.push_back({65, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, &sampler});
   set_layout = CreateSetLayout(bindings);
   pipeline_layout = CreatePipelineLayout({&set_layout, 1});
   constexpr std::array<const char*, 5> ENTRIES = {"prepare_cs", "shrink_cs", "blur_cs", "resolve_cs", "resolve_undimmed_cs"};
   for (size_t i = 0; i < ENTRIES.size(); i++)
      pipelines[i] = CreateComputePipeline(pipeline_layout, LoadShader((std::string(arguments[2]) + "/" + ENTRIES[i]).c_str()), ENTRIES[i]);
   for (int i = 3; i < count; i++)
   {
      const size_t kept = cleanup.size();
      RunCase(arguments[i]);
      Check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle");
      while (cleanup.size() > kept)
      {
         cleanup.back()();
         cleanup.pop_back();
      }
   }
   DestroyDevice();
   EndApp();
}
