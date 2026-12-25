// What DOOM (2016)'s scene in 16 bit float costs on a GPU, and Luma's motion blur against the game's on real targets. Built and run by Cost.py,
// in a folder with the shaders: CostTest <nvidia or amd>. Exit code: 1 if anything failed.
#include "../VulkanCaptureTest/VulkanApp.hpp"

#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <random>

#pragma comment(lib, "user32")

DECLARE(vkCmdWriteTimestamp)

namespace {
constexpr uint32_t WIDTH = 3840, HEIGHT = 2160, TILE = 64;
constexpr uint32_t TILES_X = (WIDTH + TILE - 1) / TILE, TILES_Y = (HEIGHT + TILE - 1) / TILE;
constexpr VkFormat HALF = VK_FORMAT_R16G16B16A16_SFLOAT, PACKED = VK_FORMAT_B10G11R11_UFLOAT_PACK32, VECTORS = VK_FORMAT_R16G16_SFLOAT;
constexpr VkImageLayout READ = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
constexpr uint32_t OWN_CONSTANTS = 48, OWN_SAMPLERS = 64; // Where Core moves b0 and s0

struct Image
{
   VkImage image = VK_NULL_HANDLE;
   VkImageView view = VK_NULL_HANDLE;
   VkFormat format = VK_FORMAT_UNDEFINED;
};

struct Pass
{
   VkRenderPass pass = VK_NULL_HANDLE;
   VkFramebuffer framebuffer = VK_NULL_HANDLE;
   VkPipelineLayout layout = VK_NULL_HANDLE;
   VkPipeline pipeline = VK_NULL_HANDLE;
   VkDescriptorSet set = VK_NULL_HANDLE;
};

using Constants = std::array<float, 12>;

VkQueue queue = VK_NULL_HANDLE;
VkCommandBuffer commands = VK_NULL_HANDLE;
VkFence fence = VK_NULL_HANDLE;
VkSampler linear = VK_NULL_HANDLE, point = VK_NULL_HANDLE;
VkDescriptorPool pool = VK_NULL_HANDLE;
VkDescriptorSetLayout own_set = VK_NULL_HANDLE, game_set = VK_NULL_HANDLE;
VkPipelineLayout own_layout = VK_NULL_HANDLE, game_layout = VK_NULL_HANDLE;
VkShaderModule vertex = VK_NULL_HANDLE;

uint16_t ToHalf(float value)
{
   if (std::isinf(value))
      return 0x7C00;
   if (std::abs(value) < 6.2e-5f)
      return 0;
   const uint32_t bits = std::bit_cast<uint32_t>(value);
   return uint16_t(((bits >> 16) & 0x8000) | (((bits >> 13) & 0x3FFFF) - ((127 - 15) << 10)));
}

Image MakeImage(uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
{
   const VkImage image = CreateBoundImage(GetImageInfo(width, height, format, usage | VK_IMAGE_USAGE_SAMPLED_BIT));
   return {image, CreateView(image, format), format};
}

template <typename Record>
void Run(Record&& record)
{
   Begin(commands);
   record();
   End(commands);
   Submit(queue, commands, VK_NULL_HANDLE, VK_NULL_HANDLE, fence);
   WaitAndReset(fence);
}

Image Upload(uint32_t width, uint32_t height, VkFormat format, const std::vector<uint16_t>& texels)
{
   const Image image = MakeImage(width, height, format, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
   const Buffer buffer = CreateBuffer(texels.size() * sizeof(uint16_t), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
   memcpy(buffer.data, texels.data(), texels.size() * sizeof(uint16_t));
   Run([&] {
      Transition(commands, image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      const VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {width, height, 1}};
      vkCmdCopyBufferToImage(commands, buffer.buffer, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
      Transition(commands, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, READ);
   });
   return image;
}

VkSampler MakeSampler(VkFilter filter)
{
   constexpr VkSamplerAddressMode CLAMP = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
   const VkSamplerCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = filter, .minFilter = filter, .addressModeU = CLAMP, .addressModeV = CLAMP, .addressModeW = CLAMP};
   return CREATE(Sampler, info);
}

// `sources` from t0, null ones aren't read
Pass MakePass(const char* shader, const char* entry, bool own, std::array<Image, 4> sources, const std::vector<Image>& targets, const Constants& constants)
{
   Pass pass = {.layout = own ? own_layout : game_layout, .set = AllocateSet(pool, own ? own_set : game_set)};
   std::vector<VkAttachmentDescription> attachments;
   std::vector<VkAttachmentReference> references;
   std::vector<VkImageView> views;
   for (const Image& target : targets)
   {
      references.push_back({uint32_t(attachments.size()), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
      attachments.push_back({.format = target.format, .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = READ});
      views.push_back(target.view);
   }
   const VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = uint32_t(references.size()), .pColorAttachments = references.data()};
   constexpr VkPipelineStageFlags TARGET = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, SHADER = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
   constexpr VkSubpassDependency DEPENDENCIES[] = {{VK_SUBPASS_EXTERNAL, 0, TARGET | SHADER, TARGET | SHADER, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT, 0},
      {0, VK_SUBPASS_EXTERNAL, TARGET, SHADER, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, 0}};
   const VkRenderPassCreateInfo pass_info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = uint32_t(attachments.size()),
      .pAttachments = attachments.data(),
      .subpassCount = 1,
      .pSubpasses = &subpass,
      .dependencyCount = 2,
      .pDependencies = DEPENDENCIES};
   pass.pass = CREATE(RenderPass, pass_info);
   pass.framebuffer = CreateFramebuffer(pass.pass, WIDTH, HEIGHT, views);
   GraphicsPipelineState state(pass.layout, pass.pass, GetStage(VK_SHADER_STAGE_VERTEX_BIT, vertex, "main"), GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader(shader), entry));
   state.assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
   state.blend.attachmentCount = uint32_t(targets.size());
   pass.pipeline = state.Create();

   const Buffer buffer = CreateBuffer(sizeof(constants), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
   memcpy(buffer.data, constants.data(), sizeof(constants));
   const VkDescriptorBufferInfo buffer_info = {buffer.buffer, 0, VK_WHOLE_SIZE};
   const VkWriteDescriptorSet constants_write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = pass.set, .dstBinding = own ? OWN_CONSTANTS : 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &buffer_info};
   vkUpdateDescriptorSets(device, 1, &constants_write, 0, nullptr);
   for (uint32_t i = 0; i < sources.size(); i++)
   {
      if (!sources[i].view)
         continue;
      const VkDescriptorImageInfo image_info = {i == 3 ? point : linear, sources[i].view, READ};
      const VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = pass.set, .dstBinding = i, .descriptorCount = 1, .descriptorType = own ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &image_info};
      vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
   }
   for (uint32_t i = 0; i < 2 && own; i++)
   {
      const VkDescriptorImageInfo sampler_info = {.sampler = i == 0 ? linear : point};
      const VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = pass.set, .dstBinding = OWN_SAMPLERS + i, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &sampler_info};
      vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
   }
   return pass;
}

void Draw(const Pass& pass)
{
   constexpr VkRect2D AREA = {{0, 0}, {WIDTH, HEIGHT}};
   constexpr VkViewport VIEWPORT = {0.f, 0.f, float(WIDTH), float(HEIGHT), 0.f, 1.f};
   const VkRenderPassBeginInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = pass.pass, .framebuffer = pass.framebuffer, .renderArea = AREA};
   vkCmdBeginRenderPass(commands, &info, VK_SUBPASS_CONTENTS_INLINE);
   vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pass.pipeline);
   vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pass.layout, 0, 1, &pass.set, 0, nullptr);
   vkCmdSetViewport(commands, 0, 1, &VIEWPORT);
   vkCmdSetScissor(commands, 0, 1, &AREA);
   vkCmdDraw(commands, 4, 1, 0, 0);
   vkCmdEndRenderPass(commands);
}

