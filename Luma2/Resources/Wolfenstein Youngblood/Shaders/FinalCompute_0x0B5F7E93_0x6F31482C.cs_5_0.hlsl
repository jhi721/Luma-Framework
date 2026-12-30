// Wolfenstein: Youngblood, the final pass as a compute shader, straight to the swapchain image. The hashes are the same shader of the game's sets.
#include "Includes/FinalPass.hlsl"

[[vk::image_format("unknown")]] RWTexture2D<float4> Target : register(u3, space1);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   Target[id.xy] = float4(FinalPass(float2(id.xy) + 0.5), 1.0);
}
