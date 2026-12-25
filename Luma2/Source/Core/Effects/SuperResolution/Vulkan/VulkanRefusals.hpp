#pragma once

#include <array>
#include <chrono>
#include <string>
#include <string_view>
#include <vector>

#include "Effects/SuperResolution/SuperResolutionModule.hpp"

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>

// What becomes of a provider that can't run what the game draws. It isn't asked for the same again every frame, nor given up until the restart.
namespace Luma::Effects::SR::Vulkan {
// Why a provider couldn't run a draw
struct Refusal
{
   std::string reason;
   bool lasting = false; // It can't take the draw's settings or images. Otherwise something failed, which may work later.
};

// What a provider can refuse a draw for
struct Request
{
   struct Input
   {
      VkFormat format = VK_FORMAT_UNDEFINED;
      VkImageType type = VK_IMAGE_TYPE_2D;
      VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
      VkImageUsageFlags usage = 0;
      Math::uint2 size;
      Math::uint2 mips_and_layers;
      bool has_layout = false;

      bool operator==(const Input&) const = default;
   };

   SettingsData settings; // Without those that only one provider has
   std::array<Input, INPUT_BINDINGS<int>.size()> inputs; // As they are for an image the game didn't give
   bool has_graphics = true; // The queue
   bool can_leave_pass = true;

   bool operator==(const Request&) const = default;
};

// Of one provider, on one device
class Refusals
{
public:
   using Time = std::chrono::steady_clock::time_point;
   // Before it's asked for the same again, doubled each time
   static constexpr std::chrono::seconds FIRST_DELAY{30};

   // At a draw. `another_runs`: a lasting refusal is only worth asking again when nothing else draws.
   bool CanAsk(const Request& request, Time now, bool another_runs);
   void Refuse(const Request& request, Refusal refusal, Time now);
   void Accept(const Request& request);

   // A draw of the frame isn't refused: the provider can run
   void Allow() { allowed = true; }

   // At the present, before the next frame's provider is chosen
   void EndFrame(Time now, bool another_runs);

   // Why it can't run what the game draws now, empty when it can
   std::string GetReason() const { return refused ? known.back().refusal.reason : std::string(); }

private:
   struct Known
   {
      Request request;
      Refusal refusal;
      std::chrono::seconds delay = FIRST_DELAY;
      Time retry;

      bool Holds(Time now, bool another_runs) const { return now < retry || (refusal.lasting && another_runs); }
   };

   std::vector<Known> known; // The one met last is at the back
   bool refused = false;
   bool allowed = false;
};
} // namespace Luma::Effects::SR::Vulkan
