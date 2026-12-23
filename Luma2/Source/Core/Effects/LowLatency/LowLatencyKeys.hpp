#pragma once

#include "Settings/Settings.hpp"

namespace Luma {
namespace Effects {
namespace LowLatency {
namespace Keys {
// Under FrameGeneration since it only worked with that: moving it would lose the saved values
inline constexpr Settings::Id<int32_t> MODE = {"Luma.FrameGeneration.LowLatency"};

inline constexpr Settings::Id<bool> FORCE_PACER = {"Development.LowLatency.ForcePacer"};
} // namespace Keys
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
