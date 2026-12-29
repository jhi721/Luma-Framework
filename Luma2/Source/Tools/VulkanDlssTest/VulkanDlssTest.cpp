// Proves DLSS on a Vulkan device made the way DOOM (2016) makes it: Vulkan 1.0, only the swapchain and dedicated allocation extensions.
// "game" leaves the game's create infos as they are, "augmented" raises the version and adds what NGX asks for, as Luma's hooks would.
// "hooked" is "game" with Luma's vulkan-1.dll loaded: its hooks must do the rest.
// "hooked-ext" is "hooked" with a game that uses VK_EXT_buffer_device_address, which excludes the KHR version DLSS needs: its addresses must work too.
// "hooked-ext-kept" stops before DLSS: the game captures addresses too, which only its own extension can go on with.
// "hooked-amd" stops before DLSS, on the AMD gpu, which has none but gets the same hooks. Its driver doesn't have VK_EXT_buffer_device_address.
// No window. Usage: VulkanDlssTest.exe game|augmented|hooked|hooked-ext|hooked-ext-kept|hooked-amd <folder of nvngx_dlss.dll> <Luma's vulkan-1.dll or ->
//    [validate] [Address.spv, for the hooked-ext ones]

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <Windows.h>
#include <DirectXPackedVector.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <nvsdk_ngx_helpers_vk.h>
#include <nvsdk_ngx_vk.h>

#include "../VulkanCaptureTest/Validation.hpp"

namespace {
constexpr const char* PROJECT_ID = "4d0f7f6e-0c0b-4b52-9d0c-2f1f0a6d7c11";
constexpr uint32_t RENDER_WIDTH = 960, RENDER_HEIGHT = 540, OUTPUT_WIDTH = 1920, OUTPUT_HEIGHT = 1080;
constexpr int FRAMES = 16;
constexpr VkFormat COLOR_FORMAT = VK_FORMAT_R16G16B16A16_SFLOAT;

int validation_errors = 0;

// clang-format off
#define VK_GLOBAL_FUNCTIONS(X) \
   X(vkCreateInstance)
#define VK_INSTANCE_FUNCTIONS(X) \
   X(vkEnumeratePhysicalDevices) \
   X(vkGetPhysicalDeviceProperties) \
   X(vkGetPhysicalDeviceMemoryProperties) \
   X(vkCreateDevice) \
   X(vkGetPhysicalDeviceQueueFamilyProperties) \
   X(vkGetDeviceProcAddr)
#define VK_DEVICE_FUNCTIONS(X) \
   X(vkGetDeviceQueue) \
   X(vkCreateImage) \
   X(vkGetImageMemoryRequirements) \
   X(vkAllocateMemory) \
   X(vkBindImageMemory) \
   X(vkCreateImageView) \
   X(vkCreateBuffer) \
   X(vkGetBufferMemoryRequirements) \
   X(vkBindBufferMemory) \
   X(vkMapMemory) \
   X(vkCreateCommandPool) \
   X(vkAllocateCommandBuffers) \
   X(vkBeginCommandBuffer) \
   X(vkEndCommandBuffer) \
   X(vkCmdPipelineBarrier) \
   X(vkCmdClearColorImage) \
   X(vkCmdCopyBufferToImage) \
   X(vkCmdCopyImageToBuffer) \
   X(vkCreateShaderModule) \
   X(vkCreatePipelineLayout) \
   X(vkCreateComputePipelines) \
   X(vkCmdBindPipeline) \
   X(vkCmdPushConstants) \
   X(vkCmdDispatch) \
   X(vkDestroyPipeline) \
   X(vkDestroyPipelineLayout) \
   X(vkDestroyShaderModule) \
   X(vkDestroyBuffer) \
   X(vkFreeMemory) \
   X(vkDestroyCommandPool) \
   X(vkQueueSubmit) \
   X(vkQueueWaitIdle) \
   X(vkDeviceWaitIdle) \
   X(vkDestroyDevice)
// clang-format on
#define DECLARE(name) PFN_##name name = nullptr;
PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
VK_GLOBAL_FUNCTIONS(DECLARE)
VK_INSTANCE_FUNCTIONS(DECLARE)
VK_DEVICE_FUNCTIONS(DECLARE)

[[noreturn]] void Fail(const char* what, long long code)
{
   printf("FAILED: %s (%lld, 0x%08X)\n", what, code, uint32_t(code));
   fflush(stdout);
   ExitProcess(1);
}

void Check(VkResult result, const char* what)
{
   if (result != VK_SUCCESS)
      Fail(what, result);
}

void CheckNgx(NVSDK_NGX_Result result, const char* what)
{
   if (NVSDK_NGX_FAILED(result))
      Fail(what, result);
}

bool Contains(const std::vector<const char*>& names, const char* name)
{
   return std::ranges::any_of(names, [&](const char* other) { return strcmp(name, other) == 0; });
}

void Append(std::vector<const char*>& names, const VkExtensionProperties* properties, uint32_t count, const char* kind)
{
   for (uint32_t i = 0; i < count; i++)
   {
      const bool present = Contains(names, properties[i].extensionName);
      printf("  %s extension %s%s\n", kind, properties[i].extensionName, present ? " (the game's)" : "");
      if (!present)
         names.push_back(_strdup(properties[i].extensionName));
   }
}

VkBool32 VKAPI_CALL OnMessage(VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data, void*)
{
   // NGX makes its images in the wrong layout, once
   if (data->pMessageIdName && strcmp(data->pMessageIdName, "VUID-VkImageMemoryBarrier-oldLayout-01197") == 0 && strstr(data->pMessage, "[nv.ngx.dlss."))
      return VK_FALSE;
   if (++validation_errors <= 12)
      printf("  VALIDATION %s: %.400s\n", data->pMessageIdName ? data->pMessageIdName : "", data->pMessage);
   EndAtValidationError(*data);
   return VK_FALSE;
}

struct Image
{
   VkImage image = VK_NULL_HANDLE;
   VkImageView view = VK_NULL_HANDLE;
   VkFormat format = VK_FORMAT_UNDEFINED;
   uint32_t width = 0, height = 0;
   VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

struct Buffer
{
   VkBuffer buffer = VK_NULL_HANDLE;
   void* data = nullptr;
};

constexpr VkImageSubresourceRange COLOR_RANGE = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

struct Gpu
{
   VkPhysicalDevice physical_device = VK_NULL_HANDLE;
   VkDevice device = VK_NULL_HANDLE;
   VkQueue queue = VK_NULL_HANDLE;
   VkCommandBuffer commands = VK_NULL_HANDLE;

