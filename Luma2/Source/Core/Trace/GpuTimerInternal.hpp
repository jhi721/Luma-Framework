#pragma once

#if DEVELOPMENT
#include <cstdint>
#include <optional>

#include "Common/Device.hpp"

// What the backends of Trace::GpuTimer share. Presenting thread.
namespace Luma {
namespace Trace {
namespace GpuTimer {
namespace Internal {
bool IsRunning();
// A new Start since the timer's queries were made: they're of an older measurement
bool IsStale();
// The timer's queries are of the measurement now
void Begin(Device device);
// They're released
void End();
// Null: a frame whose clock changed
void AddFrame(std::optional<double> milliseconds);
} // namespace Internal
} // namespace GpuTimer
} // namespace Trace
} // namespace Luma
#endif
