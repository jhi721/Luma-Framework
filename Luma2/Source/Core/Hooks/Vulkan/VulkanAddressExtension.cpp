#include "Hooks/Vulkan/VulkanAddressExtension.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <span>
#include <utility>

#include "Handlers/Vulkan/VulkanFeatureHandlers.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"
#include "Hooks/Vulkan/VulkanRequirements.hpp"
#include "Log/Log.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
namespace {
// Of what can extend VkMemoryAllocateInfo on Windows, 0 for others
size_t GetMemoryStructureSize(VkStructureType type)
{
   switch (type)
   {
   case VK_STRUCTURE_TYPE_DEDICATED_ALLOCATION_MEMORY_ALLOCATE_INFO_NV: return sizeof(VkDedicatedAllocationMemoryAllocateInfoNV);
   case VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO: return sizeof(VkExportMemoryAllocateInfo);
   case VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO_NV: return sizeof(VkExportMemoryAllocateInfoNV);
   case VK_STRUCTURE_TYPE_EXPORT_MEMORY_WIN32_HANDLE_INFO_KHR: return sizeof(VkExportMemoryWin32HandleInfoKHR);
   case VK_STRUCTURE_TYPE_EXPORT_MEMORY_WIN32_HANDLE_INFO_NV: return sizeof(VkExportMemoryWin32HandleInfoNV);
   case VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT: return sizeof(VkImportMemoryHostPointerInfoEXT);
   case VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR: return sizeof(VkImportMemoryWin32HandleInfoKHR);
   case VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_NV: return sizeof(VkImportMemoryWin32HandleInfoNV);
   case VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO: return sizeof(VkMemoryDedicatedAllocateInfo);
   case VK_STRUCTURE_TYPE_MEMORY_OPAQUE_CAPTURE_ADDRESS_ALLOCATE_INFO: return sizeof(VkMemoryOpaqueCaptureAddressAllocateInfo);
   case VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT: return sizeof(VkMemoryPriorityAllocateInfoEXT);
   default: return 0;
   }
}

// The code with SPV_KHR_physical_storage_buffer in place of SPV_EXT_physical_storage_buffer, empty when it doesn't name that one.
// The two have the same capability, storage class and decorations, by the same numbers.
std::vector<uint32_t> RenameShaderExtension(std::span<const uint32_t> code)
{
   constexpr uint32_t MAGIC = 0x07230203;
   constexpr size_t HEADER_WORDS = 5;
   constexpr uint32_t OP_EXTENSION = 10, OP_MEMORY_MODEL = 14; // The extensions come before the memory model, which every module has
   constexpr char EXT_NAME[] = "SPV_EXT_physical_storage_buffer", KHR_NAME[] = "SPV_KHR_physical_storage_buffer";
   static_assert(sizeof(EXT_NAME) == sizeof(KHR_NAME) && sizeof(EXT_NAME) % sizeof(uint32_t) == 0);
   if (code.size() < HEADER_WORDS || code[0] != MAGIC)
      return {};
   for (size_t i = HEADER_WORDS; i < code.size();)
   {
      const uint32_t operation = code[i] & 0xFFFF;
      const size_t words = code[i] >> 16;
      if (operation == OP_MEMORY_MODEL || words == 0 || words > code.size() - i)
         break;
      if (operation == OP_EXTENSION && words == 1 + sizeof(EXT_NAME) / sizeof(uint32_t) && std::memcmp(&code[i + 1], EXT_NAME, sizeof(EXT_NAME)) == 0)
      {
         std::vector<uint32_t> renamed(code.begin(), code.end());
         std::memcpy(&renamed[i + 1], KHR_NAME, sizeof(KHR_NAME));
         return renamed;
      }
      i += words;
   }
   return {};
}

const VkShaderModuleCreateInfo* FindInlineCode(const VkPipelineShaderStageCreateInfo& stage)
{
   return stage.module == VK_NULL_HANDLE ? Utils::Vulkan::FindInChain<VkShaderModuleCreateInfo>(stage.pNext, VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) : nullptr;
}

void ReportKeptCode()
{
   static std::atomic<bool> reported = false;
   if (!reported.exchange(true))
      Log::Warning("Vulkan: a pipeline has its code where Luma can't change it, and it names SPV_EXT_physical_storage_buffer, which the device has as SPV_KHR_physical_storage_buffer");
}

VkResult VKAPI_CALL CreateRenamedShaderModule(VkDevice device, const VkShaderModuleCreateInfo* info, const VkAllocationCallbacks* allocator, VkShaderModule* module)
{
   const DeviceDispatch* const dispatch = FindDeviceCached(device);
   if (!dispatch)
      return VK_ERROR_DEVICE_LOST;
   const std::vector<uint32_t> code = RenameShaderExtension({info->pCode, info->codeSize / sizeof(uint32_t)});
   if (code.empty())
      return dispatch->create_shader_module(device, info, allocator, module);
   VkShaderModuleCreateInfo renamed = *info;
   renamed.pCode = code.data();
   return dispatch->create_shader_module(device, &renamed, allocator, module);
}

// That of the module the driver gets
void VKAPI_CALL GetRenamedIdentifier(VkDevice device, const VkShaderModuleCreateInfo* info, VkShaderModuleIdentifierEXT* identifier)
{
   const DeviceDispatch* const dispatch = FindDeviceCached(device);
   if (!dispatch)
      return;
   const std::vector<uint32_t> code = RenameShaderExtension({info->pCode, info->codeSize / sizeof(uint32_t)});
   VkShaderModuleCreateInfo renamed = *info;
   if (!code.empty())
      renamed.pCode = code.data();
   dispatch->get_shader_module_identifier(device, &renamed, identifier);
}

VkResult VKAPI_CALL CreateRenamedShaders(VkDevice device, uint32_t count, const VkShaderCreateInfoEXT* infos, const VkAllocationCallbacks* allocator, VkShaderEXT* shaders)
{
   const DeviceDispatch* const dispatch = FindDeviceCached(device);
   if (!dispatch)
      return VK_ERROR_DEVICE_LOST;
   std::vector<VkShaderCreateInfoEXT> renamed(infos, infos + count);
   std::vector<std::vector<uint32_t>> codes(count);
   for (uint32_t i = 0; i < count; i++)
   {
      if (renamed[i].codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT)
         codes[i] = RenameShaderExtension({static_cast<const uint32_t*>(renamed[i].pCode), renamed[i].codeSize / sizeof(uint32_t)});
      if (!codes[i].empty())
         renamed[i].pCode = codes[i].data();
   }
   return dispatch->create_shaders(device, count, renamed.data(), allocator, shaders);
}
} // namespace

