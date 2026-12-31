// DOOM (2016), the tonemap drawn by Luma, for a canvas in 16 bit float that the final pass reads instead of the game's. What the game's shader
// writes is written too, for what else reads it. COMPUTE: 0 or 1, as the game draws the pass.
#define LUMA_PASS 1
#include "Includes/TonemapPass.hlsl"

Texture2D<float4> ExposureMap : register(t2);

float GetExposure()
{
   return SAMPLE(ExposureMap, 0.5).x * ExposureScale.x;
}

#if COMPUTE
[[vk::image_format("rgba16f")]] RWTexture2D<float4> Canvas : register(u0);
[[vk::image_format("unknown")]] RWTexture2D<float4> Target : register(u1); // R11G11B10_FLOAT, or R16G16B16A16_FLOAT upgraded

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   const float2 uv = (float2(id.xy) + 0.5) * RenderPositionToViewTexture.zw;
   float3 vanilla;
   float3 canvas;
   TonemapPass(GetExposure(), uv, id.xy, float2(id.xy), vanilla, canvas);
   Canvas[id.xy] = float4(canvas, 1.0);
   Target[id.xy] = float4(DitherGameCanvas(canvas, id.xy), 1.0);
}
#else
// The game's target 1 is left for "dither_ps": a pass of Luma's has two targets
void main(float4 position : SV_Position, out float4 target0 : SV_Target0, out float4 target1 : SV_Target1)
{
   const float2 uv = position.xy * RenderPositionToViewTexture.zw + RenderPositionToViewTexture.xy;
   float3 vanilla;
   float3 canvas;
   TonemapPass(GetExposure(), uv, uint2(position.xy), position.xy, vanilla, canvas);
   target0 = float4(canvas, 1.0);
   target1 = float4(vanilla, 1.0); // The game's target 0
}

Texture2D<float4> CanvasMap : register(t0);

// The canvas to the game's target 1
float4 dither_ps(float4 position : SV_Position) : SV_Target0
{
   const uint2 pixel = uint2(position.xy);
   return float4(DitherGameCanvas(CanvasMap.Load(int3(pixel, 0)).rgb, pixel), 1.0);
}
#endif
