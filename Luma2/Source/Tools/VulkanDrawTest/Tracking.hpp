#pragma once

#include <array>
#include <cstdint>

#include <vulkan/vulkan_core.h>

// Between TrackingTest.cpp's app and its module: what the module records at the app's next calls
enum class TrackingStep : uint32_t
{
   None,
   Passes, // A fullscreen and a compute pass of Luma's
   Skipped, // The same, and the game's draw doesn't run
   Dispatch, // The compute one alone
   Event, // The same at an event of a command that isn't a call
   Layers, // One that reads the current target's layers, and one of them again
   Target, // One that reads the current target
   Source, // One that reads the app's image
   Original, // None, and the game's shaders run in place of the replaced ones
   OriginalPasses, // The same between two compute ones
   Edit, // None, and the events change what they can
   Refused, // The driver doesn't take the pipelines they changed
   End, // The compute one at the end of the recording
   Begin, // And at its begin
   View, // None, and the event draws the pass to another view
   Overrides, // The game's call with another image, sampler, constant and storage image
   Images, // With another image alone
   Fullscreen, // The graphics pass of Passes alone
};

struct TrackingResult
{
   uint32_t calls = 0;
   std::array<uint32_t, 3> base = {}; // Of the last dispatch
   uint32_t draws = 0; // Of Luma's that ran
   uint32_t dispatches = 0;
   // The events
   uint32_t off_calls = 0;
   uint32_t recordings = 0;
   uint32_t vertex_inputs = 0;
   uint32_t attributes = 0; // Of the vertex input at the last call
   uint32_t refusals = 0; // Of the game's call with what it hasn't
   VkImage target = VK_NULL_HANDLE; // Bound at the last call
};

// The module's events (Main.cpp)
void InitTracking();