bool CanReplaceAddressExtension()
{
   return WantsUpscalerFeatures() || Handlers::Vulkan::ReportsLostDevice();
}

PFN_vkVoidFunction LookupAddressDetour(std::string_view name)
{
   if (name == "vkGetBufferDeviceAddressEXT")
      return reinterpret_cast<PFN_vkVoidFunction>(&DetourGetBufferDeviceAddress);
   if (name == "vkAllocateMemory")
      return reinterpret_cast<PFN_vkVoidFunction>(&DetourAllocateMemory);
   if (name == "vkCreateShaderModule")
      return reinterpret_cast<PFN_vkVoidFunction>(&DetourCreateShaderModule);
   return nullptr;
}

void RenameShaderExtensions(VkDevice device)
{
   const std::shared_ptr<DeviceDispatch> dispatch = FindDevice(device);
   if (!dispatch || !dispatch->creation.replaces_address_extension)
      return;
   dispatch->create_shader_module = std::exchange(dispatch->functions.CreateShaderModule, &CreateRenamedShaderModule);
   if (dispatch->functions.GetShaderModuleCreateInfoIdentifierEXT)
      dispatch->get_shader_module_identifier = std::exchange(dispatch->functions.GetShaderModuleCreateInfoIdentifierEXT, &GetRenamedIdentifier);
   if (dispatch->functions.CreateShadersEXT)
      dispatch->create_shaders = std::exchange(dispatch->functions.CreateShadersEXT, &CreateRenamedShaders);
}

bool RenameInlineCode(std::span<VkPipelineShaderStageCreateInfo> stages, Utils::Vulkan::Arena& arena)
{
   bool changed = false;
   for (VkPipelineShaderStageCreateInfo& stage : stages)
   {
      const VkShaderModuleCreateInfo* const info = FindInlineCode(stage);
      const std::vector<uint32_t> code = info ? RenameShaderExtension({info->pCode, info->codeSize / sizeof(uint32_t)}) : std::vector<uint32_t>();
      if (code.empty())
         continue;
      // The structures ahead of it would have to be copied, whatever they are
      if (stage.pNext != info)
      {
         ReportKeptCode();
         continue;
      }
      VkShaderModuleCreateInfo renamed = *info;
      renamed.pCode = arena.Copy(code.data(), code.size());
      stage.pNext = arena.Copy(&renamed, 1);
      changed = true;
   }
   return changed;
}

void ReportInlineCode(std::span<const VkPipelineShaderStageCreateInfo> stages)
{
   for (const VkPipelineShaderStageCreateInfo& stage : stages)
   {
      if (const VkShaderModuleCreateInfo* const info = FindInlineCode(stage); info && !RenameShaderExtension({info->pCode, info->codeSize / sizeof(uint32_t)}).empty())
         ReportKeptCode();
   }
}

AddressableMemory::AddressableMemory(const VkMemoryAllocateInfo& game) : info(game)
{
   const auto* const own = Utils::Vulkan::FindInChain<VkMemoryAllocateFlagsInfo>(game.pNext, VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO);
   if (!own)
   {
      flags.pNext = game.pNext;
      info.pNext = &flags;
      return;
   }
   if (own->flags & VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT)
      return;
   // A chain can't have two of them, and those ahead of the game's point to it
   const auto* const end = reinterpret_cast<const VkBaseInStructure*>(own);
   for (auto* structure = static_cast<const VkBaseInStructure*>(game.pNext); structure != end; structure = structure->pNext)
   {
      if (GetMemoryStructureSize(structure->sType) != 0)
         continue;
      static std::atomic<bool> reported = false;
      if (!reported.exchange(true))
         Log::Warning("Vulkan: the game's memory can't be made for buffers with an address, its flags are behind VkStructureType {}, which Luma doesn't know", int32_t(structure->sType));
      return;
   }
   flags = *own;
   flags.flags |= VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
   const void** next = &info.pNext;
   for (auto* structure = static_cast<const VkBaseInStructure*>(game.pNext); structure != end; structure = structure->pNext)
   {
      const size_t size = GetMemoryStructureSize(structure->sType);
      auto* const copy = reinterpret_cast<VkBaseInStructure*>(copies.emplace_back(std::make_unique<std::byte[]>(size)).get());
      std::memcpy(copy, structure, size);
      *next = copy;
      next = reinterpret_cast<const void**>(&copy->pNext);
   }
   *next = &flags;
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
