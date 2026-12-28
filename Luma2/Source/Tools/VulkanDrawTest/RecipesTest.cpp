// Shaders that Luma's recipes patch: each draws to a target of its own in every frame. Check.py has the recipes and knows what they change.
// Usage: RecipesTest.exe nvidia|amd <the module's vulkan-1.dll> pipelines|objects. "objects": with shader objects. It prints the first frame's texels, and those of the next
// frame after each "t" in stdin, until that closes.

#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <Windows.h>

#include "../VulkanCaptureTest/VulkanApp.hpp"

namespace {
// clang-format off
#define VK_RECIPES_FUNCTIONS(X) X(vkCmdBeginRendering) X(vkCmdEndRendering)
#define VK_OBJECTS_FUNCTIONS(X) X(vkCreateShadersEXT) X(vkDestroyShaderEXT) X(vkCmdBindShadersEXT) X(vkCmdSetViewportWithCount) X(vkCmdSetScissorWithCount) \
   X(vkCmdSetRasterizerDiscardEnable) X(vkCmdSetPolygonModeEXT) X(vkCmdSetRasterizationSamplesEXT) X(vkCmdSetSampleMaskEXT) X(vkCmdSetAlphaToCoverageEnableEXT) \
   X(vkCmdSetPrimitiveTopology) X(vkCmdSetPrimitiveRestartEnable) X(vkCmdSetDepthTestEnable) X(vkCmdSetDepthWriteEnable) X(vkCmdSetStencilTestEnable) X(vkCmdSetCullMode) \
   X(vkCmdSetFrontFace) X(vkCmdSetDepthBiasEnable) X(vkCmdSetColorBlendEnableEXT) X(vkCmdSetColorWriteMaskEXT) X(vkCmdSetVertexInputEXT)
// clang-format on
VK_RECIPES_FUNCTIONS(DECLARE)
VK_OBJECTS_FUNCTIONS(DECLARE)

constexpr uint32_t TARGET_SIZE = 4;
constexpr VkFormat FORMAT = VK_FORMAT_R32G32B32A32_SFLOAT;
constexpr VkDeviceSize IMAGE_SIZE = VkDeviceSize(TARGET_SIZE) * TARGET_SIZE * 4 * sizeof(float);
constexpr VkRect2D AREA = {{0, 0}, {TARGET_SIZE, TARGET_SIZE}};
constexpr VkViewport VIEWPORT = {.width = TARGET_SIZE, .height = TARGET_SIZE, .maxDepth = 1.f};
constexpr VkShaderStageFlagBits STAGES[] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
constexpr const char* SHADERS[] = {
   "RecipesClampedPS", "RecipesCallbackPS", "RecipesResourcesPS", "RecipesUnknownPS", "RecipesOutputPS", "RecipesStoredPS", "RecipesGatherPS", "RecipesRefusedPS", "RecipesCalls"};

struct Draw
{
   VkPipeline pipeline = VK_NULL_HANDLE;
   std::array<VkShaderEXT, 2> objects = {};
   VkImage target = VK_NULL_HANDLE;
   VkImageView view = VK_NULL_HANDLE;
};

// DXC names an entry point as the function, glslang "main"
const char* GetEntryPoint(const char* shader)
{
   return std::string_view(shader) == "RecipesCalls" ? "main" : shader;
}

VkShaderEXT CreateObject(VkShaderStageFlagBits stage, const char* name)
{
   const std::vector<char> code = ReadShader(name);
   const VkShaderCreateInfoEXT info = {.sType = VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT,
      .stage = stage,
      .nextStage = stage == VK_SHADER_STAGE_VERTEX_BIT ? VkShaderStageFlags(VK_SHADER_STAGE_FRAGMENT_BIT) : 0,
      .codeType = VK_SHADER_CODE_TYPE_SPIRV_EXT,
      .codeSize = code.size(),
      .pCode = code.data(),
      .pName = GetEntryPoint(name)};
   VkShaderEXT shader = VK_NULL_HANDLE;
   Check(vkCreateShadersEXT(device, 1, &info, nullptr, &shader), name);
   cleanup.push_back([shader] { vkDestroyShaderEXT(device, shader, nullptr); });
   return shader;
}

void SetObjectState(VkCommandBuffer commands)
{
   constexpr VkSampleMask SAMPLES = ~0u;
   constexpr VkBool32 NO_BLEND = VK_FALSE;
   constexpr VkColorComponentFlags WRITES = 0xF;
   vkCmdSetViewportWithCount(commands, 1, &VIEWPORT);
   vkCmdSetScissorWithCount(commands, 1, &AREA);
   vkCmdSetVertexInputEXT(commands, 0, nullptr, 0, nullptr);
   vkCmdSetPrimitiveTopology(commands, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
   vkCmdSetPrimitiveRestartEnable(commands, VK_FALSE);
   vkCmdSetRasterizerDiscardEnable(commands, VK_FALSE);
   vkCmdSetPolygonModeEXT(commands, VK_POLYGON_MODE_FILL);
   vkCmdSetRasterizationSamplesEXT(commands, VK_SAMPLE_COUNT_1_BIT);
   vkCmdSetSampleMaskEXT(commands, VK_SAMPLE_COUNT_1_BIT, &SAMPLES);
   vkCmdSetAlphaToCoverageEnableEXT(commands, VK_FALSE);
   vkCmdSetCullMode(commands, VK_CULL_MODE_NONE);
   vkCmdSetFrontFace(commands, VK_FRONT_FACE_CLOCKWISE);
   vkCmdSetDepthTestEnable(commands, VK_FALSE);
   vkCmdSetDepthWriteEnable(commands, VK_FALSE);
   vkCmdSetDepthBiasEnable(commands, VK_FALSE);
   vkCmdSetStencilTestEnable(commands, VK_FALSE);
   vkCmdSetColorBlendEnableEXT(commands, 0, 1, &NO_BLEND);
   vkCmdSetColorWriteMaskEXT(commands, 0, 1, &WRITES);
}
} // namespace

int main(int argc, char** argv)
{
   if (argc < 4)
      Fail("usage: nvidia|amd <the module's vulkan-1.dll> pipelines|objects", argc);
   const bool objects = std::string_view(argv[3]) == "objects";
   if (!LoadLibraryA(argv[2]))
      Fail("the module's vulkan-1.dll", GetLastError());

   CreateInstance("Luma recipes test", VK_API_VERSION_1_3, &OnMessage);
   FindGpu(argv[1]);
   const uint32_t family = FindGraphicsFamily();
   WindowSwapchain swapchain = {.window = CreateAppWindow(L"Luma Vulkan recipes test", 160, 90)};
   swapchain.surface = CreateSurface(swapchain.window, family);
   VkPhysicalDeviceShaderObjectFeaturesEXT object_features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_OBJECT_FEATURES_EXT, .shaderObject = VK_TRUE};
   const VkPhysicalDeviceVulkan13Features features13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = objects ? &object_features : nullptr, .dynamicRendering = VK_TRUE};
   const VkDeviceQueueCreateInfo queue_info = GetQueueInfo(family);
   constexpr const char* EXTENSIONS[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_EXT_SHADER_OBJECT_EXTENSION_NAME};
   CreateDevice({.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &features13,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queue_info,
      .enabledExtensionCount = objects ? 2u : 1u,
      .ppEnabledExtensionNames = EXTENSIONS});
   VK_RECIPES_FUNCTIONS(LOAD_DEVICE)
   if (objects)
   {
      VK_OBJECTS_FUNCTIONS(LOAD_DEVICE)
   }
   const VkQueue queue = GetQueue(family);
   swapchain.Create(160, 90);

   const VkPipelineLayout layout = CreatePipelineLayout({});
   const VkShaderModule vertex = objects ? VK_NULL_HANDLE : LoadShader("RecipesVS");
   const VkShaderEXT vertex_object = objects ? CreateObject(VK_SHADER_STAGE_VERTEX_BIT, "RecipesVS") : VK_NULL_HANDLE;
   constexpr VkPipelineRenderingCreateInfo RENDERING = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &FORMAT};
   std::array<Draw, std::size(SHADERS)> draws;
   for (size_t i = 0; i < draws.size(); i++)
   {
      Draw& draw = draws[i];
      draw.target = CreateBoundImage(GetImageInfo(TARGET_SIZE, TARGET_SIZE, FORMAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT));
      draw.view = CreateView(draw.target, FORMAT);
      if (objects)
      {
         draw.objects = {vertex_object, CreateObject(VK_SHADER_STAGE_FRAGMENT_BIT, SHADERS[i])};
         continue;
      }
      GraphicsPipelineState state(layout, VK_NULL_HANDLE, GetStage(VK_SHADER_STAGE_VERTEX_BIT, vertex, "RecipesVS"),
         GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader(SHADERS[i]), GetEntryPoint(SHADERS[i])));
      state.info.pNext = &RENDERING;
      draw.pipeline = state.Create();
   }

   std::atomic<int> asked = 1; // Texels to print: the first frame's
   std::thread([&] {
      for (int read = 0; (read = getchar()) != EOF;)
         asked += read == 't';
      quit = true;
   }).detach();
   const VkCommandPool pool = CreateCommandPool(family);
   const VkCommandBuffer commands = AllocateCommands(pool);
   const VkSemaphore acquired = CreateSemaphoreObject();
   const VkFence done = CreateFence();
   const Buffer pixels = CreateBuffer(IMAGE_SIZE * draws.size(), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   while (!quit)
   {
      PumpMessages();
      const bool tells = asked > 0;
      const uint32_t image = swapchain.Acquire(acquired);
      Begin(commands);
      for (size_t i = 0; i < draws.size(); i++)
      {
         const Draw& draw = draws[i];
         Transition(commands, draw.target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
         const VkRenderingAttachmentInfo attachment = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = draw.view,
            .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
         const VkRenderingInfo rendering = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = AREA, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &attachment};
         vkCmdBeginRendering(commands, &rendering);
         if (objects)
         {
            SetObjectState(commands);
            vkCmdBindShadersEXT(commands, uint32_t(std::size(STAGES)), STAGES, draw.objects.data());
         }
         else
         {
            vkCmdSetViewport(commands, 0, 1, &VIEWPORT);
            vkCmdSetScissor(commands, 0, 1, &AREA);
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, draw.pipeline);
         }
         vkCmdDraw(commands, 3, 1, 0, 0);
         vkCmdEndRendering(commands);
         Transition(commands, draw.target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
         CopyToBuffer(commands, draw.target, TARGET_SIZE, TARGET_SIZE, pixels, IMAGE_SIZE * i);
      }
      ClearForPresent(commands, swapchain.images[image]);
      End(commands);
      Submit(queue, commands, acquired, swapchain.rendered[image], done);
      Present(queue, swapchain.handle, image, swapchain.rendered[image]);
      WaitAndReset(done);
      if (!tells)
         continue;
      asked--;
      std::string line = "texels";
      for (size_t i = 0; i < draws.size(); i++)
      {
         std::array<float, 4> texel = {};
         memcpy(texel.data(), pixels.data + IMAGE_SIZE * i, sizeof(texel));
         char text[128];
         snprintf(text, sizeof(text), " %s=%g,%g,%g,%g", SHADERS[i], texel[0], texel[1], texel[2], texel[3]);
         line += text;
      }
      printf("%s\n", line.c_str());
      fflush(stdout);
   }
   DestroyDevice(swapchain.handle);
   EndApp();
}
