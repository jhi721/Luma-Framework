#pragma once

#include <cstdint>

// What ProvidersTest.cpp sees and sets of FakeFfx.cpp's dll
struct FakeFfxState
{
   const void* device = nullptr; // The last one it was given, which AMD's library keeps
   bool has_versions = true;
   bool generates = false;
   uint64_t presents = 0; // Of the swapchain it has
   uint32_t flags = 0; // Of its last configuration
   uint32_t ui_images = 0; // Registered with it
};

using PfnTestGetState = FakeFfxState* (*)();