   VkDeviceMemory Allocate(const VkMemoryRequirements& requirements, VkMemoryPropertyFlags flags, PFN_vkAllocateMemory allocate = vkAllocateMemory, const void* next = nullptr) const
   {
      VkPhysicalDeviceMemoryProperties memory = {};
      vkGetPhysicalDeviceMemoryProperties(physical_device, &memory);
      for (uint32_t i = 0; i < memory.memoryTypeCount; i++)
      {
         if ((requirements.memoryTypeBits & (1u << i)) == 0 || (memory.memoryTypes[i].propertyFlags & flags) != flags)
            continue;
         const VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = next, .allocationSize = requirements.size, .memoryTypeIndex = i};
         VkDeviceMemory result = VK_NULL_HANDLE;
         Check(allocate(device, &info, nullptr, &result), "vkAllocateMemory");
         return result;
      }
      Fail("no memory type", flags);
   }

   Image CreateImage(uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage) const
   {
      Image image = {.format = format, .width = width, .height = height};
      const VkImageCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
         .imageType = VK_IMAGE_TYPE_2D,
         .format = format,
         .extent = {width, height, 1},
         .mipLevels = 1,
         .arrayLayers = 1,
         .samples = VK_SAMPLE_COUNT_1_BIT,
         .tiling = VK_IMAGE_TILING_OPTIMAL,
         .usage = usage | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT};
      Check(vkCreateImage(device, &info, nullptr, &image.image), "vkCreateImage");
      VkMemoryRequirements requirements = {};
      vkGetImageMemoryRequirements(device, image.image, &requirements);
      Check(vkBindImageMemory(device, image.image, Allocate(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), 0), "vkBindImageMemory");
      const VkImageViewCreateInfo view = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
         .image = image.image,
         .viewType = VK_IMAGE_VIEW_TYPE_2D,
         .format = format,
         .subresourceRange = COLOR_RANGE};
      Check(vkCreateImageView(device, &view, nullptr, &image.view), "vkCreateImageView");
      return image;
   }

   Buffer CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage) const
   {
      Buffer buffer;
      const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage};
      Check(vkCreateBuffer(device, &info, nullptr, &buffer.buffer), "vkCreateBuffer");
      VkMemoryRequirements requirements = {};
      vkGetBufferMemoryRequirements(device, buffer.buffer, &requirements);
      const VkDeviceMemory memory = Allocate(requirements, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
      Check(vkBindBufferMemory(device, buffer.buffer, memory, 0), "vkBindBufferMemory");
      Check(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &buffer.data), "vkMapMemory");
      return buffer;
   }

   void Begin() const
   {
      const VkCommandBufferBeginInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
      Check(vkBeginCommandBuffer(commands, &info), "vkBeginCommandBuffer");
   }

   void Submit() const
   {
      Check(vkEndCommandBuffer(commands), "vkEndCommandBuffer");
      const VkSubmitInfo info = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &commands};
      Check(vkQueueSubmit(queue, 1, &info, VK_NULL_HANDLE), "vkQueueSubmit");
      Check(vkQueueWaitIdle(queue), "vkQueueWaitIdle");
   }

   void Transition(Image& image, VkImageLayout layout) const
   {
      const VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
         .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
         .oldLayout = image.layout,
         .newLayout = layout,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = image.image,
         .subresourceRange = COLOR_RANGE};
      vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
      image.layout = layout;
   }

   void Clear(Image& image, float r, float g, float b) const
   {
      Transition(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      const VkClearColorValue value = {{r, g, b, 1.f}};
      vkCmdClearColorImage(commands, image.image, image.layout, &value, 1, &COLOR_RANGE);
   }
};

