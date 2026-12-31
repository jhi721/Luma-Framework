// DOOM (2016), the final pass drawn by Luma: from its own 16 bit canvas ("Luma_DOOM_Tonemap.hlsl"), and a second time without the UI for frame
// generation. The same code on the same inputs, so where there is no UI the two are equal to the bit, film grain and dither included.
// COMPUTE: 0 or 1, as the game draws the pass.
#define LUMA_PASS 1
#include "Includes/FinalPass.hlsl"

#if COMPUTE
[[vk::image_format("unknown")]] RWTexture2D<float4> Target : register(u0); // R11G11B10_FLOAT, or R16G16B16A16_FLOAT upgraded

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   Target[id.xy] = float4(FinalPass(float2(id.xy) + 0.5), 1.0);
}
#else
float4 main(float4 position : SV_Position) : SV_Target0
{
   return float4(FinalPass(position.xy), 1.0);
}
#endif
