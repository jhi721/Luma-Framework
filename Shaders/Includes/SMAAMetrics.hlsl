#ifndef LUMA_SMAA_METRICS
#define LUMA_SMAA_METRICS

#ifdef __cplusplus
// This include is needed to allow reading shader types from c++.
#include "../../Source/Core/includes/shader_types.h"
#endif

// Mirrors c++ name spaces.
namespace CB
{
// SMAA's metrics, at VS and PS b1 of the games' "Luma_SMAA_impl.hlsl" passes (see "DrawSMAA" in draw.hpp)
struct SmaaMetrics
{
   float4 rt_metrics;        // (1/W, 1/H, W, H) of the antialiased frame
   float4 predication;       // x = predication threshold scale: 2 with a predication mask, 1 without one (plain ULTRA 0.05); yzw the game's
   float4 subsample_indices; // SMAA T2x's jitter phase "SMAA.hlsl" @SUBSAMPLE_INDICES, 0 when the scene didn't jitter (unread without T2x)
};
} // namespace CB

#ifdef __cplusplus
static_assert(sizeof(CB::SmaaMetrics) == 48);
#endif

#endif // LUMA_SMAA_METRICS