// The median of many frames, in milliseconds
double Measure(std::span<const Pass> passes)
{
   constexpr VkQueryPoolCreateInfo INFO = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
   static const VkQueryPool queries = CREATE(QueryPool, INFO);
   VkPhysicalDeviceProperties properties = {};
   vkGetPhysicalDeviceProperties(physical_device, &properties);
   constexpr int WARM_UP = 100, FRAMES = 300;
   std::vector<double> times;
   for (int frame = 0; frame < WARM_UP + FRAMES; frame++)
   {
      Run([&] {
         vkCmdResetQueryPool(commands, queries, 0, 2);
         vkCmdWriteTimestamp(commands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 0);
         for (const Pass& pass : passes)
            Draw(pass);
         vkCmdWriteTimestamp(commands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 1);
      });
      uint64_t values[2] = {};
      Check(vkGetQueryPoolResults(device, queries, 0, 2, sizeof(values), values, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT), "vkGetQueryPoolResults");
      if (frame >= WARM_UP)
         times.push_back(double(values[1] - values[0]) * properties.limits.timestampPeriod / 1e6);
   }
   std::ranges::nth_element(times, times.begin() + times.size() / 2);
   return times[times.size() / 2];
}

std::vector<uint32_t> Read(const Image& image)
{
   static const Buffer buffer = CreateBuffer(VkDeviceSize(WIDTH) * HEIGHT * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
   Run([&] {
      Transition(commands, image.image, READ, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      CopyToBuffer(commands, image.image, WIDTH, HEIGHT, buffer);
      Transition(commands, image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, READ);
   });
   std::vector<uint32_t> texels(size_t(WIDTH) * HEIGHT);
   memcpy(texels.data(), buffer.data, texels.size() * 4);
   return texels;
}

// In steps of the format: a channel's bits are in the order of its values
void Compare(const std::string& name, const std::vector<uint32_t>& game, const std::vector<uint32_t>& ours, const std::vector<uint32_t>& unblurred)
{
   int64_t largest = 0;
   size_t different = 0, blurred = 0;
   for (size_t i = 0; i < game.size(); i++)
   {
      for (const auto& [shift, mask] : {std::pair(0, 0x7FFu), std::pair(11, 0x7FFu), std::pair(22, 0x3FFu)})
         largest = std::max(largest, std::abs(int64_t((game[i] >> shift) & mask) - int64_t((ours[i] >> shift) & mask)));
      different += game[i] != ours[i];
      blurred += game[i] != unblurred[i];
   }
   char detail[160];
   snprintf(detail, sizeof(detail), "%.4f%% of the pixels differ, by up to %lld steps of the format; %.0f%% are blurred", 100. * double(different) / double(game.size()), largest, 100. * double(blurred) / double(game.size()));
   Report(largest <= 1 && different < game.size() / 100 && blurred > game.size() / 2, name, detail);
}
} // namespace

int main(int argc, char** argv)
{
   if (argc < 2)
      return 1;
   CreateInstance("DoomSceneCost", VK_API_VERSION_1_0, nullptr);
   FindGpu(argv[1]);
   const uint32_t family = FindGraphicsFamily();
   const VkDeviceQueueCreateInfo queue_info = GetQueueInfo(family);
   constexpr const char* EXTENSIONS[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME}; // The helpers load its functions
   CreateDevice({.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info, .enabledExtensionCount = 1, .ppEnabledExtensionNames = EXTENSIONS});
   LOAD_DEVICE(vkCmdWriteTimestamp)
   queue = GetQueue(family);
   commands = AllocateCommands(CreateCommandPool(family));
   fence = CreateFence();
   linear = MakeSampler(VK_FILTER_LINEAR);
   point = MakeSampler(VK_FILTER_NEAREST);
   constexpr VkDescriptorPoolSize SIZES[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 64}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 256}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 256}, {VK_DESCRIPTOR_TYPE_SAMPLER, 128}};
   pool = CreateSetPool(64, SIZES);
   std::vector<VkDescriptorSetLayoutBinding> own = {{OWN_CONSTANTS, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT}}, game = {{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT}};
   for (uint32_t i = 0; i < 4; i++)
      own.push_back({i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT});
   for (uint32_t i = 0; i < 2; i++)
      own.push_back({OWN_SAMPLERS + i, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT});
   for (uint32_t i = 1; i < 4; i++)
      game.push_back({i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT});
   own_set = CreateSetLayout(own);
   game_set = CreateSetLayout(game);
   own_layout = CreatePipelineLayout({&own_set, 1});
   game_layout = CreatePipelineLayout({&game_set, 1});
   vertex = LoadShader("Copy_VS");

   // A scene with noise, and everything moving by 10 to 60 pixels: the motion blur's longest path everywhere
   std::minstd_rand random(1);
   const auto next = [&random](float low, float high) { return low + (high - low) * float(random() % 65536) / 65536.f; };
   std::vector<uint16_t> color, vectors, tiles, still;
   for (uint32_t y = 0; y < HEIGHT; y++)
   {
      for (uint32_t x = 0; x < WIDTH; x++)
      {
         for (const float phase : {0.f, 1.f, 2.f})
            color.push_back(ToHalf((1.5f + std::sin(float(x) / 97.f + phase) + 0.4f * std::cos(float(y) / 31.f)) * next(0.8f, 1.2f) * (x % 512 == 0 ? 50.f : 1.f)));
         color.push_back(ToHalf(1.f));
         vectors.push_back(ToHalf(next(0.f, 1.f) < 0.05f ? std::numeric_limits<float>::infinity() : next(float(WIDTH) / 60.f, float(WIDTH) / 10.f)));
         vectors.push_back(ToHalf(((x / 200 + y / 200) % 2 == 0) ? 5.f : next(5.f, 7.f)));
      }
   }
   for (uint32_t i = 0; i < TILES_X * TILES_Y; i++)
   {
      const float angle = next(0.f, 6.28f), length = next(10.f, 60.f) / float(WIDTH);
      tiles.push_back(ToHalf(std::cos(angle) * length));
      tiles.push_back(ToHalf(std::sin(angle) * length));
   }
   still.resize(tiles.size());
   const Image upscaled = Upload(WIDTH, HEIGHT, HALF, color), velocity = Upload(WIDTH, HEIGHT, VECTORS, vectors);
   const std::pair<const char*, Image> motions[] = {{"everything moves", Upload(TILES_X, TILES_Y, VECTORS, tiles)}, {"nothing moves", Upload(TILES_X, TILES_Y, VECTORS, still)}};
   const Image accumulation = MakeImage(WIDTH, HEIGHT, PACKED), game_0 = MakeImage(WIDTH, HEIGHT, PACKED), game_1 = MakeImage(WIDTH, HEIGHT, PACKED);
   const Image scene_0 = MakeImage(WIDTH, HEIGHT, HALF), scene_1 = MakeImage(WIDTH, HEIGHT, HALF), checked = MakeImage(WIDTH, HEIGHT, PACKED);

   VkPhysicalDeviceProperties properties = {};
   vkGetPhysicalDeviceProperties(physical_device, &properties);
   printf("%s, %ux%u, medians of the GPU's time\n", properties.deviceName, WIDTH, HEIGHT);
   const Constants upscaled_constants = {float(WIDTH), float(HEIGHT), 0.f, 128.f};
   const Pass copy = MakePass("Copy_PS", "main", true, {upscaled}, {accumulation}, {});
   const Pass native = MakePass("native_ps", "native_ps", true, {upscaled}, {scene_0, accumulation}, upscaled_constants);
   constexpr std::array QUALITIES = {std::array{"high", "high_ps", "2AB648CD"}, std::array{"medium", "medium_ps", "406669EA"}, std::array{"low", "low_ps", "F00F3391"}};
   for (const auto& [quality, own_shader, game_shader] : QUALITIES)
   {
      const float dither = strcmp(quality, "low") == 0 ? 1.f : 0.f;
      const auto get_constants = [](float first, float second, float enabled) {
         return Constants{0.f, 0.f, 1.f / WIDTH, 1.f / HEIGHT, first, second, enabled, 0.f, 1.f - 0.5f / WIDTH, 1.f - 0.5f / HEIGHT, 1.f, 1.f};
      };
      const Constants first = get_constants(dither, 0.25f, 1.f), second = get_constants(0.f, 1.f, 1.f);
      for (const auto& [motion, map] : motions)
      {
         const Pass game_first = MakePass(game_shader, "main", false, {Image(), map, accumulation, velocity}, {game_0}, first);
         const Pass game_second = MakePass(game_shader, "main", false, {Image(), map, game_0, velocity}, {game_1}, second);
         const Pass own_first = MakePass(own_shader, "blur_ps", true, {Image(), map, scene_0, velocity}, {scene_1, game_0}, first);
         const Pass own_second = MakePass(own_shader, "blur_ps", true, {Image(), map, scene_1, velocity}, {scene_0, game_1}, second);
         if (map.view == motions[0].second.view)
         {
            // Of the same image
            const Pass own_check = MakePass(own_shader, "blur_ps", true, {Image(), map, accumulation, velocity}, {scene_1, checked}, second);
            const Pass game_check = MakePass(game_shader, "main", false, {Image(), map, accumulation, velocity}, {game_0}, second);
            Run([&] {
               Draw(copy);
               Draw(game_check);
               Draw(own_check);
            });
            Compare(std::string("the ") + quality + " quality's motion blur in the game's target", Read(game_0), Read(checked), Read(accumulation));
         }
         const Pass before[] = {copy, game_first, game_second}, after[] = {native, own_first, own_second};
         // In turns, for the clocks
         double times[2] = {1e9, 1e9};
         for (int turn = 0; turn < 3; turn++)
         {
            times[0] = std::min(times[0], Measure(before));
            times[1] = std::min(times[1], Measure(after));
         }
         printf("  %s quality, %s: R11G11B10 %.3f ms, 16 bit %.3f ms, %+.3f ms\n", quality, motion, times[0], times[1], times[1] - times[0]);
         fflush(stdout);
      }
   }
   const Pass off = MakePass("2AB648CD", "main", false, {Image(), motions[0].second, accumulation, velocity}, {game_0}, {0.f, 0.f, 1.f / WIDTH, 1.f / HEIGHT, 0.f, 0.25f, 0.f, 0.f, 1.f, 1.f, 1.f, 1.f});
   const Pass before[] = {copy, off}, after[] = {native, off};
   const double times[] = {Measure(before), Measure(after)};
   printf("  motion blur off: R11G11B10 %.3f ms, 16 bit %.3f ms, %+.3f ms\n", times[0], times[1], times[1] - times[0]);
   DestroyDevice();
   printf("%d failures\n", failures); // Without the validation layer, which would change the times
   return failures ? 1 : 0;
}
