#pragma once

#include <cstdint>

#include <dxgiformat.h>

// What the module (Main.cpp) and the app share
constexpr uint32_t SCENE_SIZE = 64; // Of the targets, which the module upgrades

struct MotionStats
{
   uint32_t draws = 0;
   uint32_t matched = 0; // With their constants of the last frame
   DXGI_FORMAT target_format = DXGI_FORMAT_UNKNOWN; // Of the scene's, upgraded
   uint32_t rejected[16] = {}; // By MotionVectors::Reject
};

// The app sets it to "d3d11" or "d3d12" before it loads the module: each API gets the options of its usual games
constexpr wchar_t API_VARIABLE[] = L"LUMA_COST_API";
