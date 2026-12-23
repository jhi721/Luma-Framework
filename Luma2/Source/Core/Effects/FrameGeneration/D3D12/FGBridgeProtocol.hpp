#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "Effects/FrameGeneration/FrameGenerationModule.hpp"

// Frame generation of 32-bit games: its SDKs are x64 only, so the x64 helper (Luma-Upscaler.exe) computes the generated frames into shared
// textures, and the game's process shows and paces them (D3D12BridgeFG.hpp). A swapchain of the helper's on the game's window works too,
// but G-SYNC doesn't follow it.
// The helper runs as "Luma-Upscaler.exe framegen <process id> <Message mapping>". All handle values refer to the game's process. A frame uses
// the textures and the FrameMessage of the slot "n % SLOTS": the game releases `frames` once per frame to generate from, signals `fence_in`
// with n once its inputs are drawn, and the helper signals `fence_out` with n once the frames are generated. The textures are in COMMON between
// the processes. When it fails, the helper exits.
namespace Luma::Effects::FG::Bridge {
inline constexpr uint32_t VERSION = 1; // Of everything after `state`
inline constexpr const wchar_t* HELPER_NAME = L"Luma-Upscaler.exe";
inline constexpr const wchar_t* HELPER_ARGUMENT = L"framegen";
inline constexpr const wchar_t* LOG_NAME = L"Luma-FrameGeneration.log";
inline constexpr uint32_t SLOTS = 3; // The game is at most two frames ahead of the shown one
inline constexpr uint32_t MAX_GENERATED = 5; // Per rendered frame. The GPU can do fewer.

enum Texture : uint32_t
{
   FRAME,
   HUDLESS,
   DEPTH,
   MOTION_VECTORS,
   GENERATED, // And the ones after it, in the order they are shown
   TEXTURE_COUNT = GENERATED + MAX_GENERATED,
};

enum class HelperState : uint32_t
{
   Starting,
   Ready,
   Failed,
   WrongVersion, // `helper_version` isn't the game's
};

#pragma pack(push, 8)

struct FrameMessage
{
   uint64_t n;
   uint32_t has_hudless;
   float max_nits; // Of the display in HDR, 0 if unknown
   DebugView debug_view;
   FrameConstants constants;
};

struct Message
{
   // These four keep their place in every version
   uint32_t version; // The game's
   uint32_t helper_version;
   std::atomic<HelperState> state; // Set after the helper's other fields
   uint32_t stop; // The helper ends at its next wake up

   // The helper's, valid once it's ready
   uint32_t max_generated; // Per rendered frame, on this GPU
   char version_name[60];

   Type type;
   uint32_t luid_low;
   int32_t luid_high;
   uint32_t width, height, format; // Of the frames, a DXGI_FORMAT
   uint32_t input_width, input_height; // Of the depth and motion vectors
   uint32_t hdr, inverted_depth;
   uint32_t generated_frames; // Per rendered one
   uint64_t textures[SLOTS][TEXTURE_COUNT]; // 0 for the unused generated ones
   uint64_t fence_in, fence_out;
   uint64_t frames; // A semaphore

   FrameMessage slots[SLOTS];
};

#pragma pack(pop)

// The same in the 32-bit game and the x64 helper
static_assert(std::is_trivially_copyable_v<FrameMessage> && std::is_standard_layout_v<Message> && std::atomic<HelperState>::is_always_lock_free);
static_assert(offsetof(Message, state) == 8 && offsetof(Message, stop) == 12);
static_assert(sizeof(FrameConstants) == 320 && sizeof(FrameMessage) == 344 && sizeof(Message) == 1400);
} // namespace Luma::Effects::FG::Bridge
