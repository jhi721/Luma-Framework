#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>

#include "Common/Device.hpp"
#include "Hooks/HookFunctions.hpp"
#include "Resources/Resources.hpp"

namespace Luma {
namespace Resources {
namespace Samplers {
void SetOptions(const Options& options);
const Options& GetOptions();
void Register();
bool IsNeeded();
bool IsSwapping();
Hooks::D3D11::Functions GetD3D11Functions();

// Any thread: the device's offset (its super resolution's, or the Development custom one)
float GetLodBiasOffset(Device device);
// Any thread: changes with the device's offset and with the custom one
uint32_t GetGeneration(Device device);
// Presenting thread, at the device's present
void SetLodBiasOffset(Device device, float offset);
void DestroyDeviceState(Device device);
// For the dev tools: the offset of the device that presented last
float GetShownLodBiasOffset();

constexpr uint32_t FILTER_MIN_MAG_MIP_LINEAR = 0x15;
constexpr uint32_t FILTER_ANISOTROPIC = 0x55;
constexpr uint32_t FILTER_COMPARISON_ANISOTROPIC = 0xd5;

// Whether some offset gives it a mirror: it may have none at the current one
template <typename D3DSamplerDesc>
bool CanHaveMirror(const D3DSamplerDesc& desc)
{
   const Options& opts = GetOptions();
   const uint32_t filter = uint32_t(desc.Filter);
   if (opts.bias_only)
      return filter == FILTER_ANISOTROPIC && desc.MipLODBias == 0.f;
   return filter == FILTER_ANISOTROPIC || (opts.upgrade_comparison && filter == FILTER_COMPARISON_ANISOTROPIC) ||
      (opts.force_upgrade_linear && filter == FILTER_MIN_MAG_MIP_LINEAR);
}

template <typename D3DSamplerDesc>
std::optional<D3DSamplerDesc> GetMirrorDesc(const D3DSamplerDesc& desc, float offset)
{
   constexpr uint32_t MAX_ANISOTROPY = 16;
   constexpr float MIN_LOD_BIAS = -16.f;
   constexpr float MAX_LOD_BIAS = 15.99f;
   if (!CanHaveMirror(desc))
      return std::nullopt;
   D3DSamplerDesc mirror = desc;
   if (GetOptions().bias_only)
   {
      if (offset == 0.f)
         return std::nullopt;
      mirror.MipLODBias = std::clamp(offset, MIN_LOD_BIAS, MAX_LOD_BIAS);
      return mirror;
   }
   if (uint32_t(desc.Filter) == FILTER_MIN_MAG_MIP_LINEAR)
      mirror.Filter = decltype(desc.Filter)(FILTER_ANISOTROPIC);
   mirror.MaxAnisotropy = MAX_ANISOTROPY;
   mirror.MipLODBias = std::clamp(desc.MipLODBias + offset, MIN_LOD_BIAS, MAX_LOD_BIAS);
   const float difference = mirror.MipLODBias - desc.MipLODBias;
   mirror.MinLOD = std::max(desc.MinLOD + std::min(difference, 0.f), 0.f);
   if (mirror.Filter == desc.Filter && mirror.MaxAnisotropy == desc.MaxAnisotropy && mirror.MipLODBias == desc.MipLODBias && mirror.MinLOD == desc.MinLOD)
      return std::nullopt;
   return mirror;
}
} // namespace Samplers
} // namespace Resources
} // namespace Luma
