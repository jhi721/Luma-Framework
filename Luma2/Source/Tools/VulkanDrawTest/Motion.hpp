#pragma once

#include <cstdint>

#include <vulkan/vulkan_core.h>

// Between MotionTest.cpp's app and its module (Motion.cpp)

// The module's Config, but for what is fixed in it: the app changes it between its frames
struct MotionOptions
{
   VkImage scene = VK_NULL_HANDLE; // The depth of the passes that are the scene's
   uint32_t pass = 2; // The ScenePass of them
   uint32_t constants = 1; // Where the camera and the transforms are: 0 nowhere, 1 in the uniform buffer, 2 in push constants
   bool can_fill = false;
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
};

// Of the last frame that ended
struct MotionStats
{
   uint32_t draws = 0, jittered = 0, matched = 0, camera_only = 0, other_camera = 0, uncopied = 0, untransformed = 0, inexact = 0, previous_vertices = 0;
   uint32_t rejected[11] = {}; // By Reject
};

// The module's Init (Main.cpp)
void InitMotion();
