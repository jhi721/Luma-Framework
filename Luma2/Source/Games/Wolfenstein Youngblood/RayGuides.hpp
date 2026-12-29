#pragma once

#include <array>
#include <cstdint>
#include <mutex>
#include <string_view>

#include "Common/Math.hpp"

// Ray Reconstruction's guides between the composite, which draws them, and the passes before and at the TAA, which use them. The engine records the
// composite and the post process in jobs of two chains that it starts together (0x72DD20): either can be the first, in another order in each frame. The GPU always
// has the composite first.
namespace Youngblood {
using Luma::Math::uint2;

// Why a frame has none
enum class GuideRefusal : uint8_t
{
   None,
   // At the composite
   NoAlbedo,
   OldAlbedo,
   Constants,
   NoUpscaler,
   Sources,
   Textures,
   Dispatch,
   Composite,
   // At the TAA
   NotDrawn,
   Old,
   Size,
   Inactive,
   Count,
};

constexpr auto GUIDE_REFUSAL_NAMES = std::to_array<std::string_view>({"none", "no pass before the composite had the albedo", "the albedo is an older frame's", "the composite's constants can't be read",
   "no upscaler is expected", "an image that the composite reads is missing or has another size", "their textures can't be made", "they can't be drawn", "the composite can't be drawn without its blur",
   "the last composite drew none", "the last ones are an older frame's", "they have another size than the scene", "no traced composite in the last frames"});
static_assert(GUIDE_REFUSAL_NAMES.size() == size_t(GuideRefusal::Count));

// For the dev tools
constexpr auto GUIDE_REFUSAL_COUNTERS = std::to_array<std::string_view>({"", "sr.no_guides.no_albedo", "sr.no_guides.old_albedo", "sr.no_guides.constants", "sr.no_guides.no_upscaler", "sr.no_guides.sources", "sr.no_guides.textures",
   "sr.no_guides.dispatch", "sr.no_guides.composite", "sr.no_guides.not_drawn", "sr.no_guides.old", "sr.no_guides.size", "sr.no_guides.inactive"});
static_assert(GUIDE_REFUSAL_COUNTERS.size() == size_t(GuideRefusal::Count));

// What the last traced composite made of them
struct DrawnGuides
{
   uint2 size; // Of the scene in them. An x of 0: it drew none.
   uint64_t frame = 0;
   uint32_t thread = 0; // That recorded it
};

// Whether a frame has them. A TAA that is recorded before its own composite goes by the last frame's, and reads what its own composite will have drawn: the
// textures are the same in every frame.
constexpr GuideRefusal FindGuideRefusal(const DrawnGuides& drawn, uint64_t frame)
{
   if (drawn.size.x == 0)
      return GuideRefusal::NotDrawn;
   return drawn.frame + 1 < frame ? GuideRefusal::Old : GuideRefusal::None;
}

constexpr GuideRefusal FindGuideRefusal(const DrawnGuides& drawn, uint64_t frame, uint2 scene_size)
{
   const GuideRefusal refusal = FindGuideRefusal(drawn, frame);
   return refusal == GuideRefusal::None && drawn.size != scene_size ? GuideRefusal::Size : refusal;
}

// Only changed when a composite is done, and never by who reads it
class GuideSlot
{
public:
   void Set(const DrawnGuides& value)
   {
      std::scoped_lock lock(mutex);
      drawn = value;
   }

   DrawnGuides Get() const
   {
      std::scoped_lock lock(mutex);
      return drawn;
   }

private:
   mutable std::mutex mutex;
   DrawnGuides drawn;
};
} // namespace Youngblood
