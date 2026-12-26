#pragma once

#include <optional>

#include "Display/D3D11/D3D12Interop.hpp"
#include "Effects/SuperResolution/SuperResolutionFallback.hpp"

namespace Luma::Effects::SR::D3D11 {
// After a step of the interop failed. None while its shader compiles, which isn't a failure.
inline std::optional<Refusal> GetInteropRefusal(const Display::D3D11::D3D12Interop::Context& interop)
{
   if (interop.poisoned)
      return Refusal{"the D3D12 device that it runs on is lost"}; // For as long as the game's device lives
   if (interop.waits_for_shader)
      return std::nullopt;
   return Refusal{"the game's images couldn't be shared with D3D12 (see Luma.log)", true};
}
} // namespace Luma::Effects::SR::D3D11
