#pragma once

#include "Settings/Settings.hpp"

namespace Luma {
namespace Effects {
namespace SR {
namespace Keys {
inline constexpr Settings::Id<int32_t> SR_PROVIDER = {"Luma.SuperResolution.Provider"};

inline constexpr Settings::Id<int32_t> SR_DLSS_PRESET = {"Luma.SuperResolution.DlssPreset"};

inline constexpr Settings::Id<bool> SR_RAY_RECONSTRUCTION = {"Luma.SuperResolution.RayReconstruction"};

inline constexpr Settings::Id<int32_t> SR_RAY_RECONSTRUCTION_PRESET = {"Luma.SuperResolution.RayReconstructionPreset"};

inline constexpr Settings::Id<int32_t> SR_FSR4_MODEL = {"Luma.SuperResolution.Fsr4Model"};

inline constexpr Settings::Id<int32_t> SR_LUMA_TAA_QUALITY = {"Luma.SuperResolution.LumaTaaQuality"};

inline constexpr Settings::Id<bool> SR_LUMA_TAA_REDUCE_HIGHLIGHT_FLICKER = {"Luma.SuperResolution.LumaTaaReduceHighlightFlicker"};

inline constexpr Settings::Id<float> SR_VELOCITY_FACTOR = {"Luma.SuperResolution.FsrVelocityFactor"};

inline constexpr Settings::Id<int32_t> SR_AUTO_EXPOSURE = {"Luma.SuperResolution.AutoExposure"};

inline constexpr Settings::Id<bool> SR_DEBUG_VIEW = {"Development.SuperResolution.DebugView"};

inline constexpr Settings::Id<float> SR_PRE_EXPOSURE = {"Development.SuperResolution.PreExposure"};

inline constexpr Settings::Id<bool> SR_LUMA_TAA_RESURRECTION = {"Development.SuperResolution.LumaTaaResurrection"};

inline constexpr Settings::Id<bool> SR_LUMA_TAA_MOVING_EDGE = {"Development.SuperResolution.LumaTaaMovingEdge"};

inline constexpr Settings::Id<bool> SR_LUMA_TAA_REPEAT_CHECK = {"Development.SuperResolution.LumaTaaRepeatCheck"};
} // namespace Keys
} // namespace SR
} // namespace Effects
} // namespace Luma
