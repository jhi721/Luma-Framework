// What an occlusion at half the size needs around it: its inputs, from the first pixel of each 2x2, and its result at the full size again.
// Rays are view space positions at a depth of 1, with the projection's jitter if the depth has it. Normals are in the same space.
// The first pixel is as good as the nearest and the farthest one in turns, once a history has the jitter's other pixels.

#ifndef LUMA_HALF_SIZE_OCCLUSION_HLSL
#define LUMA_HALF_SIZE_OCCLUSION_HLSL

// Where the pixel's plane is in the middle of the 2x2, which the occlusion is computed for: a floor would get steps otherwise
float GetHalfSizeDepth(float viewDepth, float3 normal, float3 pixelRay, float3 middleRay)
{
   const float slope = dot(normal, middleRay);
   return viewDepth * (abs(slope) > 1e-4 ? clamp(dot(normal, pixelRay) / slope, 0.95, 1.05) : 1.0);
}

// The nearest four of the half size's texels to a pixel
struct HalfSizeTaps
{
   int2 First;
   float2 Fraction;
};

HalfSizeTaps GetHalfSizeTaps(uint2 pixel)
{
   const float2 position = (pixel + 0.5) / 2.0 - 0.5;
   HalfSizeTaps taps;
   taps.First = int2(floor(position));
   taps.Fraction = position - taps.First;
   return taps;
}

// Of the tap at "offset" (0 or 1 each) from the first one, by how far it is off the pixel's plane. "tapRay": of the middle of its 2x2.
// Never 0: where nothing fits, what fits best.
float GetHalfSizeWeight(HalfSizeTaps taps, uint2 offset, float tapDepth, float3 tapRay, float viewDepth, float3 normal, float3 pixelRay)
{
   const float tolerance = 0.005; // Of the pixel's depth
   const float error = abs(dot(normal, tapRay) * (tapDepth / viewDepth) - dot(normal, pixelRay)) / tolerance;
   const float2 bilinear = lerp(1.0 - taps.Fraction, taps.Fraction, offset);
   return (bilinear.x * bilinear.y + 0.01) / (1.0 + error * error * error * error);
}

#endif // LUMA_HALF_SIZE_OCCLUSION_HLSL
