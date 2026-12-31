// DOOM (2016), the tonemap as a compute shader. The second hash is the same shader of the game's AMD set.
// Unlike the pixel one it reads the exposure itself, without the vertex shader's factor, and has one output: Luma's canvas.
#define COMPUTE 1
#include "Includes/TonemapPass.hlsl"

GAME_TEXTURE(ExposureMap, 2)
[[vk::image_format("unknown")]] RWTexture2D<float4> Target : register(u18); // R11G11B10_FLOAT, or R16G16B16A16_FLOAT upgraded

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   const float exposure = SAMPLE(ExposureMap, 0.5).x;
   const float2 uv = (float2(id.xy) + 0.5) * RenderPositionToViewTexture.zw;
   float3 vanilla;
   float3 canvas;
   TonemapPass(exposure, uv, id.xy, float2(id.xy), vanilla, canvas); // The game's world position is half a pixel off here
   Target[id.xy] = float4(canvas, 1.0);
}
