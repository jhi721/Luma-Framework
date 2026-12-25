// An amd_fidelityfx_upscaler_vk.dll for FirstUseTest.cpp: has a version of FSR 3 and one of FSR 4, and makes contexts that only call the test

#include <Windows.h>

#include "../../../../Source/External/FidelityFX/ffx_api/ffx_api.h"
#include "../../../../Source/External/FidelityFX/ffx_api/ffx_upscale.h"

namespace {
bool (*execute)(void*, void*, bool) = nullptr;
} // namespace

#pragma comment(linker, "/export:ffxCreateContext /export:ffxDestroyContext /export:ffxConfigure /export:ffxQuery /export:ffxDispatch /export:TestSetExecute")

extern "C"
{
   // As FakeXess.cpp's
   void TestSetExecute(bool (*function)(void*, void*, bool))
   {
      execute = function;
   }

   ffxReturnCode_t ffxCreateContext(ffxContext* context, ffxCreateContextDescHeader*, const ffxAllocationCallbacks*)
   {
      *context = new int;
      return FFX_API_RETURN_OK;
   }

   ffxReturnCode_t ffxDestroyContext(ffxContext* context, const ffxAllocationCallbacks*)
   {
      *context = nullptr;
      return FFX_API_RETURN_OK;
   }

   ffxReturnCode_t ffxConfigure(ffxContext*, const ffxConfigureDescHeader*)
   {
      return FFX_API_RETURN_OK;
   }

   ffxReturnCode_t ffxQuery(ffxContext*, ffxQueryDescHeader* desc)
   {
      if (desc->type != FFX_API_QUERY_DESC_TYPE_GET_VERSIONS)
         return FFX_API_RETURN_OK;
      auto& versions = *reinterpret_cast<ffxQueryDescGetVersions*>(desc);
      *versions.outputCount = 2;
      for (int i = 0; i < 2 && versions.versionNames; i++)
      {
         versions.versionIds[i] = i;
         versions.versionNames[i] = i == 0 ? "3.1.5" : "4.0.2";
      }
      return FFX_API_RETURN_OK;
   }

   ffxReturnCode_t ffxDispatch(ffxContext* context, const ffxDispatchDescHeader* desc)
   {
      const auto& upscale = *reinterpret_cast<const ffxDispatchDescUpscale*>(desc);
      return execute(*context, upscale.commandList, upscale.reset) ? FFX_API_RETURN_OK : FFX_API_RETURN_ERROR_RUNTIME_ERROR;
   }
}
