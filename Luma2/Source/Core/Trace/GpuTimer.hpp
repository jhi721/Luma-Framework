#pragma once

#if DEVELOPMENT
#include <cstdint>
#include <vector>

#include "Common/Device.hpp"

struct ID3D11Device;
struct ID3D12CommandQueue;

namespace Luma {
namespace Trace {
// GPU timestamps at every present while luma_perf measures. A frame is the span between two of them: it includes the time the GPU was
// idle when the game is CPU bound.
namespace GpuTimer {
struct Frames
{
   Device device; // Compared only: the presenting one
   std::vector<double> milliseconds;
   uint32_t disjoint = 0; // D3D11: frames whose clock changed, not in `milliseconds`
};

// Any thread. Frames come a few presents late.
void Start();
void Stop();
// Of the measurement since Start
Frames GetFrames();

// Presenting thread, at every present while needed: after Stop until the queries are released
bool IsNeeded();
void Mark(ID3D11Device* device);
void Mark(ID3D12CommandQueue* queue);
} // namespace GpuTimer
} // namespace Trace
} // namespace Luma
#endif