// Linear HDR scene: smooth ramps up to 4 and hard vertical bars, uv is 0 to 1
void GetScene(float u, float v, float color[3])
{
   const bool bar = int(u * 24.f) % 2 == 0;
   color[0] = 0.05f + 4.f * u * v;
   color[1] = bar ? 0.8f : 0.2f;
   color[2] = 0.1f + 0.5f * v;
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

// What a game does with VK_EXT_buffer_device_address, by each way to the functions
void CheckAddresses(const Gpu& gpu, VkInstance instance, HMODULE vulkan, const char* shader_path)
{
   constexpr uint32_t WRITTEN = 42; // Address.spvasm
   std::ifstream file(shader_path, std::ios::binary);
   const std::vector<char> code((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
   if (code.empty())
      Fail("Address.spv", 0);
   const VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(VkDeviceAddress)};
   const VkPipelineLayoutCreateInfo layout_info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1, .pPushConstantRanges = &range};
   VkPipelineLayout layout = VK_NULL_HANDLE;
   Check(vkCreatePipelineLayout(gpu.device, &layout_info, nullptr, &layout), "vkCreatePipelineLayout");

   struct Way
   {
      const char* name;
      PFN_vkVoidFunction (*find)(const Gpu&, VkInstance, HMODULE, const char*);
   };

   constexpr Way WAYS[] = {
      {"vkGetDeviceProcAddr", [](const Gpu& own, VkInstance, HMODULE, const char* name) { return vkGetDeviceProcAddr(own.device, name); }},
      {"vkGetInstanceProcAddr", [](const Gpu&, VkInstance own, HMODULE, const char* name) { return vkGetInstanceProcAddr(own, name); }},
      {"the exports", [](const Gpu&, VkInstance, HMODULE own, const char* name) { return reinterpret_cast<PFN_vkVoidFunction>(GetProcAddress(own, name)); }},
   };
   const auto get_device_address = reinterpret_cast<PFN_vkGetBufferDeviceAddressEXT>(vkGetDeviceProcAddr(gpu.device, "vkGetBufferDeviceAddressEXT"));
   const auto get_instance_address = reinterpret_cast<PFN_vkGetBufferDeviceAddressEXT>(vkGetInstanceProcAddr(instance, "vkGetBufferDeviceAddressEXT"));
   if (!get_device_address || !get_instance_address)
      Fail("no vkGetBufferDeviceAddressEXT", get_device_address != nullptr);
   // Luma gives what its features hook without an instance too (in Development that is both names), but the replaced extension must add nothing to it
   if (vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkGetBufferDeviceAddressEXT") != vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkGetBufferDeviceAddressKHR"))
      Fail("vkGetBufferDeviceAddressEXT without an instance", 0);
   for (const Way& way : WAYS)
   {
      const auto allocate = reinterpret_cast<PFN_vkAllocateMemory>(way.find(gpu, instance, vulkan, "vkAllocateMemory"));
      const auto create_shader_module = reinterpret_cast<PFN_vkCreateShaderModule>(way.find(gpu, instance, vulkan, "vkCreateShaderModule"));
      if (!allocate || !create_shader_module)
         Fail(way.name, 0);
      const VkShaderModuleCreateInfo shader_info = {
         .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = code.size(), .pCode = reinterpret_cast<const uint32_t*>(code.data())};
      VkShaderModule shader = VK_NULL_HANDLE;
      Check(create_shader_module(gpu.device, &shader_info, nullptr, &shader), "vkCreateShaderModule");
      const VkComputePipelineCreateInfo pipeline_info = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
         .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shader, .pName = "main"},
         .layout = layout};
      VkPipeline pipeline = VK_NULL_HANDLE;
      Check(vkCreateComputePipelines(gpu.device, VK_NULL_HANDLE, 1, &pipeline_info, nullptr, &pipeline), "vkCreateComputePipelines");

      // The EXT version asks for no flag of the memory, so a game has none, or others of its own
      for (const bool has_flags : {false, true})
      {
         const VkBufferCreateInfo buffer_info = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 256, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT_EXT};
         VkBuffer buffer = VK_NULL_HANDLE;
         Check(vkCreateBuffer(gpu.device, &buffer_info, nullptr, &buffer), "vkCreateBuffer");
         VkMemoryRequirements requirements = {};
         vkGetBufferMemoryRequirements(gpu.device, buffer, &requirements);
         const VkMemoryAllocateFlagsInfo flags = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_MASK_BIT, .deviceMask = 1};
         const VkMemoryDedicatedAllocateInfo dedicated = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .pNext = &flags, .buffer = buffer};
         const VkDeviceMemory memory =
            gpu.Allocate(requirements, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, allocate, has_flags ? &dedicated : nullptr);
         Check(vkBindBufferMemory(gpu.device, buffer, memory, 0), "vkBindBufferMemory");
         void* data = nullptr;
         Check(vkMapMemory(gpu.device, memory, 0, VK_WHOLE_SIZE, 0, &data), "vkMapMemory");
         memset(data, 0, sizeof(WRITTEN));

         const VkBufferDeviceAddressInfoEXT address_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO_EXT, .buffer = buffer};
         const VkDeviceAddress address = get_device_address(gpu.device, &address_info);
         if (address == 0 || get_instance_address(gpu.device, &address_info) != address)
            Fail("vkGetBufferDeviceAddressEXT", (long long)address);
         gpu.Begin();
         vkCmdBindPipeline(gpu.commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
         vkCmdPushConstants(gpu.commands, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(address), &address);
         vkCmdDispatch(gpu.commands, 1, 1, 1);
         const VkMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
         vkCmdPipelineBarrier(gpu.commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
         gpu.Submit();
         if (*static_cast<const uint32_t*>(data) != WRITTEN)
            Fail("the shader didn't write through the address", *static_cast<const uint32_t*>(data));
         vkDestroyBuffer(gpu.device, buffer, nullptr);
         vkFreeMemory(gpu.device, memory, nullptr);
      }
      vkDestroyPipeline(gpu.device, pipeline, nullptr);
      vkDestroyShaderModule(gpu.device, shader, nullptr);
      printf("  buffer addresses work, functions from %s\n", way.name);
   }
   vkDestroyPipelineLayout(gpu.device, layout, nullptr);
}
} // namespace

