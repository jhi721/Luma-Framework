#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "FidelityFX/Fsr4Models.hpp"

namespace Luma::Compatibility::FidelityFX::Spoofing::Vulkan {
struct Fsr4Choice
{
   uint32_t spoofed_models = 0; // Those the library is made to offer, by Fsr4ModelBit. None leaves the card to its own check.
   bool auto_selectable = false; // Whether the Auto upscaler may take FSR 4

   bool operator==(const Fsr4Choice&) const = default;
};

// As in D3D: the overrides first (a Steam Deck is AMD's too), then INT8 for every other vendor's card
constexpr Fsr4Choice ChooseFsr4(uint32_t vendor_id, uint32_t device_id, std::string_view name)
{
   const bool is_amd = vendor_id == ::FidelityFX::VENDOR_AMD;
   const uint32_t overrides = ::FidelityFX::GetFsr4ModelOverrides(vendor_id, device_id, std::wstring(name.begin(), name.end()));
   return {overrides != 0 || is_amd ? overrides : ::FidelityFX::Fsr4ModelBit(::FidelityFX::Fsr4Model::Int8), is_amd};
}

// As in D3D, the card's first model for Auto and for one that it doesn't have. Auto when it has none.
constexpr ::FidelityFX::Fsr4Model ResolveFsr4Model(uint32_t models, ::FidelityFX::Fsr4Model model)
{
   using enum ::FidelityFX::Fsr4Model;
   if (model != Auto && ::FidelityFX::SupportsFsr4Model(models, model))
      return model;
   for (const ::FidelityFX::Fsr4Model first : {Int8, Int8Rdna2, Int8Lite})
   {
      if (::FidelityFX::SupportsFsr4Model(models, first))
         return first;
   }
   return Auto;
}

// For a Scope around the calls of the Vulkan library: it knows the card by vkGetPhysicalDeviceProperties2 and the kernel driver, and offers FSR 4
// by the family. Nothing else of the card is pretended: its features and limits are the real ones. False when that can't be hooked.
bool Init();
} // namespace Luma::Compatibility::FidelityFX::Spoofing::Vulkan
