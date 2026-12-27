#pragma once

#include <cstdint>

// What a function of the fake got, written where its first argument points
struct Received
{
   const char* name;
   const void* caller;
   uint64_t integers[9];
   float floats[3];
};