int main(int argc, char** argv)
{
   if (argc < 4)
      Fail("usage: game|augmented|hooked|hooked-ext|hooked-ext-kept|hooked-amd <DLSS folder> <Luma's vulkan-1.dll or -> [validate] [Address.spv]", argc);
   const bool augmented = strcmp(argv[1], "augmented") == 0;
   const bool amd = strcmp(argv[1], "hooked-amd") == 0;
   const bool uses_addresses = strncmp(argv[1], "hooked-ext", 10) == 0;
   const bool keeps_extension = strcmp(argv[1], "hooked-ext-kept") == 0;
   if (uses_addresses && argc < 6)
      Fail("this mode needs validate and Address.spv", argc);
   const bool validate = argc > 4 && strcmp(argv[4], "validate") == 0;
   const std::string dlss_folder_utf8 = argv[2];
   const std::wstring dlss_folder(dlss_folder_utf8.begin(), dlss_folder_utf8.end());
   wchar_t temp[MAX_PATH] = {};
   GetTempPathW(MAX_PATH, temp);

   if (strncmp(argv[1], "hooked", 6) == 0 && !LoadLibraryA(argv[3]))
      Fail("Luma's vulkan-1.dll", GetLastError());
   const HMODULE vulkan = LoadLibraryW(L"vulkan-1.dll");
   if (!vulkan)
      Fail("vulkan-1.dll", GetLastError());
   vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(vulkan, "vkGetInstanceProcAddr"));
