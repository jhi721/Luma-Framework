#ifndef LUMA_MOTION_VECTOR_FILL_HLSL
#define LUMA_MOTION_VECTOR_FILL_HLSL

// The motion vector fill of the games whose motion vectors come from patched draws (Core's "Effects/MotionVectors"): each game
// rebuilds the device depth its own way, then these complete the upscaler's inputs.

// The marker the motion vector target is cleared to at the frame start (the largest float16): its pixels no patched draw wrote (sky,
// unpatched draws) get the camera motion. Test "!(x < MOTION_VECTOR_MARKER)" so a NaN one gets it too.
#define MOTION_VECTOR_MARKER 65504.0

// Whether a patched draw wrote a usable motion vector: below the marker in both components. A previous clip w near or under 0 (a
// vertex behind the near plane last frame) overflows the float16 target to +-Inf in either one, and DLSS spreads a non finite motion
// vector through its history (black filling the screen): those, NaN and the marker all get the camera motion. Ordered compares, so
// fxc can't fold them away.
bool IsObjectMotion(float2 motion)
{
   return all(abs(motion) < MOTION_VECTOR_MARKER);
}

// The camera motion of a pixel: its device depth reprojected from the current to the previous frame's camera ("reprojection":
// current clip space to the previous frame's, column vectors). "jitter_ndc": this frame's projection jitter, in the depth, not in
// the motion vectors. Previous minus current, UV space, like the patched draws. Vulkan's clip space is y down
// (MOTION_VECTOR_NDC_Y_DOWN), unless the game's viewports are upside down.
float2 CameraMotion(uint2 pixel, uint2 size, float4x4 reprojection, float2 jitter_ndc, float depth)
{
#ifdef MOTION_VECTOR_NDC_Y_DOWN
   const float2 y_sign = 1.0;
#else
   const float2 y_sign = float2(1.0, -1.0);
#endif
   const float4 current = float4(((pixel + 0.5) / size * 2.0 - 1.0) * y_sign - jitter_ndc, depth, 1.0);
   const float4 previous = mul(reprojection, current);
   return (previous.xy / previous.w - current.xy) * 0.5 * y_sign;
}

void WriteCameraMotion(RWTexture2D<float2> motion_vectors, uint2 pixel, uint2 size, float4x4 reprojection, float2 jitter_ndc, float depth)
{
   // A point the previous camera can't project (w near 0, after a cut) gets none
   const float2 motion = CameraMotion(pixel, size, reprojection, jitter_ndc, depth);
   motion_vectors[pixel] = IsObjectMotion(motion) ? motion : 0.0;
}

// FSR's masks from what the alpha blended draws wrote themselves ("Patch::PatchPixelShaderReactive", max blended;
// "mask": x reactive, y transparency & composition). They draw without motion vectors of their own, so FSR would keep the history
// of what's behind them (ghosting). The reactive one from all of them: scaled, then 0 under the threshold and 0.9 over it (a low one
// shakes static glows), or without a threshold capped at 0.9 so FSR still keeps a little history. The transparency & composition one
// from the non-additive ones (smoke, glass, water), as is (AMD's sample passes the alpha).
void WriteFsrMasks(RWTexture2D<float> reactive, RWTexture2D<float> transparency, uint2 pixel, float2 mask, float reactive_scale, float reactive_threshold)
{
   const float reactivity = mask.x * reactive_scale;
   reactive[pixel] = reactive_threshold > 0.0 ? (reactivity < reactive_threshold ? 0.0 : 0.9) : min(reactivity, 0.9);
   transparency[pixel] = mask.y;
}

#endif // LUMA_MOTION_VECTOR_FILL_HLSL
