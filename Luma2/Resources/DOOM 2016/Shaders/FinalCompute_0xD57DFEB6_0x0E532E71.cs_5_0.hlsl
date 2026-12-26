// DOOM (2016), the final pass as a compute shader. The second hash is the same shader of the game's AMD set.
#define COMPUTE 1
#include "Includes/FinalPass.hlsl"

[[vk::image_format("r11g11b10f")]] RWTexture2D<float4> Target : register(u4);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   Target[id.xy] = float4(FinalPass(float2(id.xy) + 0.5), 1.0);
}