#define LOAD_GLOBAL(name) name = reinterpret_cast<PFN_##name>(vkGetInstanceProcAddr(nullptr, #name));
   VK_GLOBAL_FUNCTIONS(LOAD_GLOBAL)

   const wchar_t* paths[] = {dlss_folder.c_str()};
   const NVSDK_NGX_FeatureCommonInfo common = {.PathListInfo = {paths, 1}};
   NVSDK_NGX_FeatureDiscoveryInfo discovery = {.SDKVersion = NVSDK_NGX_Version_API, .FeatureID = NVSDK_NGX_Feature_SuperSampling};
   discovery.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id;
   discovery.Identifier.v.ProjectDesc = {PROJECT_ID, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0"};
   discovery.ApplicationDataPath = temp;
   discovery.FeatureInfo = &common;

   // The game's instance
   uint32_t api_version = VK_API_VERSION_1_0;
   std::vector<const char*> instance_extensions = {VK_KHR_SURFACE_EXTENSION_NAME, "VK_KHR_win32_surface"};
   if (uses_addresses)
      api_version = VK_API_VERSION_1_1; // The extension needs it
   if (augmented)
   {
      api_version = VK_API_VERSION_1_3;
      uint32_t count = 0;
      VkExtensionProperties* properties = nullptr;
      CheckNgx(NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements(&discovery, &count, &properties), "instance extension requirements");
      Append(instance_extensions, properties, count, "instance");
   }
   std::vector<const char*> layers;
   if (validate)
   {
      layers.push_back("VK_LAYER_KHRONOS_validation");
      if (!Contains(instance_extensions, VK_EXT_DEBUG_UTILS_EXTENSION_NAME))
         instance_extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
   }
   const VkDebugUtilsMessengerCreateInfoEXT messenger = {.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
      .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
      .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT,
      .pfnUserCallback = &OnMessage};
   const VkApplicationInfo application = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "DOOM", .apiVersion = api_version};
   const VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pNext = validate ? &messenger : nullptr,
      .pApplicationInfo = &application,
      .enabledLayerCount = uint32_t(layers.size()),
      .ppEnabledLayerNames = layers.data(),
      .enabledExtensionCount = uint32_t(instance_extensions.size()),
      .ppEnabledExtensionNames = instance_extensions.data()};
   VkInstance instance = VK_NULL_HANDLE;
   Check(vkCreateInstance(&instance_info, nullptr, &instance), "vkCreateInstance");
