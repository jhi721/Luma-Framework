// FSR's library, whose contexts for an output 1280 wide always fail as for want of memory, or with LUMA_TEST_REFUSING=execution all its draws,
// as for an error of the driver. The real one is next to it (Run.py).

#include <Windows.h>

#include "../../../../Source/External/FidelityFX/ffx_api/ffx_api.h"
#include "../../../../Source/External/FidelityFX/ffx_api/ffx_upscale.h"

namespace {
int refusals = 0;

bool RefusesExecution()
{
   char mode[16] = {};
   static const bool refuses = GetEnvironmentVariableA("LUMA_TEST_REFUSING", mode, sizeof(mode)) && strcmp(mode, "execution") == 0;
   return refuses;
}

template <typename Function>
Function GetReal(Function, const char* name)
{
   static const HMODULE real = [] {
      wchar_t path[MAX_PATH] = {};
      HMODULE own = nullptr;
      GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<const wchar_t*>(&refusals), &own);
      GetModuleFileNameW(own, path, MAX_PATH);
      wcscpy_s(wcsrchr(path, L'\\') + 1, 16, L"real.dll");
      return LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
   }();
   return reinterpret_cast<Function>(GetProcAddress(real, name));
}

#define REAL(name) GetReal(&name, #name)
} // namespace

#pragma comment(linker, "/export:ffxCreateContext /export:ffxDestroyContext /export:ffxConfigure /export:ffxQuery /export:ffxDispatch /export:TestGetRefusals")

extern "C"
{
   int TestGetRefusals()
   {
      return refusals;
   }

   ffxReturnCode_t ffxCreateContext(ffxContext* context, ffxCreateContextDescHeader* desc, const ffxAllocationCallbacks* memory)
   {
      if (!RefusesExecution() && desc->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE && reinterpret_cast<const ffxCreateContextDescUpscale*>(desc)->maxUpscaleSize.width == 1280)
      {
         refusals++;
         return FFX_API_RETURN_ERROR_MEMORY;
      }
      return REAL(ffxCreateContext)(context, desc, memory);
   }

   ffxReturnCode_t ffxDestroyContext(ffxContext* context, const ffxAllocationCallbacks* memory)
   {
      return REAL(ffxDestroyContext)(context, memory);
   }

   ffxReturnCode_t ffxConfigure(ffxContext* context, const ffxConfigureDescHeader* desc)
   {
      return REAL(ffxConfigure)(context, desc);
   }

   ffxReturnCode_t ffxQuery(ffxContext* context, ffxQueryDescHeader* desc)
   {
      return REAL(ffxQuery)(context, desc);
   }

   ffxReturnCode_t ffxDispatch(ffxContext* context, const ffxDispatchDescHeader* desc)
   {
      if (RefusesExecution())
      {
         refusals++;
         return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
      }
      return REAL(ffxDispatch)(context, desc);
   }
}
