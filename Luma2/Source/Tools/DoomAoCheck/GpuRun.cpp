// Runs compute shaders as a job file says, for Check.py: GpuRun <job> nvidia|amd [validate]. Prints the median time between two "mark"s in
// microseconds. All images stay in the general layout, with a full barrier after each pass.
#include "../VulkanCaptureTest/VulkanApp.hpp"

#include <array>
#include <sstream>

#pragma comment(lib, "user32")

DECLARE(vkCmdWriteTimestamp)

namespace {
struct Image
{
   VkImage image = VK_NULL_HANDLE;
   VkImageView whole = VK_NULL_HANDLE;
   std::vector<VkImageView> mips;
   uint32_t width = 0, height = 0;
   VkFormat format = VK_FORMAT_UNDEFINED;
   Buffer upload;
};

// With the pipeline of its first pass: all of its passes bind the same kinds
struct Shader
{
   VkShaderModule module = VK_NULL_HANDLE;
   std::string entry;
   std::string kinds;
   VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
   VkPipelineLayout layout = VK_NULL_HANDLE;
   VkPipeline pipeline = VK_NULL_HANDLE;
};

struct Pass
{
   const Shader* shader = nullptr; // Null: a mark
   VkDescriptorSet set = VK_NULL_HANDLE;
   uint32_t x = 1, y = 1;
};

std::vector<char> ReadFile(const std::string& path)
{
   std::ifstream file(path, std::ios::binary);
   if (!file)
      Fail(path.c_str(), 0);
   return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

uint32_t GetTexelSize(VkFormat format)
{
   switch (format)
   {
   case VK_FORMAT_R8_UNORM: return 1;
   case VK_FORMAT_R16_UINT:
   case VK_FORMAT_R16_SFLOAT:
   case VK_FORMAT_R8G8_UNORM: return 2;
   case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
   default: return 4;
   }
}

VkDeviceSize GetByteSize(const Image& image)
{
   return VkDeviceSize(image.width) * image.height * GetTexelSize(image.format);
}

// "<width> <height> <mips> <format> <file, or - without one>"
Image ReadImage(std::istringstream& words)
{
   Image image;
   uint32_t mips = 0, format = 0;
   std::string path;
   words >> image.width >> image.height >> mips >> format >> path;
   image.format = VkFormat(format);
   VkImageCreateInfo info = GetImageInfo(image.width, image.height, image.format, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
   info.mipLevels = mips;
   image.image = CreateBoundImage(info);
   image.whole = CreateView(image.image, image.format);
   for (uint32_t mip = 0; mip < mips; mip++)
   {
      const VkImageViewCreateInfo view = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image.image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = image.format, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 1, 0, 1}};
      image.mips.push_back(CREATE(ImageView, view));
   }
   if (path != "-")
   {
      const std::vector<char> texels = ReadFile(path);
      if (texels.size() != GetByteSize(image))
         Fail("an image's file has another size", static_cast<long long>(texels.size()));
      image.upload = CreateBuffer(texels.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
      memcpy(image.upload.data, texels.data(), texels.size());
   }
   return image;
}

VkSampler MakeSampler(VkFilter filter)
{
   const VkSamplerCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
      .magFilter = filter,
      .minFilter = filter,
      .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .maxLod = VK_LOD_CLAMP_NONE};
   return CREATE(Sampler, info);
}

struct Job
{
   std::vector<Image> images;
   std::vector<Buffer> buffers;
   std::vector<Shader> shaders;
   std::vector<Pass> passes;
   std::vector<std::pair<uint32_t, std::string>> reads;
   uint32_t repeats = 1, marks = 0;
};

// "<shader> <groups x> <groups y>", then groups of "<binding> <kind> <index> <mip>"
Pass ReadPass(std::istringstream& words, Job* job, VkDescriptorPool pool, const std::array<VkSampler, 2>& samplers)
{
   Pass pass;
   uint32_t shader_index = 0, binding = 0, index = 0, mip = 0;
   char kind = 0;
   words >> shader_index >> pass.x >> pass.y;
   std::string kinds;
   std::vector<VkDescriptorSetLayoutBinding> bindings;
   std::vector<VkDescriptorBufferInfo> buffer_infos;
   std::vector<VkDescriptorImageInfo> image_infos;
   std::vector<VkWriteDescriptorSet> writes;
   buffer_infos.reserve(32);
   image_infos.reserve(32);
   while (words >> binding >> kind >> index >> mip)
   {
      VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = binding, .descriptorCount = 1};
      if (kind == 'U')
      {
         write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
         buffer_infos.push_back({job->buffers.at(index).buffer, 0, VK_WHOLE_SIZE});
         write.pBufferInfo = &buffer_infos.back();
      }
      else
      {
         VkDescriptorImageInfo info = {.imageLayout = VK_IMAGE_LAYOUT_GENERAL};
         switch (kind)
         {
         case 'T': write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; break;
         case 'C': // With the linear sampler
         case 'P':
            write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            info.sampler = samplers[kind == 'C'];
            break;
         case 'I': write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; break;
         case 'S':
            write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            info = {.sampler = samplers.at(index)};
            break;
         default: Fail("a binding's kind", kind);
         }
         if (kind != 'S')
            info.imageView = kind == 'I' ? job->images.at(index).mips.at(mip) : job->images.at(index).whole;
         image_infos.push_back(info);
         write.pImageInfo = &image_infos.back();
      }
      bindings.push_back({binding, write.descriptorType, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
      writes.push_back(write);
      kinds += std::to_string(binding) + kind;
   }

   Shader& shader = job->shaders.at(shader_index);
   if (!shader.pipeline)
   {
      shader.kinds = kinds;
      shader.set_layout = CreateSetLayout(bindings);
      shader.layout = CreatePipelineLayout({&shader.set_layout, 1});
      shader.pipeline = CreateComputePipeline(shader.layout, shader.module, shader.entry.c_str());
   }
   if (kinds != shader.kinds)
      Fail("a shader's passes bind different kinds", shader_index);
   pass.shader = &shader;
   pass.set = AllocateSet(pool, shader.set_layout);
   for (VkWriteDescriptorSet& write : writes)
      write.dstSet = pass.set;
   vkUpdateDescriptorSets(device, uint32_t(writes.size()), writes.data(), 0, nullptr);
   return pass;
}
} // namespace

int main(int count, char** arguments)
{
   if (count < 3)
      return 1;
   CreateInstance("LumaDoomAoCheck", VK_API_VERSION_1_3, count > 3 ? OnMessage : nullptr);
   FindGpu(arguments[2]);
   VkPhysicalDeviceProperties properties = {};
   vkGetPhysicalDeviceProperties(physical_device, &properties);
   const uint32_t family = FindGraphicsFamily();
   const VkDeviceQueueCreateInfo queue_info = GetQueueInfo(family);
   constexpr const char* EXTENSIONS[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME}; // The helpers load its functions
   const VkPhysicalDeviceFeatures features = {.shaderStorageImageExtendedFormats = VK_TRUE, .shaderStorageImageReadWithoutFormat = VK_TRUE, .shaderStorageImageWriteWithoutFormat = VK_TRUE};
   CreateDevice({.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info, .enabledExtensionCount = 1, .ppEnabledExtensionNames = EXTENSIONS, .pEnabledFeatures = &features});
   LOAD_DEVICE(vkCmdWriteTimestamp)

   const std::array samplers = {MakeSampler(VK_FILTER_NEAREST), MakeSampler(VK_FILTER_LINEAR)};
   constexpr VkDescriptorPoolSize SIZES[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 65536}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 65536}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 65536}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 65536}, {VK_DESCRIPTOR_TYPE_SAMPLER, 65536}};
   const VkDescriptorPool pool = CreateSetPool(16384, SIZES);
   Job job;
   job.shaders.reserve(32); // The passes point to them
   std::ifstream file(arguments[1]);
   for (std::string line; std::getline(file, line);)
   {
      std::istringstream words(line);
      std::string command, path;
      words >> command;
      if (command == "repeat")
         words >> job.repeats;
      else if (command == "image")
         job.images.push_back(ReadImage(words));
      else if (command == "buffer")
      {
         words >> path;
         const std::vector<char> bytes = ReadFile(path);
         job.buffers.push_back(CreateBuffer(bytes.size(), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT));
         memcpy(job.buffers.back().data, bytes.data(), bytes.size());
      }
      else if (command == "shader")
      {
         if (job.shaders.size() == job.shaders.capacity())
            Fail("too many shaders", static_cast<long long>(job.shaders.size()));
         Shader shader;
         words >> path >> shader.entry;
         shader.module = LoadShader(path.c_str());
         job.shaders.push_back(std::move(shader));
      }
      else if (command == "mark")
      {
         job.passes.push_back({});
         job.marks++;
      }
      else if (command == "read")
      {
         uint32_t image = 0;
         words >> image >> path;
         job.reads.emplace_back(image, path);
      }
      else if (command == "pass")
         job.passes.push_back(ReadPass(words, &job, pool, samplers));
   }

   const VkQueryPoolCreateInfo query_info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = std::max(job.marks * job.repeats, 1u)};
   const VkQueryPool queries = CREATE(QueryPool, query_info);
   const VkCommandPool command_pool = CreateCommandPool(family);
   const VkQueue queue = GetQueue(family);
   VkCommandBuffer commands = AllocateCommands(command_pool);
   Begin(commands);
   vkCmdResetQueryPool(commands, queries, 0, query_info.queryCount);
   const auto barrier = [&] {
      const VkMemoryBarrier memory = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
      vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &memory, 0, nullptr, 0, nullptr);
   };
   for (const Image& image : job.images)
   {
      Transition(commands, image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
      const VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {image.width, image.height, 1}};
      if (image.upload.buffer)
         vkCmdCopyBufferToImage(commands, image.upload.buffer, image.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
      else
      {
         // What no pass writes shows
         const VkClearColorValue clear = {.float32 = {0.25f, 0.25f, 0.25f, 0.25f}};
         const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1};
         vkCmdClearColorImage(commands, image.image, VK_IMAGE_LAYOUT_GENERAL, &clear, 1, &range);
      }
   }
   barrier();
   uint32_t query = 0, submitted = 0;
   for (uint32_t i = 0; i < job.repeats; i++)
   {
      for (const Pass& pass : job.passes)
      {
         // A few passes per submit, and a repeat in its own: AMD's driver drops one that takes seconds, without an error
         constexpr uint32_t MAX_PASSES = 64;
         if (submitted == MAX_PASSES || (i != 0 && &pass == job.passes.data()))
         {
            End(commands);
            Submit(queue, commands, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
            commands = AllocateCommands(command_pool);
            Begin(commands);
            barrier();
            submitted = 0;
         }
         submitted++;
         if (pass.shader)
         {
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pass.shader->pipeline);
            vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pass.shader->layout, 0, 1, &pass.set, 0, nullptr);
            vkCmdDispatch(commands, pass.x, pass.y, 1);
            barrier();
         }
         else
            vkCmdWriteTimestamp(commands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, query++);
      }
   }
   std::vector<Buffer> results;
   for (const auto& [index, path] : job.reads)
   {
      const Image& image = job.images.at(index);
      results.push_back(CreateBuffer(GetByteSize(image), VK_BUFFER_USAGE_TRANSFER_DST_BIT, true));
      Transition(commands, image.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      CopyToBuffer(commands, image.image, image.width, image.height, results.back());
   }
   End(commands);
   Submit(queue, commands, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
   Check(vkQueueWaitIdle(queue), "vkQueueWaitIdle");

   for (size_t i = 0; i < job.reads.size(); i++)
   {
      const auto& [index, path] = job.reads[i];
      std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(results[i].data), std::streamsize(GetByteSize(job.images[index])));
   }
   if (job.marks > 1)
   {
      std::vector<uint64_t> times(query);
      Check(vkGetQueryPoolResults(device, queries, 0, query, times.size() * 8, times.data(), 8, VK_QUERY_RESULT_64_BIT), "vkGetQueryPoolResults");
      for (uint32_t mark = 0; mark + 1 < job.marks; mark++)
      {
         std::vector<double> spans;
         for (uint32_t i = 0; i < job.repeats; i++)
            spans.push_back(double(times[i * job.marks + mark + 1] - times[i * job.marks + mark]) * properties.limits.timestampPeriod / 1000.0);
         std::ranges::nth_element(spans, spans.begin() + spans.size() / 2);
         printf("%s%.1f", mark ? " " : "", spans[spans.size() / 2]);
      }
      printf("\n");
   }
   DestroyDevice();
   return validation_errors ? 1 : 0;
}
