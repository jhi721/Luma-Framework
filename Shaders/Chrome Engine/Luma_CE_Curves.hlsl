// "dequantize_cs": the scene grade curves (CURVES, 256 x 1 8 bit UNORM, drawn by curves.mat 0x372BEBAB) dequantized into a float
// copy the post process reads instead (main.cpp "DequantizeCurves", PostProcess_0x########.ps_5_0.hlsl). The 8 bit steps of a curve
// stretched by the grade show as bands in smooth gradients (sky) once HDR has the precision to show them.

#define LUT1D_DEQUANTIZE_SIZE 256 // CURVES' width
#include "../Includes/LUT1DDequantize.hlsl"

Texture2D<float4> curves : register(t0);
RWTexture2D<float4> dequantized_curves : register(u0);

[numthreads(LUT1D_DEQUANTIZE_SIZE, 1, 1)] void dequantize_cs(uint3 id : SV_DispatchThreadID) {
   const float4 stored = curves.Load(int3(id.x, 0, 0));
   dequantized_curves[uint2(id.x, 0)] = float4(DequantizeLUT1D(id.x, stored.rgb, 1.0 / 255.0, 64), stored.a);
}
