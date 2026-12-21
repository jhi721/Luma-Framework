#ifndef SRC_EXPANDED_BT709_REINHARD_HLSL
#define SRC_EXPANDED_BT709_REINHARD_HLSL

// HDR display map: a per channel smooth Reinhard in expanded BT.709 (HDR-DM-8).
// Make sure to include the game's "Common.hlsl" before this file.

// Expanded BT.709 has the BT.709 primaries pulled ~3% outward, with the same white. A per channel curve whitens a pure BT.709 primary
// there, while in BT.709 itself it would stay pure at any brightness.
static const float3x3 BT709_To_ExpandedBT709 = float3x3(
    0.9340213211, 0.0328342863, 0.0331443926,
    0.0177500401, 0.9491055673, 0.0331443926,
    0.0177500401, 0.0328342863, 0.9494156737);
static const float3x3 ExpandedBT709_To_BT709 = float3x3(
    1.0720077997, -0.0358346779, -0.0361731218,
    -0.0193720358, 1.0555451576, -0.0361731218,
    -0.0193720358, -0.0358346779, 1.0552067137);

// Identity up to the anchor, then a Reinhard toward the peak. The blend term exp(-0.01 / t^2) is flat at the anchor (every derivative is
// 0), so the join is smooth. The curve is monotonic.
float3 ReinhardPiecewiseSmooth(float3 x, float peak, float anchor)
{
   const float range = peak - anchor;
   const float3 t = max(x - anchor, 0.0) / range;
   const float3 s = exp(-0.01 / max(t * t, FLT_MIN));
   return select(x <= anchor, x, anchor + range * t / (1.0 + t * s));
}

// Maps linear BT.709 to the display peak. Both are relative to paper white (1), and the peak has to be above the 0.18 anchor.
// Bright highlights bend and whiten as they do with the per channel clip of an 8 bit target (fire goes to yellow, then white), primaries
// included. Note that it already bends below paper white: with paper white at 203 nits, 1 ends up at 0.91 on a 1000 nits display and at
// 0.75 on a 400 nits one. The result can exceed the peak by 1.6%.
// Make sure to clip the input at 0 (HDR-DM-9). Channels below the anchor pass unchanged, so a large negative one would come back as a large
// positive one.
float3 ReinhardExpandedBT709(float3 linearBT709, float peak)
{
   return mul(ExpandedBT709_To_BT709, ReinhardPiecewiseSmooth(mul(BT709_To_ExpandedBT709, linearBT709), peak, 0.18));
}

#endif // SRC_EXPANDED_BT709_REINHARD_HLSL
