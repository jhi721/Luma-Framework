#include "Compatibility/CompatibilityInternal.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <string_view>
#include <utility>

#include "../../../../Source/External/FidelityFX/ffx_api/ffx_upscale.h"

#include "Compatibility/FidelityFXInternal.hpp"
#include "Compatibility/ModuleHooks.hpp"
#include "Compatibility/Vulkan/VulkanCompatibility.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanFfxFormat.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace Compatibility {
namespace FidelityFX {
bool UseUpgrade(FfxApiResource& resource, void* command_list, bool vulkan)
{
   if (!resource.resource)
      return false;
   if (vulkan)
   {
      if (resource.description.type == FFX_API_RESOURCE_TYPE_BUFFER)
         return false;
      const FfxApiSurfaceFormat real = Effects::SR::Vulkan::FfxFsr::GetFormat(Vulkan::FindRealFormat(command_list, Vulkan::ToImage(resource.resource)));
      if (real == FFX_API_SURFACE_FORMAT_UNKNOWN || resource.description.format == uint32_t(real))
         return false;
      resource.description.format = real;
      return true;
   }
   void* mirror = ShouldMirrorResources() ? D3D12::FindMirrorResource(resource.resource) : nullptr;
   if (!mirror || mirror == resource.resource)
      return false;
   resource.resource = mirror;
   return true;
}

namespace {
// The dlls that have the API. A Vulkan game can have AMD's loader, SDK 1.1's one library, or the providers without the loader.
constexpr std::array<std::wstring_view, 5> DLLS = {
   L"amd_fidelityfx_loader_dx12.dll",
   L"amd_fidelityfx_loader_vk.dll",
   L"amd_fidelityfx_vk.dll",
   L"amd_fidelityfx_upscaler_vk.dll",
   L"amd_fidelityfx_framegeneration_vk.dll",
};
constexpr size_t VULKAN_LOADER = 1;
constexpr size_t FIRST_VULKAN_PROVIDER = 3;

std::array<std::atomic<bool>, DLLS.size()> hooked;

template <size_t INDEX>
struct Library
{
   static constexpr bool VULKAN = INDEX != 0;
   inline static PfnFfxCreateContext create_context = nullptr;
   inline static PfnFfxConfigure configure = nullptr;
   inline static PfnFfxDispatch dispatch = nullptr;

   static ffxReturnCode_t CreateContext(ffxContext* context, ffxApiHeader* desc, const ffxAllocationCallbacks* mem_cb)
   {
      if (Hooks::Scope::IsActive() || !desc)
         return create_context(context, desc, mem_cb);

      if (desc->type != FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE)
      {
         const bool fg = IsFrameGenerationCreate(*desc);
         const auto result = create_context(context, desc, mem_cb);
         if (fg && result == FFX_API_RETURN_OK && context && *context)
            RecordNativeFgActive("FSR FG (ffx_api)");
         return result;
      }

      auto& upscale = *reinterpret_cast<ffxCreateContextDescUpscale*>(desc);
      const uint32_t flags = upscale.flags;
      if (const auto hdr = GetForceHdr())
         upscale.flags = *hdr ? flags | FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE : flags & ~FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
      if (const auto exposure = GetForceAutoExposure())
         upscale.flags = *exposure ? upscale.flags | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE : upscale.flags & ~FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
      const bool changed_hdr = ((flags ^ upscale.flags) & FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE) != 0;
      const auto result = create_context(context, desc, mem_cb);
      upscale.flags = flags;
      if (changed_hdr && result == FFX_API_RETURN_OK)
         RecordHdrOverride();
      return result;
   }

   static ffxReturnCode_t Configure(ffxContext* context, const ffxApiHeader* desc)
   {
      if (Hooks::Scope::IsActive() || !desc)
         return configure(context, desc);
      return ConfigureFrameGeneration(context, desc, configure, VULKAN);
   }

   static ffxReturnCode_t Dispatch(ffxContext* context, const ffxApiHeader* desc)
   {
      if (Hooks::Scope::IsActive() || !desc)
         return dispatch(context, desc);
      if (desc->type != FFX_API_DISPATCH_DESC_TYPE_UPSCALE)
         return DispatchFrameGeneration(context, desc, dispatch, VULKAN);

      RecordSrCall();
      const auto exposure = GetForcePreExposure();
      auto local = *reinterpret_cast<const ffxDispatchDescUpscale*>(desc);
      uint32_t changed = 0;
      for (auto* input : {&local.color, &local.depth, &local.motionVectors, &local.exposure, &local.reactive, &local.transparencyAndComposition, &local.output})
         changed += UseUpgrade(*input, local.commandList, VULKAN);
      if (changed)
         RecordMirroredResource(changed);
      if (exposure)
         local.preExposure = *exposure;
      return dispatch(context, changed || exposure ? &local.header : desc);
   }

   static void Hook(void* base)
   {
      ModuleHooks hooks(base);
      hooks.Add("ffxCreateContext", &CreateContext, create_context);
      hooks.Add("ffxConfigure", &Configure, configure);
      hooks.Add("ffxDispatch", &Dispatch, dispatch);
      if (const size_t declared = hooks.Declare())
      {
         MarkFfxHooked();
         Log::Info("Compatibility: declared {} FidelityFX exports in {}", declared, Utils::Strings::ToUtf8(DLLS[INDEX]));
      }
   }
};
} // namespace

void OnModuleLoaded(std::wstring_view name, void* base)
{
   if (!base || Hooks::Scope::IsActive())
      return;
   const auto found = std::ranges::find_if(DLLS, [&](std::wstring_view dll) { return Utils::Strings::EqualsIgnoreCase(name, dll); });
   if (found == DLLS.end())
      return;
   const size_t index = size_t(found - DLLS.begin());
   // The loader's calls reach the providers' exports: once is enough
   if (index >= FIRST_VULKAN_PROVIDER && hooked[VULKAN_LOADER].load(std::memory_order_acquire))
      return;
   if (hooked[index].exchange(true, std::memory_order_acq_rel))
      return;
   [&]<size_t... INDICES>(std::index_sequence<INDICES...>) {
      ((INDICES == index ? Library<INDICES>::Hook(base) : void()), ...);
   }(std::make_index_sequence<DLLS.size()>());
}
} // namespace FidelityFX
} // namespace Compatibility
} // namespace Luma
