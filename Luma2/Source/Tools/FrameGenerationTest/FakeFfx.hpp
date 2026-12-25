#pragma once

#include <cstdint>

// What ProvidersTest.cpp sees and sets of FakeFfx.cpp's dll
struct FakeFfxState
{
   const void* device = nullptr; // The last one it was given, which AMD's library keeps
   bool has_versions = true;
   bool generates = false;
   uint64_t presents = 0; // Of the swapchain it has
};

using PfnTestGetState = FakeFfxState* (*)();
