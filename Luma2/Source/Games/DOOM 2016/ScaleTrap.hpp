#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <utility>

#include "ResolutionScale.hpp"

// Development: finds the game's draws that a scaled scene breaks and Luma doesn't know of, once per shader and reason. After the TAA everything
// is the output's size, before it nothing is but what the engine makes so.
namespace Doom {
enum class ScaleError : uint8_t
{
   UnknownProgram, // After the TAA
   ScaledArea,
   ScaledConstant,
   FullConstant, // Of a program that reads the scene's depth
   ScaledImage,
   OtherHistory, // Before the TAA: a reader of the last frame's image that isn't given the accumulation buffer
   FullImage, // Of the last frame, read as a scaled one
   WrongMode,
   Count,
};

constexpr std::array<std::string_view, size_t(ScaleError::Count)> SCALE_ERROR_NAMES = {"an unknown program after the TAA", "it draws the scaled part of its target", "its constants are the scaled ones",
   "its constants aren't the scaled ones", "it reads an image of the scene's size", "it doesn't read the accumulation buffer", "it reads the full size image of the last frame", "it isn't of this anti-aliasing mode, or a compute variant"};

struct ScaleConstant
{
   enum class Kind : uint8_t
   {
      None,
      ResolutionScale, // xy
      DownsampleType, // y: the source is scaled
      ClampToEdge, // xy: the last texel
   };

