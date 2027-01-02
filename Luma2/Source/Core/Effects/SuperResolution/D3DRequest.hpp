#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <utility>

#include <dxgiformat.h>

#include "Effects/SuperResolution/SuperResolutionFallback.hpp"

namespace Luma::Effects::SR::D3D {
// What a provider can refuse a draw for, on D3D11 and D3D12
struct Request
{
   struct Input
   {
      DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
      Math::uint2 size;
      Math::uint2 mips_and_layers;
      uint32_t samples = 0;
      uint32_t flags = 0; // D3D11_BIND_FLAG or D3D12_RESOURCE_FLAGS

      bool operator==(const Input&) const = default;
   };

   SettingsData settings; // Without those that only one provider has
   std::array<Input, INPUT_BINDINGS<int>.size()> inputs; // As they are for a texture the game didn't give
   uint32_t context_type = 0; // D3D11_DEVICE_CONTEXT_TYPE or D3D12_COMMAND_LIST_TYPE
   bool has_stream = false; // D3D12::SRBridge::CommandStream: without one the 64 bit helper refuses the list

   bool operator==(const Request&) const = default;
};

// None on a lost device: no provider can help, and the game makes another device
template <typename Device>
std::optional<Refusal> GetRefusal(Device* device, std::optional<Refusal> refusal)
{
   return refusal && FAILED(device->GetDeviceRemovedReason()) ? std::nullopt : std::move(refusal);
}
} // namespace Luma::Effects::SR::D3D