#define LOAD_INSTANCE(name) name = reinterpret_cast<PFN_##name>(vkGetInstanceProcAddr(instance, #name));
   VK_INSTANCE_FUNCTIONS(LOAD_INSTANCE)
   if (validate)
   {
      const auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
      VkDebugUtilsMessengerEXT handle = VK_NULL_HANDLE;
      Check(create(instance, &messenger, nullptr, &handle), "vkCreateDebugUtilsMessengerEXT");
   }

   Gpu gpu;
   uint32_t gpu_count = 8;
   VkPhysicalDevice gpus[8] = {};
   vkEnumeratePhysicalDevices(instance, &gpu_count, gpus);
   for (uint32_t i = 0; i < gpu_count; i++)
   {
      VkPhysicalDeviceProperties properties = {};
      vkGetPhysicalDeviceProperties(gpus[i], &properties);
      printf("  gpu %s, Vulkan %u.%u.%u\n", properties.deviceName, VK_API_VERSION_MAJOR(properties.apiVersion), VK_API_VERSION_MINOR(properties.apiVersion),
         VK_API_VERSION_PATCH(properties.apiVersion));
      if (properties.vendorID == (amd ? 0x1002u : 0x10DEu))
         gpu.physical_device = gpus[i];
   }
   if (!gpu.physical_device)
      Fail("the gpu of this mode isn't here", gpu_count);

   // The game's device
   std::vector<const char*> device_extensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
   if (!amd)
      device_extensions.push_back(VK_NV_DEDICATED_ALLOCATION_EXTENSION_NAME);
   VkPhysicalDeviceBufferDeviceAddressFeatures address = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES, .bufferDeviceAddress = VK_TRUE};
   VkPhysicalDeviceBufferDeviceAddressFeaturesEXT address_ext = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES_EXT, .bufferDeviceAddress = VK_TRUE};
   const void* device_next = nullptr;
   if (uses_addresses)
   {
      device_extensions.push_back(VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
      device_next = &address_ext;
      address_ext.bufferDeviceAddressCaptureReplay = keeps_extension;
   }
   if (augmented)
   {
      NVSDK_NGX_FeatureRequirement requirement = {};
      const NVSDK_NGX_Result result = NVSDK_NGX_VULKAN_GetFeatureRequirements(instance, gpu.physical_device, &discovery, &requirement);
      printf("  feature requirements 0x%08X, unsupported flags %d, minimum OS %s\n", uint32_t(result), int(requirement.FeatureSupported), requirement.MinOSVersion);
      uint32_t count = 0;
      VkExtensionProperties* properties = nullptr;
      CheckNgx(NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements(instance, gpu.physical_device, &discovery, &count, &properties), "device extension requirements");
      Append(device_extensions, properties, count, "device");
      // The two extensions exclude each other's feature structure
      if (Contains(device_extensions, VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME))
         device_next = &address_ext;
      else
         device_next = &address;
   }
   uint32_t family_count = 16;
   VkQueueFamilyProperties families[16] = {};
   vkGetPhysicalDeviceQueueFamilyProperties(gpu.physical_device, &family_count, families);
   uint32_t family = 0;
   while (family < family_count && (families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0)
      family++;
   const float priority = 1.f;
   const VkDeviceQueueCreateInfo queue_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
   const VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = device_next,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queue_info,
      .enabledExtensionCount = uint32_t(device_extensions.size()),
      .ppEnabledExtensionNames = device_extensions.data()};
   Check(vkCreateDevice(gpu.physical_device, &device_info, nullptr, &gpu.device), "vkCreateDevice");
#define LOAD_DEVICE(name) name = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(gpu.device, #name));
   VK_DEVICE_FUNCTIONS(LOAD_DEVICE)
   vkGetDeviceQueue(gpu.device, family, 0, &gpu.queue);
   const VkCommandPoolCreateInfo pool_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family};
   VkCommandPool pool = VK_NULL_HANDLE;
   Check(vkCreateCommandPool(gpu.device, &pool_info, nullptr, &pool), "vkCreateCommandPool");
   const VkCommandBufferAllocateInfo commands_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   Check(vkAllocateCommandBuffers(gpu.device, &commands_info, &gpu.commands), "vkAllocateCommandBuffers");
   if (uses_addresses)
      CheckAddresses(gpu, instance, vulkan, argv[5]);
   if (amd || keeps_extension)
   {
      vkDestroyCommandPool(gpu.device, pool, nullptr);
      vkDestroyDevice(gpu.device, nullptr);
      if (validate)
         printf("  %d validation errors\n", validation_errors);
      if (validation_errors != 0)
         Fail("validation", validation_errors);
      printf("PASSED\n");
      fflush(stdout);
      ExitProcess(0);
   }

   CheckNgx(NVSDK_NGX_VULKAN_Init_with_ProjectID(PROJECT_ID, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", temp, instance, gpu.physical_device, gpu.device, vkGetInstanceProcAddr,
               vkGetDeviceProcAddr, &common),
      "NGX init");
   NVSDK_NGX_Parameter* capabilities = nullptr;
   CheckNgx(NVSDK_NGX_VULKAN_GetCapabilityParameters(&capabilities), "NGX capabilities");
   int available = 0, init_result = 0;
   capabilities->Get(NVSDK_NGX_EParameter_SuperSampling_Available, &available);
   capabilities->Get(NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &init_result);
   printf("  DLSS available %d, init result 0x%08X\n", available, uint32_t(init_result));
   if (!available)
      Fail("DLSS isn't available on this device", init_result);

   Image color = gpu.CreateImage(RENDER_WIDTH, RENDER_HEIGHT, COLOR_FORMAT, 0);
   Image depth = gpu.CreateImage(RENDER_WIDTH, RENDER_HEIGHT, VK_FORMAT_R32_SFLOAT, 0);
   Image motion = gpu.CreateImage(RENDER_WIDTH, RENDER_HEIGHT, VK_FORMAT_R16G16_SFLOAT, 0);
   Image exposure = gpu.CreateImage(1, 1, VK_FORMAT_R32_SFLOAT, 0);
   Image output = gpu.CreateImage(OUTPUT_WIDTH, OUTPUT_HEIGHT, COLOR_FORMAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   const Buffer upload = gpu.CreateBuffer(VkDeviceSize(RENDER_WIDTH) * RENDER_HEIGHT * 8, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
   const Buffer readback = gpu.CreateBuffer(VkDeviceSize(OUTPUT_WIDTH) * OUTPUT_HEIGHT * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT);

   NVSDK_NGX_Parameter* parameters = nullptr;
   CheckNgx(NVSDK_NGX_VULKAN_AllocateParameters(&parameters), "NGX parameters");
   NVSDK_NGX_DLSS_Create_Params create = {};
   create.Feature = {RENDER_WIDTH, RENDER_HEIGHT, OUTPUT_WIDTH, OUTPUT_HEIGHT, NVSDK_NGX_PerfQuality_Value_MaxPerf};
   create.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
   NVSDK_NGX_Handle* feature = nullptr;
   gpu.Begin();
   CheckNgx(NGX_VULKAN_CREATE_DLSS_EXT1(gpu.device, gpu.commands, 1, 1, &feature, parameters, &create), "DLSS create");
   gpu.Submit();
   printf("  DLSS feature created\n");

   for (int frame = 0; frame < FRAMES; frame++)
   {
      const float jitter_x = Halton(frame % 32 + 1, 2) - 0.5f, jitter_y = Halton(frame % 32 + 1, 3) - 0.5f;
      auto* texels = static_cast<DirectX::PackedVector::HALF*>(upload.data);
      for (uint32_t y = 0; y < RENDER_HEIGHT; y++)
         for (uint32_t x = 0; x < RENDER_WIDTH; x++, texels += 4)
         {
            float scene[3];
            GetScene((float(x) + 0.5f + jitter_x) / RENDER_WIDTH, (float(y) + 0.5f + jitter_y) / RENDER_HEIGHT, scene);
            for (int c = 0; c < 3; c++)
               texels[c] = DirectX::PackedVector::XMConvertFloatToHalf(scene[c]);
            texels[3] = DirectX::PackedVector::XMConvertFloatToHalf(1.f);
         }
      gpu.Begin();
      gpu.Transition(color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      const VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {RENDER_WIDTH, RENDER_HEIGHT, 1}};
      vkCmdCopyBufferToImage(gpu.commands, upload.buffer, color.image, color.layout, 1, &copy);
      gpu.Clear(depth, 0.5f, 0.f, 0.f);
      gpu.Clear(motion, 0.f, 0.f, 0.f);
      gpu.Clear(exposure, 1.f, 0.f, 0.f);
      if (frame == 0)
         gpu.Clear(output, 50.f, 0.f, 50.f); // What a DLSS that never writes would leave
      for (Image* input : {&color, &depth, &motion, &exposure})
         gpu.Transition(*input, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      gpu.Transition(output, VK_IMAGE_LAYOUT_GENERAL);

      const auto resource = [](const Image& image, bool write) {
         return NVSDK_NGX_Create_ImageView_Resource_VK(image.view, image.image, COLOR_RANGE, image.format, image.width, image.height, write);
      };
      NVSDK_NGX_Resource_VK color_resource = resource(color, false), depth_resource = resource(depth, false), motion_resource = resource(motion, false),
                            exposure_resource = resource(exposure, false), output_resource = resource(output, true);
      NVSDK_NGX_VK_DLSS_Eval_Params eval = {};
      eval.Feature.pInColor = &color_resource;
      eval.Feature.pInOutput = &output_resource;
      eval.pInDepth = &depth_resource;
      eval.pInMotionVectors = &motion_resource;
      eval.pInExposureTexture = &exposure_resource;
      // The sample moved by +jitter, so the image moved by -jitter
      eval.InJitterOffsetX = jitter_x;
      eval.InJitterOffsetY = jitter_y;
      eval.InRenderSubrectDimensions = {RENDER_WIDTH, RENDER_HEIGHT};
      eval.InReset = frame == 0;
      eval.InMVScaleX = eval.InMVScaleY = 1.f;
      eval.InPreExposure = eval.InExposureScale = 1.f;
      CheckNgx(NGX_VULKAN_EVALUATE_DLSS_EXT(gpu.commands, feature, parameters, &eval), "DLSS evaluate");
      gpu.Submit();
   }

   gpu.Begin();
   gpu.Transition(output, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   const VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {OUTPUT_WIDTH, OUTPUT_HEIGHT, 1}};
   vkCmdCopyImageToBuffer(gpu.commands, output.image, output.layout, readback.buffer, 1, &copy);
   gpu.Submit();

   const auto* texels = static_cast<const DirectX::PackedVector::HALF*>(readback.data);
   double error = 0.0, reference = 0.0;
   int invalid = 0;
   for (uint32_t y = 0; y < OUTPUT_HEIGHT; y++)
      for (uint32_t x = 0; x < OUTPUT_WIDTH; x++, texels += 4)
      {
         float scene[3];
         GetScene((float(x) + 0.5f) / OUTPUT_WIDTH, (float(y) + 0.5f) / OUTPUT_HEIGHT, scene);
         for (int c = 0; c < 3; c++)
         {
            const float value = DirectX::PackedVector::XMConvertHalfToFloat(texels[c]);
            if (!std::isfinite(value))
            {
               invalid++;
               continue;
            }
            error += std::abs(value - scene[c]);
            reference += scene[c];
         }
      }
   const double relative_error = error / reference;
   printf("  %d frames, error against the full resolution scene %.2f%%, %d invalid values\n", FRAMES, relative_error * 100.0, invalid);

   vkDeviceWaitIdle(gpu.device);
   NVSDK_NGX_VULKAN_ReleaseFeature(feature);
   NVSDK_NGX_VULKAN_DestroyParameters(parameters);
   NVSDK_NGX_VULKAN_DestroyParameters(capabilities);
   NVSDK_NGX_VULKAN_Shutdown1(gpu.device);
   if (validate)
      printf("  %d validation errors\n", validation_errors);
   if (invalid != 0 || relative_error > 0.03)
      Fail("the output isn't the scene", invalid);
   printf("PASSED\n");
   fflush(stdout);
   ExitProcess(0); // The objects go with the process
}
