#include "GammaRamp.hpp"

#include "Hooks/HookManager.hpp"
#include "Hooks/HookScope.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>

#include <windows.h>

namespace GammaRamp {
#if DEVELOPMENT
uint32_t Swallowed = 0;
#endif

namespace {
using Ramp = WORD[3][256];

decltype(&SetDeviceGammaRamp) original_set_device_gamma_ramp = nullptr;
std::atomic<float> exponent = 1.f;

// The game's ramp is R = G = B, ramp[i] = trunc(255 * (i / 255)^g) << 8: its g, or 0 for any other ramp
float GetExponent(const Ramp& ramp)
{
   bool identity = true;
   for (int i = 0; i < 256; i++)
   {
      if (ramp[1][i] != ramp[0][i] || ramp[2][i] != ramp[0][i] || (ramp[0][i] & 0xFF) != 0)
         return 0.f;
      identity &= ramp[0][i] == i << 8;
   }
   if (identity)
      return 1.f;
   // Least squares of log(ramp) over log(i / 255), through the origin, over [16, 240] where the truncation is small, with the half step it
   // drops added back (g within 0.001 over the slider's range)
   double xy = 0.0;
   double xx = 0.0;
   for (int i = 16; i <= 240; i++)
   {
      const double x = std::log(i / 255.0);
      xy += x * std::log(((ramp[0][i] >> 8) + 0.5) / 255.0);
      xx += x * x;
   }
   return std::clamp(float(xy / xx), 0.25f, 4.f);
}

BOOL WINAPI Detour(HDC dc, LPVOID ramp)
{
   if (ramp && !Luma::Hooks::Scope::IsActive())
   {
      if (const float ramp_exponent = GetExponent(*static_cast<const Ramp*>(ramp)); ramp_exponent > 0.f)
      {
         exponent = ramp_exponent;
#if DEVELOPMENT
         Swallowed++;
#endif
         return TRUE;
      }
   }
   return original_set_device_gamma_ramp(dc, ramp);
}
} // namespace

void DeclareHook()
{
   const Luma::Hooks::Hook hooks[] = {Luma::Hooks::ExportHook(L"gdi32.dll", "SetDeviceGammaRamp", &Detour, original_set_device_gamma_ramp)};
   Luma::Hooks::Declare(hooks);
}

void ResetDesktop()
{
   if (!original_set_device_gamma_ramp)
      return;
   const HDC dc = GetDC(nullptr);
   Ramp ramp;
   for (int i = 0; i < 256; i++)
      ramp[0][i] = ramp[1][i] = ramp[2][i] = WORD(i * 257);
   original_set_device_gamma_ramp(dc, ramp);
   ReleaseDC(nullptr, dc);
}

void ResetLeftover()
{
   const HDC dc = GetDC(nullptr);
   Ramp ramp;
   const bool leftover = GetDeviceGammaRamp(dc, ramp) && GetExponent(ramp) > 0.f;
   ReleaseDC(nullptr, dc);
   if (leftover)
      ResetDesktop();
}

float GetGameExponent()
{
   return exponent;
}
} // namespace GammaRamp
