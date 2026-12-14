#ifndef SRC_LUT1D_DEQUANTIZE_HLSL
#define SRC_LUT1D_DEQUANTIZE_HLSL

// Dequantization of an 8 bit 1D LUT: the smoothest curve that still rounds to the stored codes.
// Projection onto convex sets (constrained diffusion, Keysers et al. 2006): a [1,2,1] smoothing, then a clamp back into each texel's
// quantization cell [stored - half_cell, stored + half_cell], repeated. The ends stay as stored. Runs once per LUT, into a float
// texture the consumer reads with a float lerp (a hardware linear filter weights with 8 bits).
// The pass (a compute shader) defines LUT1D_DEQUANTIZE_SIZE, the LUT's width: one thread group of that many threads, one texel each;
// every thread must call "DequantizeLUT1D" (it has barriers). The consumers only need "SampleLUT1DLinear".
#ifdef LUT1D_DEQUANTIZE_SIZE

groupshared float3 lut1d_dequantize_values[LUT1D_DEQUANTIZE_SIZE];

// "half_cell": half a code of the storage, in the stored values' units (8 bit UNORM: 0.5 / 255 rounds, 1 / 255 also covers a
// builder that truncated or dithered; the canon uses 1 / 255). 64 iterations converge for 256 texels.
float3 DequantizeLUT1D(uint index, float3 stored, float half_cell, uint iterations)
{
   const float3 lowest = stored - half_cell;
   const float3 highest = stored + half_cell;
   const bool is_end = index == 0 || index >= LUT1D_DEQUANTIZE_SIZE - 1;
   float3 value = stored;
   lut1d_dequantize_values[index] = value;
   GroupMemoryBarrierWithGroupSync();
   for (uint i = 0; i < iterations; i++)
   {
      // Jacobi: every thread reads the previous iteration's neighbors before any thread writes
      if (!is_end)
      {
         value = clamp((lut1d_dequantize_values[index - 1] + 2.0 * value + lut1d_dequantize_values[index + 1]) * 0.25, lowest, highest);
      }
      GroupMemoryBarrierWithGroupSync();
      lut1d_dequantize_values[index] = value;
      GroupMemoryBarrierWithGroupSync();
   }
   return value;
}
#endif // LUT1D_DEQUANTIZE_SIZE

// Linear interpolation of a 1D LUT row ("lut" N x 1, its first and last texel centers at 0 and 1) at "coordinate" 0-1, with float weights
float SampleLUT1DLinear(Texture2D<float4> lut, float coordinate, uint channel)
{
   uint width, height;
   lut.GetDimensions(width, height);
   const float position = saturate(coordinate) * (width - 1);
   const uint first = min(uint(position), width - 2);
   return lerp(lut.Load(int3(first, 0, 0))[channel], lut.Load(int3(first + 1, 0, 0))[channel], position - first);
}

#endif // SRC_LUT1D_DEQUANTIZE_HLSL
