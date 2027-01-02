#pragma once

#include <Windows.h>

// What the test's module does with the game's TAA draw in the next frames, for the app and the module
enum class Step : int
{
   Off, // Luma is off: the game's own upscaling
   None, // No provider is chosen
   Upscale, // 640x360 to 1280x720, into a color target
   Storage, // The same, into an image that shaders can write
   Shared, // The output and the color are also given as masks
   Quality, // The swapchain and the output become 960x540
   Native, // The same output, rendered at its size
   Switch, // The provider changes every few frames, then the run's again
   // Another provider until the run's is released, then the run's until the other one is. Into an image that shaders can write, whose alpha the game ignores.
   Release,
   Cut, // The scene jumps to the same place from two others, with a reset
   Dropped, // The provider starts anew, in a command buffer that is recorded again without a submit
   Exposure, // With a model that reads the exposure
   OtherExposure, // The same frames with another one
   // The same frames again, each with one thing more
   Reactive, // A mask that says no pixel can be trusted
   Transparency, // The same as the transparency and composition mask
   Sharpened, // With the provider's own sharpening
   PreExposure, // The scene is 4 times as bright, which the pre-exposure says
   AutoExposure, // The provider finds its own, as a module may ask for a draw
   NoExposure, // The game has none to give, and the provider isn't asked to find one
   Dynamic, // The render resolution changes every few frames from 640x360 to 960x540, in larger images
   Region, // The output is 960x540 in a target of 1280x720
   Srgb, // Into the sRGB view of an image that shaders can write
   Compute, // The TAA is a dispatch on the compute queue, into an image that only shaders can write
   // The same frames as before, in other images
   PlainDepth, // The depth has no stencil
   Nested, // All are a mip and a layer of larger ones, with the transparency step's mask
   Format, // The transparency and composition mask has one that FSR doesn't
   Refusals,
   Query, // The TAA draw is in an occlusion query: its pass can't be left
   Again, // As Upscale after all that, until the app ends: Check.py reads its frames
   Count,
};

// Of the run (Check.py)
inline bool HasVariable(const char* name)
{
   return GetEnvironmentVariableA(name, nullptr, 0) != 0;
}

constexpr int STEP_FRAMES = 32; // The upscalers' histories are full by then
constexpr int RELEASE_FRAMES = 64; // Presents until what isn't used is released

// The upscalers are in the 64 bit helper: in 32 bit, and in the build that validates it (VulkanSrBridgeTest.vcxproj)
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
constexpr bool HAS_HELPER = true;
#else
constexpr bool HAS_HELPER = sizeof(void*) == 4;
#endif
// Of FakeUpscaler.cpp, for the runs with LUMA_TEST_HELPER
constexpr float HELPER_COLOR[] = {0.125f, 0.25f, 0.5f, 1.f};
constexpr const wchar_t* HELPER_FAILED = L"HelperFailed.txt"; // It has failed once
constexpr const wchar_t* HELPER_ASKED = L"HelperAsked.txt"; // The app wants it to fail at its next draw, for "destroy" and "noreply"
constexpr const wchar_t* HELPER_RELEASED = L"HelperReleased.txt"; // A letter each time it gave back its textures
constexpr unsigned long HELPER_START_DELAY = 3000, HELPER_SLOW_REPLY = 1000, HELPER_PREPARE_TIME = 30000, HELPER_ABANDONED_TIME = 3000; // Milliseconds
