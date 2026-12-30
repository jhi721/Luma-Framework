// DLSS Ray Reconstruction through Luma's own super resolution draw, against plain DLSS: a noisy image with known guides, whose clean one is known too. Then
// what a game may lack, which DLSS has to draw all the same.
// Usage, through GpuLock.py: RayReconstructionTest.exe <the module's vulkan-1.dll> present|missing [validate]. "missing": nvngx_dlssd.dll isn't there.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <random>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <Windows.h>
#include <DirectXPackedVector.h>

#include "../VulkanCaptureTest/VulkanApp.hpp"
#include "RayReconstructionTest.hpp"

namespace {
using namespace DirectX::PackedVector;

constexpr VkFormat HDR_FORMAT = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr int FRAMES = 40; // To settle
constexpr int SHORT_FRAMES = 3; // To see who draws
constexpr float SPECULAR = 0.25f; // Of the wall. Its reflection has all of the noise.
constexpr float ROUGHNESS = 0.3f;
constexpr uint32_t WINDOW_WIDTH = 160, WINDOW_HEIGHT = 90;

VkBool32 VKAPI_CALL OnNgxMessage(VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data, void*)
{
   // NGX makes its images in the wrong layout, once
   if (data->pMessageIdName && strcmp(data->pMessageIdName, "VUID-VkImageMemoryBarrier-oldLayout-01197") == 0 && strstr(data->pMessage, "[nv.ngx.dlss"))
      return VK_FALSE;
   ReportValidationError(*data, data->pMessage);
   return VK_FALSE;
}

float Halton(int index, int base)
{
   float result = 0.f, fraction = 1.f;
   for (; index > 0; index /= base)
   {
      fraction /= float(base);
      result += fraction * float(index % base);
   }
   return result;
}

// At a pixel of the output: a matte checker under an even light, and its reflection
std::array<float, 3> GetAlbedo(float x, float y)
{
   const bool on = (int(x / 24.f) + int(y / 24.f)) % 2 == 0;
   return on ? std::array{0.7f, 0.5f, 0.3f} : std::array{0.15f, 0.2f, 0.4f};
}

float GetReflection(float x, float y)
{
   return SPECULAR * (2.f + 1.5f * std::sin(x * 0.008f) * std::cos(y * 0.012f));
}

Test::Image CreateTestImage(uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage)
{
   usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
   return {.image = CreateBoundImage(GetImageInfo(width, height, format, usage)), .format = format, .width = width, .height = height, .usage = usage};
}

void Move(VkCommandBuffer commands, Test::Image& image, VkImageLayout layout)
{
   Transition(commands, image.image, image.layout, layout);
   image.layout = layout;
}

void Clear(VkCommandBuffer commands, Test::Image& image, const VkClearColorValue& value)
{
   Move(commands, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   vkCmdClearColorImage(commands, image.image, image.layout, &value, 1, &COLOR_RANGE);
}

void Upload(VkCommandBuffer commands, Test::Image& image, const Buffer& buffer)
{
   Move(commands, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   const VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {Test::RENDER_WIDTH, Test::RENDER_HEIGHT, 1}};
   vkCmdCopyBufferToImage(commands, buffer.buffer, image.image, image.layout, 1, &copy);
}
} // namespace

int main(int argc, char** argv)
{
   if (argc < 3)
      Fail("usage: <the module's vulkan-1.dll> present|missing [validate]", argc);
   const bool has_library = strcmp(argv[2], "present") == 0;
   const HMODULE luma = LoadLibraryA(argv[1]);
   if (!luma)
      Fail("the module's vulkan-1.dll", GetLastError());
   const auto set = reinterpret_cast<void (*)(bool, int)>(GetProcAddress(luma, "LumaRrTestSet"));
   const auto draw = reinterpret_cast<bool (*)(VkCommandBuffer, const Test::Frame&)>(GetProcAddress(luma, "LumaRrTestDraw"));
   const auto get_state = reinterpret_cast<void (*)(Test::State&)>(GetProcAddress(luma, "LumaRrTestGetState"));
   if (!set || !draw || !get_state)
      Fail("the module isn't this test's", 0);

   CreateInstance("Luma Ray Reconstruction test", VK_API_VERSION_1_1, argc > 3 && strcmp(argv[3], "validate") == 0 ? &OnNgxMessage : nullptr);
   FindGpu("nvidia");
   const uint32_t family = FindGraphicsFamily();
   WindowSwapchain swapchain = {.window = CreateAppWindow(L"Luma Ray Reconstruction test", WINDOW_WIDTH, WINDOW_HEIGHT)};
   swapchain.surface = CreateSurface(swapchain.window, family);
   const VkDeviceQueueCreateInfo queue_info = GetQueueInfo(family);
   constexpr const char* EXTENSIONS[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
   CreateDevice({.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queue_info,
      .enabledExtensionCount = uint32_t(std::size(EXTENSIONS)),
      .ppEnabledExtensionNames = EXTENSIONS});
   const VkQueue queue = GetQueue(family);
   const VkCommandBuffer commands = AllocateCommands(CreateCommandPool(family));
   const VkFence fence = CreateFence();
   const VkSemaphore acquired = CreateSemaphoreObject();
   swapchain.Create(WINDOW_WIDTH, WINDOW_HEIGHT);

   constexpr VkImageUsageFlags SAMPLED = VK_IMAGE_USAGE_SAMPLED_BIT;
   Test::Frame frame = {.color = CreateTestImage(Test::RENDER_WIDTH, Test::RENDER_HEIGHT, HDR_FORMAT, SAMPLED),
      .depth = CreateTestImage(Test::RENDER_WIDTH, Test::RENDER_HEIGHT, VK_FORMAT_R32_SFLOAT, SAMPLED),
      .motion = CreateTestImage(Test::RENDER_WIDTH, Test::RENDER_HEIGHT, VK_FORMAT_R16G16_SFLOAT, SAMPLED),
      .output = CreateTestImage(Test::OUTPUT_WIDTH, Test::OUTPUT_HEIGHT, HDR_FORMAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | SAMPLED),
      .guides = {CreateTestImage(Test::GUIDE_WIDTH, Test::GUIDE_HEIGHT, VK_FORMAT_R8G8B8A8_UNORM, SAMPLED),
         CreateTestImage(Test::GUIDE_WIDTH, Test::GUIDE_HEIGHT, VK_FORMAT_R8G8B8A8_UNORM, SAMPLED), CreateTestImage(Test::GUIDE_WIDTH, Test::GUIDE_HEIGHT, HDR_FORMAT, SAMPLED),
         CreateTestImage(Test::GUIDE_WIDTH, Test::GUIDE_HEIGHT, VK_FORMAT_R16_SFLOAT, SAMPLED), CreateTestImage(Test::GUIDE_WIDTH, Test::GUIDE_HEIGHT, HDR_FORMAT, SAMPLED),
         CreateTestImage(Test::GUIDE_WIDTH, Test::GUIDE_HEIGHT, VK_FORMAT_R16_SFLOAT, SAMPLED)}};
   Test::Image other_format = CreateTestImage(Test::GUIDE_WIDTH, Test::GUIDE_HEIGHT, VK_FORMAT_R32G32B32A32_SFLOAT, SAMPLED);
   Test::Image unreadable = CreateTestImage(Test::GUIDE_WIDTH, Test::GUIDE_HEIGHT, VK_FORMAT_R16_SFLOAT, VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   const Buffer color_upload = CreateBuffer(VkDeviceSize(Test::RENDER_WIDTH) * Test::RENDER_HEIGHT * 8, VK_BUFFER_USAGE_TRANSFER_SRC_BIT),
                albedo_upload = CreateBuffer(VkDeviceSize(Test::RENDER_WIDTH) * Test::RENDER_HEIGHT * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT),
                readback = CreateBuffer(VkDeviceSize(Test::OUTPUT_WIDTH) * Test::OUTPUT_HEIGHT * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);

   std::mt19937 random(1);
   int index = 0;
   // What the optional guides tell: nothing, that all of the image is a transparent, that a blur made all of it, or the first in another format
   enum class Told
   {
      Nothing,
      Transparent,
      Blurred,
      OtherFormat,
   };
   Told told = Told::Nothing;
   bool resets = false;
   double noise = 0.0; // The input's error
   // False when super resolution drew nothing
   const auto render = [&](Test::Lack lack, bool reads) {
      const float jitter_x = Halton(index % 32 + 1, 2) - 0.5f, jitter_y = Halton(index % 32 + 1, 3) - 0.5f;
      index++;
      auto* color = reinterpret_cast<HALF*>(color_upload.data);
      auto* albedo = reinterpret_cast<uint8_t*>(albedo_upload.data);
      constexpr float SCALE_X = float(Test::OUTPUT_WIDTH) / Test::RENDER_WIDTH, SCALE_Y = float(Test::OUTPUT_HEIGHT) / Test::RENDER_HEIGHT;
      double error = 0.0, reference = 0.0;
      for (uint32_t y = 0; y < Test::RENDER_HEIGHT; y++)
      {
         for (uint32_t x = 0; x < Test::RENDER_WIDTH; x++, color += 4, albedo += 4)
         {
            const float output_x = (float(x) + 0.5f + jitter_x) * SCALE_X, output_y = (float(y) + 0.5f + jitter_y) * SCALE_Y;
            const std::array<float, 3> matte = GetAlbedo(output_x, output_y);
            // As of one ray per pixel: a few bright hits among darkness, whose mean is right
            const float reflection = GetReflection(output_x, output_y), traced = (random() & 3) == 0 ? 4.f * reflection : 0.f;
            for (int c = 0; c < 3; c++)
            {
               color[c] = XMConvertFloatToHalf(matte[c] + traced);
               albedo[c] = uint8_t(matte[c] * 255.f + 0.5f);
               error += std::abs(traced - reflection);
               reference += matte[c] + reflection;
            }
            color[3] = XMConvertFloatToHalf(1.f);
            albedo[3] = 255;
         }
      }
      noise = error / reference;

      PumpMessages();
      const uint32_t image = swapchain.Acquire(acquired);
      Begin(commands);
      // Outside of the render size a guide has what isn't the scene's
      constexpr float RANGE = 1000.f / (1000.f - 0.1f);
      Upload(commands, frame.color, color_upload);
      Clear(commands, frame.depth, {{RANGE - 0.1f * RANGE / 5.f}});
      Clear(commands, frame.motion, {});
      Clear(commands, frame.guides[0], {{1.f, 0.f, 1.f, 1.f}});
      Transition(commands, frame.guides[0].image, frame.guides[0].layout, frame.guides[0].layout);
      Upload(commands, frame.guides[0], albedo_upload);
      Clear(commands, frame.guides[1], {{SPECULAR, SPECULAR, SPECULAR, 1.f}});
      Clear(commands, frame.guides[2], {{0.f, 0.f, -1.f, ROUGHNESS}});
      Clear(commands, frame.guides[3], {{8.f}});
      Clear(commands, frame.guides[4], {});
      if (told != Told::Transparent)
         Upload(commands, frame.guides[4], color_upload);
      Clear(commands, frame.guides[5], {{told == Told::Blurred ? 2.f : 0.f}});
      Clear(commands, frame.output, {{50.f, 0.f, 50.f, 1.f}}); // What a draw that writes nothing would leave
      for (Test::Image* const input : {&frame.color, &frame.depth, &frame.motion, &frame.guides[0], &frame.guides[1], &frame.guides[2], &frame.guides[3], &frame.guides[4], &frame.guides[5]})
         Move(commands, *input, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      Move(commands, frame.output, VK_IMAGE_LAYOUT_GENERAL);
      Test::Frame drawn = frame;
      if (lack == Test::Lack::Usage)
      {
         Clear(commands, unreadable, {{8.f}});
         drawn.guides[3] = unreadable;
      }
      if (told == Told::OtherFormat)
      {
         Clear(commands, other_format, {});
         Move(commands, other_format, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
         drawn.guides[4] = other_format;
      }
      drawn.jitter[0] = jitter_x;
      drawn.jitter[1] = jitter_y;
      drawn.reset = resets || index <= 2; // The second one is the first with new settings
      drawn.lack = lack;
      const bool drew = draw(commands, drawn);
      if (reads)
      {
         Move(commands, frame.output, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
         CopyToBuffer(commands, frame.output.image, Test::OUTPUT_WIDTH, Test::OUTPUT_HEIGHT, readback);
      }
      ClearForPresent(commands, swapchain.images[image]);
      End(commands);
      Submit(queue, commands, acquired, swapchain.rendered[image], fence);
      Present(queue, swapchain.handle, image, swapchain.rendered[image]);
      WaitAndReset(fence);
      return drew;
   };
   // Of the last image, against the clean one. Infinite with a value that isn't finite.
   const auto measure = [&] {
      const auto* texel = reinterpret_cast<const HALF*>(readback.data);
      double error = 0.0, reference = 0.0;
      for (uint32_t y = 0; y < Test::OUTPUT_HEIGHT; y++)
      {
         for (uint32_t x = 0; x < Test::OUTPUT_WIDTH; x++, texel += 4)
         {
            const float output_x = float(x) + 0.5f, output_y = float(y) + 0.5f;
            const std::array<float, 3> matte = GetAlbedo(output_x, output_y);
            for (int c = 0; c < 3; c++)
            {
               const float value = XMConvertHalfToFloat(texel[c]), wanted = matte[c] + GetReflection(output_x, output_y);
               error += std::isfinite(value) ? std::abs(value - wanted) : INFINITY;
               reference += wanted;
            }
         }
      }
      return error / reference;
   };
   // Whether each drew, after a frame that the settings wait for. The same images each time: plain DLSS's error depends on the noise.
   const auto run = [&](Test::Lack lack, int frames) {
      random.seed(1);
      index = 0;
      render(Test::Lack::Nothing, false);
      bool drew = true;
      for (int i = 0; i < frames; i++)
         drew &= render(lack, i == frames - 1);
      return drew;
   };
   const auto get = [&] {
      Test::State state;
      get_state(state);
      return state;
   };

   set(false, 0);
   for (int i = 0; i < 3; i++) // The providers load at a present
      render(Test::Lack::Nothing, false);
   run(Test::Lack::Nothing, FRAMES); // DLSS makes its own exposure, which a reset leaves as it is
   const bool drew_dlss = run(Test::Lack::Nothing, FRAMES);
   Test::State state = get();
   const double dlss_error = measure();
   Report(drew_dlss && state.dlss && !state.active && !state.ran, "DLSS draws while Ray Reconstruction is off", std::format("noise {:.1f}%, error {:.1f}%, {}", noise * 100.0, dlss_error * 100.0, state.obstacle));

   if (!has_library)
   {
      set(true, 0);
      const bool drew = run(Test::Lack::Nothing, FRAMES);
      state = get();
      const double error = measure();
      Report(drew && state.dlss && !state.active && !state.ran && std::string_view(state.obstacle).contains("nvngx_dlssd.dll") && std::abs(error - dlss_error) < 0.05,
         "DLSS draws without nvngx_dlssd.dll", std::format("error {:.1f}%, {}", error * 100.0, state.obstacle));
      DestroyDevice(swapchain.handle);
      EndApp();
   }

   constexpr std::array<std::pair<const char*, uint32_t>, 4> PRESETS = {{{"Default", 0}, {"D", 4}, {"E", 5}, {"F", 6}}};
   for (int i = 0; i < int(PRESETS.size()); i++)
   {
      set(true, i);
      const bool drew = run(Test::Lack::Nothing, FRAMES);
      state = get();
      const double error = measure();
      Report(drew && state.active && state.ran && state.preset == PRESETS[i].second && state.phases >= 32 && error < noise / 4.0 && error < dlss_error / 4.0,
         std::format("Ray Reconstruction denoises with preset {}", PRESETS[i].first),
         std::format("error {:.1f}%, preset {}, {} phases{}{}", error * 100.0, state.preset, state.phases, *state.obstacle ? ", " : "", state.obstacle));
   }

   // The optional guides: the presets E and F read them, and it runs without them
   const auto capture = [&](Test::Lack lack, Told tells) {
      constexpr int PERIOD = 8; // E and F have something that a reset leaves and that comes back after as many frames
      told = tells;
      run(lack, PERIOD - 1); // After the one that the settings wait for
      told = Told::Nothing;
      const auto* texels = reinterpret_cast<const HALF*>(readback.data);
      return std::pair(std::vector<HALF>(texels, texels + size_t(Test::OUTPUT_WIDTH) * Test::OUTPUT_HEIGHT * 4), get().ran);
   };
   using Captured = decltype(capture(Test::Lack::Nothing, Told::Nothing));
   const auto compare = [](const Captured& a, const Captured& b) {
      double difference = 0.0;
      for (size_t i = 0; i < a.first.size(); i++)
         difference += std::abs(XMConvertHalfToFloat(a.first[i]) - XMConvertHalfToFloat(b.first[i]));
      return difference / double(a.first.size());
   };
   for (int i = 1; i < int(PRESETS.size()); i++)
   {
      set(true, i);
      capture(Test::Lack::Nothing, Told::Nothing);
      const Captured first = capture(Test::Lack::Nothing, Told::Nothing), second = capture(Test::Lack::Nothing, Told::Nothing);
      const Captured transparent = capture(Test::Lack::Nothing, Told::Transparent), blurred = capture(Test::Lack::Nothing, Told::Blurred);
      const Captured without_opaque = capture(Test::Lack::Opaque, Told::Nothing), without_blur = capture(Test::Lack::Blur, Told::Nothing);
      const Captured other = capture(Test::Lack::Nothing, Told::OtherFormat);
      const double same = compare(first, second), with_transparent = compare(first, transparent), with_blur = compare(first, blurred);
      const bool reads = PRESETS[i].second >= 5;
      const double limit = std::max(same * 4.0, 1e-4);
      Report(first.second && transparent.second && blurred.second && (with_transparent > limit) == reads && (with_blur > limit) == reads,
         std::format("preset {} {} the optional guides", PRESETS[i].first, reads ? "reads" : "doesn't read"), std::format("apart by {:.6f}, transparent {:.6f}, blurred {:.6f}", same, with_transparent, with_blur));
      Report(without_opaque.second && without_blur.second && other.second && compare(without_opaque, other) <= limit, std::format("preset {} runs without either, and leaves out one in another format", PRESETS[i].first),
         std::format("apart by {:.6f}", compare(without_opaque, other)));
   }

   // The game still tags for it: it runs again as soon as nothing is missing
   constexpr std::array<std::tuple<const char*, const char*, Test::Lack>, 5> MISSING = {{{"the diffuse albedo", "sr_diffuse_albedo", Test::Lack::Diffuse}, {"the specular albedo", "sr_specular_albedo", Test::Lack::Specular},
      {"the normals", "sr_normals_roughness", Test::Lack::Normals}, {"the hit distance", "sr_specular_hit_distance", Test::Lack::HitDistance}, {"the matrices", "matrices", Test::Lack::Matrices}}};
   for (const auto& [name, entry, lack] : MISSING)
   {
      const bool drew = run(lack, SHORT_FRAMES);
      state = get();
      const bool wrote = measure() < 2.0;
      const std::string obstacle = state.obstacle;
      const bool is_plain = drew && wrote && state.dlss && state.active && !state.ran && obstacle.contains(entry);
      render(Test::Lack::Nothing, false);
      Report(is_plain && get().ran, std::format("DLSS draws without {}, then Ray Reconstruction again", name), obstacle);
   }

   // Frames that lack something among those that don't
   set(true, 2);
   run(Test::Lack::Nothing, Test::IDLE_FRAMES + 2); // DLSS's own feature goes
   const Test::State alone = get();
   bool drew = true, alternated = true;
   for (int i = 0; i < int(2 * Test::IDLE_FRAMES); i++)
   {
      const bool lacks = i % 2 == 1;
      drew &= render(lacks ? Test::Lack::Matrices : Test::Lack::Nothing, false);
      alternated &= get().ran == !lacks;
   }
   const Test::State both = get();
   Report(drew && alternated && both.made[0] == alone.made[0] + 1 && both.made[1] == alone.made[1] && both.released[0] == alone.released[0] && both.released[1] == alone.released[1],
      "a feature of each draws every other frame", std::format("{} and {} made, {} and {} released", both.made[0] - alone.made[0], both.made[1] - alone.made[1], both.released[0] - alone.released[0], both.released[1] - alone.released[1]));
   run(Test::Lack::Matrices, Test::IDLE_FRAMES + 2);
   state = get();
   Report(state.released[1] == both.released[1] + 1 && state.released[0] == both.released[0], "Ray Reconstruction's is released once only DLSS draws",
      std::format("{} and {} released", state.released[0] - both.released[0], state.released[1] - both.released[1]));

   // The same last frame, after one of Ray Reconstruction, one that lacks something, or as a camera cut
   const auto finish = [&](Test::Lack before, bool cuts) {
      run(Test::Lack::Nothing, 14);
      render(before, false);
      resets = cuts;
      render(Test::Lack::Nothing, true);
      resets = false;
      const auto* texels = reinterpret_cast<const HALF*>(readback.data);
      return Captured(std::vector<HALF>(texels, texels + size_t(Test::OUTPUT_WIDTH) * Test::OUTPUT_HEIGHT * 4), get().ran);
   };
   set(true, 1); // D: a reset leaves nothing of it
   finish(Test::Lack::Nothing, false);
   const Captured continued = finish(Test::Lack::Nothing, false), cut = finish(Test::Lack::Nothing, true), after_gap = finish(Test::Lack::Matrices, false);
   const double from_cut = compare(after_gap, cut), from_continued = compare(continued, cut);
   Report(continued.second && cut.second && after_gap.second && from_cut < from_continued / 4.0, "Ray Reconstruction starts over after a frame without it",
      std::format("apart from a camera cut by {:.6f}, the history makes {:.6f}", from_cut, from_continued));

   drew = run(Test::Lack::Usage, SHORT_FRAMES);
   state = get();
   Report(drew && measure() < 2.0 && state.dlss && !state.active && !state.ran && std::string_view(state.obstacle).contains("sr_specular_hit_distance"),
      "DLSS draws what Ray Reconstruction refuses", state.obstacle);
   run(Test::Lack::Nothing, SHORT_FRAMES);
   Report(!get().active, "it isn't asked again at once");
   set(true, 0);
   run(Test::Lack::Nothing, SHORT_FRAMES);
   Report(get().ran, "it is when a setting changes");

   drew = run(Test::Lack::FixedResolution, SHORT_FRAMES);
   state = get();
   Report(drew && measure() < 2.0 && state.dlss && !state.active && !state.ran && std::string_view(state.obstacle).contains("dynamic resolution"), "DLSS draws a dynamic resolution", state.obstacle);

   set(false, 0);
   drew = run(Test::Lack::Nothing, FRAMES);
   state = get();
   const double error = measure();
   Report(drew && state.dlss && !state.ran && std::abs(error - dlss_error) < 0.05, "DLSS draws as before once it's off", std::format("error {:.1f}%", error * 100.0));

   DestroyDevice(swapchain.handle);
   EndApp();
}
