#pragma once

#include <cstdint>

#include <vulkan/vulkan_core.h>

// Between MotionTest.cpp's app and its module (Motion.cpp)

// The module's Config, but for what is fixed in it: the app changes it between its frames
struct MotionOptions
{
   VkImage scene = VK_NULL_HANDLE; // The depth of the passes that are the scene's
   uint32_t pass = 2; // The ScenePass of them
   bool masks_only = false; // `scene` may be a color target then
   // Where the camera and the transforms are: 0 nowhere, 1 in the uniform buffer, 2 in push constants. 3 at the address that MotionAddress.vert has and 4 in the
   // uniform buffer, both read as each draw is recorded. 5 in push constants, where the module finds the transforms, 6 where it finds none and the config's
   // source counts.
   uint32_t constants = 1;
   bool can_fill = false;
   bool masks = false; // The upscaler reads the reactive masks
   bool masks_unmatched = false; // Also of alpha blended draws without a last frame
   bool masks_added = false; // Also of ONE / ONE draws
   bool unmasked_depth_writes = false;
   int32_t mask_patch = -1; // The PixelPatch of all blended draws that write no depth, -1 for Luma's choice
   bool targets_only = false; // Read as a pipeline is created
   bool mask_targets_only = true;
   bool patches_files = false; // The pixel shaders of replacement files
   bool rounded_cameras = false; // One that is less than 4 texels away is the frame's
   bool excludes_blended = false; // They have no vectors of their own
   bool fills_before_blend = false; // With Shaders/Luma_MotionTest_Fill
   bool previous_vertices = false;
   bool streamed_vertices = false;
   bool frame_camera_only = false;
   float jitter[2] = {};
};

struct MotionScene
{
   VkImage image = VK_NULL_HANDLE; // In Luma's rest layout
   uint32_t width = 0, height = 0;
   float jitter[2] = {}, jitter_ndc[2] = {};
   float reprojection[16] = {};
   bool has_marker = false;
   bool has_device_depth = false; // Of the scene's size, for the fill
   VkImage masks = VK_NULL_HANDLE; // What the draws wrote for them, in the same layout
   bool has_targets = false; // The two masks that the fill writes
};

// Why a draw has none, in MotionStats::rejected: the values of Effects::MotionVectors' that the apps look at
enum Reject
{
   NoScene = 1,
   DepthTest,
   Blend,
   Size = 6,
   Create,
   Shaders,
   OtherCamera = 10
};

// The constants of a draw
struct Object
{
   float camera[16] = {1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f};
   float world[12] = {1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f};
};

// Of the last frame that ended
struct MotionStats
{
   uint32_t draws = 0, jittered = 0, matched = 0, camera_only = 0, other_camera = 0, uncopied = 0, untransformed = 0, inexact = 0, previous_vertices = 0, reactive = 0;
   uint32_t rejected[11] = {}; // By Reject
};

// The module's Init (Main.cpp)
void InitMotion();
