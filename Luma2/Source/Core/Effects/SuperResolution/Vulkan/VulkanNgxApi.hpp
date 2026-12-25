#pragma once

#include "Hooks/Vulkan/VulkanDispatch.hpp"

#include "../../../../../../Source/External/NGX/nvsdk_ngx.h"

// The part of NGX's Vulkan API that Luma uses or hooks. The library in External\NGX has it, but not its headers (nvsdk_ngx_vk.h, nvsdk_ngx_defs_vk.h):
// these declarations are those of the same version, NVSDK_NGX_Version_API 0x15.
extern "C"
{
   enum NVSDK_NGX_Resource_VK_Type
   {
      NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW,
      NVSDK_NGX_RESOURCE_VK_TYPE_VK_BUFFER,
   };

   struct NVSDK_NGX_ImageViewInfo_VK
   {
      VkImageView ImageView;
      VkImage Image;
      VkImageSubresourceRange SubresourceRange;
      VkFormat Format;
      unsigned int Width;
      unsigned int Height;
   };

   struct NVSDK_NGX_BufferInfo_VK
   {
      VkBuffer Buffer;
      unsigned int SizeInBytes;
   };

   struct NVSDK_NGX_Resource_VK
   {
      union
      {
         NVSDK_NGX_ImageViewInfo_VK ImageViewInfo;
         NVSDK_NGX_BufferInfo_VK BufferInfo;
      } Resource;

      NVSDK_NGX_Resource_VK_Type Type;
      bool ReadWrite;
   };

   NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_Init_with_ProjectID(const char* InProjectId, NVSDK_NGX_EngineType InEngineType, const char* InEngineVersion,
      const wchar_t* InApplicationDataPath, VkInstance InInstance, VkPhysicalDevice InPD, VkDevice InDevice, PFN_vkGetInstanceProcAddr InGIPA,
      PFN_vkGetDeviceProcAddr InGDPA, const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo, NVSDK_NGX_Version InSDKVersion);
   NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_Shutdown1(VkDevice InDevice);
   NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_AllocateParameters(NVSDK_NGX_Parameter** OutParameters);
   NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_GetCapabilityParameters(NVSDK_NGX_Parameter** OutParameters);
   NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_DestroyParameters(NVSDK_NGX_Parameter* InParameters);
   NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_CreateFeature1(
      VkDevice InDevice, VkCommandBuffer InCmdList, NVSDK_NGX_Feature InFeatureID, NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle);
   NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_ReleaseFeature(NVSDK_NGX_Handle* InHandle);
   NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_EvaluateFeature_C(
      VkCommandBuffer InCmdList, const NVSDK_NGX_Handle* InFeatureHandle, const NVSDK_NGX_Parameter* InParameters, PFN_NVSDK_NGX_ProgressCallback_C InCallback);
}