   Kind kind = Kind::None;
   uint8_t binding = 0;
   uint8_t row = 0;
};

struct PostProgram
{
   std::array<uint32_t, 2> hashes = {}; // The second one of the AMD set
   ScaleConstant constant;
   bool reads_scene = false; // Rightly: the engine's depth or its rebuild
};

// What may draw from the TAA to the tonemap
constexpr PostProgram POST_PROGRAMS[] = {
   // Lens flares. The grime's vertex shader tests the scene's depth.
   {{0x30C5EB9F, 0x1FB166A1}},
   {{0x1B4E9FF4, 0xC54FB761}},
   {{0xD1CA0CC6, 0x157AEDA0}},
   {{0x4B2F87AE, 0xBB44A53F}},
   {{0x2697C2EE, 0x448C14A3}},
   {{0x35461C04, 0x1F146986}, {ScaleConstant::Kind::ResolutionScale, 1, 4}, true},
   // Motion blur
   {{0x2AB648CD, 0x00DF0BF0}, {ScaleConstant::Kind::ClampToEdge, 0, 2}},
   {{0x406669EA, 0x6CC9EC2E}, {ScaleConstant::Kind::ClampToEdge, 0, 2}},
   {{0xF00F3391, 0xD12529FD}, {ScaleConstant::Kind::ClampToEdge, 0, 2}},
   {{0xA69BDD18, 0xBC877D42}, {ScaleConstant::Kind::ClampToEdge, 0, 2}},
   {{0xB6C11DED, 0xC6F890B3}, {ScaleConstant::Kind::ClampToEdge, 0, 2}},
   {{0x5BA33F8D, 0x7C19AA3C}, {ScaleConstant::Kind::ClampToEdge, 0, 2}},
   // Downsamples and blurs
   {{0x86BBF22B, 0x9A5D0A17}, {ScaleConstant::Kind::DownsampleType, 0, 1}},
   {{0x3AC6227C, 0xA83BF472}, {ScaleConstant::Kind::DownsampleType, 0, 1}},
   {{0xB84C9E6E, 0xE6336D0B}},
   {{0x4B479E6B, 0x29874E3F}},
   {{0x46919716, 0x156FB5A6}},
   {{0xBD016BAA, 0x82737AB6}},
   // Exposure
   {{0xA8DAED22, 0x31507261}},
   {{0x7BA824C9, 0x0BCE03D2}},
   {{0x121000CC, 0xF9407882}},
   // Depth of field, with "r_dofTAA" 0
   {{0x01A85E21, 0x601BFA0C}},
   {{0x35883B5C, 0xB9BA5B8D}},
   // The depth for the next passes, and clears
   {{0xE0A42EF7, 0xA6037A9F}, {ScaleConstant::Kind::ResolutionScale, 1, 0}, true},
   {{0x08B6A319, 0x23CDA197}},
   {{0x020B306F, 0xB8B9D8B6}},
   // Tonemap
   {{0xF600527E, 0x8E5C37DB}, {ScaleConstant::Kind::ResolutionScale, 3, 0}},
   {{0xCB514BD3, 0xA45A133F}, {ScaleConstant::Kind::ResolutionScale, 1, 0}},
};

// SSR and the materials that read the last frame: its image's binding
struct HistoryReader
{
   std::array<uint32_t, 2> hashes = {};
   uint8_t binding = 0;
};

constexpr HistoryReader HISTORY_READERS[] = {
   {{0x6D5941B2, 0x945E73C8}, 6},
   {{0x7CDE047B, 0x02CC06F2}, 6},
   {{0x13B89B4A, 0x6DAA99C3}, 6},
   {{0x919E7D4C, 0x41F23AD0}, 6},
   {{0x82A86961, 0xD05B05D3}, 6},
   {{0xB9228ED7, 0xEBD1E265}, 6},
   {{0xC7E6177B, 0x9FBCF49D}, 4},
   {{0xBC931BC7, 0x7742064F}, 18},
   {{0xD89DE93D, 0x197DD448}, 19},
   {{0x67E7688C, 0x65FB5037}, 5},
   {{0xE6E38943, 0x53FEA1C2}, 6},
   {{0x311F225A, 0x16FABCA4}, 7},
};

// The TAA without its effect, FXAA, SMAA and the occlusion's own TAA
constexpr uint32_t OTHER_MODES[] = {0x3F800D35, 0x93ABA3E9, 0xBC32487F, 0x1B1C3B4A, 0xA9EBDA59, 0xCE583B60, 0x80C25EDF, 0x579BCF20, 0xABD6644B, 0xA93BA713, 0xD27BE131, 0xE1138490};

// The loading screen's wipe, which reads the last image at binding 1
constexpr uint32_t LAST_IMAGE_WIPE[] = {0x5E903C09, 0x22E482F3};

constexpr const PostProgram* FindPostProgram(uint32_t hash)
{
   const auto found = std::ranges::find_if(POST_PROGRAMS, [hash](const PostProgram& program) { return std::ranges::contains(program.hashes, hash); });
   return found != std::end(POST_PROGRAMS) ? &*found : nullptr;
}

constexpr const HistoryReader* FindHistoryReader(uint32_t hash)
{
   const auto found = std::ranges::find_if(HISTORY_READERS, [hash](const HistoryReader& reader) { return std::ranges::contains(reader.hashes, hash); });
   return found != std::end(HISTORY_READERS) ? &*found : nullptr;
}

// Whether what is drawn of the target is the fraction of it, rounded either way. In pixels, or in a dispatch's groups of 8.
constexpr bool IsScaledArea(uint2 drawn, uint2 target, float2 fraction, uint32_t group = 1)
{
   constexpr uint32_t MIN_SIZE = 16; // A smaller target's fraction can't be told from another area
   const auto is_scaled = [group](uint32_t length, uint32_t whole, float factor) {
      const float scaled = float(whole) * factor;
      const auto to_groups = [group](float pixels) { return (uint32_t(pixels) + group - 1) / group; };
      return length != to_groups(float(whole)) && length >= to_groups(std::max(scaled - 1.f, 0.f)) && length <= to_groups(scaled + 1.f);
   };
   if (target.x < MIN_SIZE || target.y < MIN_SIZE)
      return false;
   return is_scaled(drawn.x, target.x, fraction.x) && is_scaled(drawn.y, target.y, fraction.y);
}

constexpr std::optional<ScaleError> CheckConstant(const PostProgram& program, const float4& value)
{
   using enum ScaleConstant::Kind;
   constexpr float LAST_TEXEL = 0.9f; // About 1 for the whole image
   switch (program.constant.kind)
   {
   case ResolutionScale:
      if (IsScaled(value) == program.reads_scene)
         return std::nullopt;
      return program.reads_scene ? ScaleError::FullConstant : ScaleError::ScaledConstant;
   case DownsampleType: return value.y != 0.f ? std::optional(ScaleError::ScaledConstant) : std::nullopt;
   case ClampToEdge: return value.x < LAST_TEXEL || value.y < LAST_TEXEL ? std::optional(ScaleError::ScaledConstant) : std::nullopt;
   default: return std::nullopt;
   }
}

class ScaleTrap
{
public:
   // The first time for the shader
   bool Add(uint32_t hash, ScaleError error)
   {
      std::scoped_lock lock(mutex);
      return found.emplace(hash, error).second;
   }

private:
   std::mutex mutex;
   std::set<std::pair<uint32_t, ScaleError>> found;
};
} // namespace Doom
