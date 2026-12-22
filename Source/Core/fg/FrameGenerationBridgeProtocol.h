#pragma once

#include <atomic>
#include <cstdint>

// The protocol between a 32-bit game's frame generation ("FrameGenerationBridge.h") and the x64 helper, "Luma-Upscaler.exe" next to the game's exe, started with "HELPER_ARGUMENT".
// The helper only computes the generated frames, into NT handle shared textures. The game's own process shows them, as G-SYNC doesn't follow the helper's.
// Over the helper's stdin: one "Start", then a "Frame" per rendered frame to generate from. EOF ends it. Its stdout and stderr go to "LOG_NAME" next to the exe.
// Each frame uses the textures of the slot "n % SLOTS", which are in COMMON between the processes. The helper waits for the fence "in" to reach n, and signals "out" with n. When it fails, it
// signals "out" with UINT64_MAX and exits.
namespace FrameGenerationBridge
{
   constexpr uint32_t VERSION = 2; // Of the layouts below, which are the same on 32 and 64-bit
   constexpr const wchar_t* HELPER_ARGUMENT = L"framegen";
   constexpr const wchar_t* LOG_NAME = L"Luma-FrameGeneration.log";
   constexpr uint32_t SLOTS = 3;         // The game is at most two frames ahead of the shown one
   constexpr uint32_t MAX_GENERATED = 5; // Per rendered frame

   enum Texture : uint32_t
   {
      FRAME,
      HUDLESS,
      DEPTH,
      MOTION_VECTORS,
      GENERATED, // And the ones after it, in the order they are shown
      TEXTURE_COUNT = GENERATED + MAX_GENERATED,
   };

   struct Start
   {
      uint32_t version = VERSION;
      uint32_t dlss = 0; // Else FSR
      uint32_t luid_low = 0;
      int32_t luid_high = 0;
      uint32_t width = 0, height = 0;
      uint32_t format = 0;                        // Of the frames, a DXGI_FORMAT
      uint32_t input_width = 0, input_height = 0; // Of the depth and motion vectors textures, the largest render size
      uint32_t hdr = 0, inverted_depth = 0, mvs_jittered = 0;
      uint32_t generated_frames = 1; // Per rendered one
      uint32_t reserved = 0;
      uint64_t textures[SLOTS][TEXTURE_COUNT] = {}; // Handles in the helper's process, as the rest. 0 for the unused generated ones.
      uint64_t fence_in = 0, fence_out = 0;
      uint64_t reply = 0; // A file mapping of "Reply"
   };

   struct Frame
   {
      uint64_t n = 0;
      uint32_t reset = 0;
      uint32_t has_hudless = 0;
      uint32_t debug_flags = 0; // FSR's
      uint32_t scrgb = 0;       // An HDR frame in scRGB, else PQ
      float max_nits = 0.f;
      float frame_ms = 0.f;
      uint32_t render_width = 0, render_height = 0;
      float jitter_x = 0.f, jitter_y = 0.f;
      float mvs_x_scale = 1.f, mvs_y_scale = 1.f; // To pixels
      float near_plane = 0.f, far_plane = 0.f, vert_fov = 0.f;
      float view_space_to_meters = 1.f;
      float view[16] = {}, projection[16] = {}; // As "FrameGeneration::PrepareDesc"
      float camera_right[3] = {}, camera_up[3] = {}, camera_forward[3] = {}, camera_position[3] = {};
   };

   struct Reply
   {
      enum State : uint32_t
      {
         STARTING,
         READY,
         FAILED,
      };
      char version_name[60] = {};             // Null terminated, empty if it isn't known
      uint32_t max_generated = 1;             // Per rendered frame, on this GPU
      std::atomic<uint32_t> state = STARTING; // Set after the others
   };
} // namespace FrameGenerationBridge
