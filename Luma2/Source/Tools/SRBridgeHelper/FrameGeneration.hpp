#pragma once

#include <Windows.h>

// The helper's other job (FGBridgeProtocol.hpp): the generated frames of a 32-bit game, with FSR FG or DLSS-G and without a swapchain.
// Returns the process's exit code. The vendors' objects go with the process.
int RunFrameGeneration(HANDLE parent, HANDLE mapping);
