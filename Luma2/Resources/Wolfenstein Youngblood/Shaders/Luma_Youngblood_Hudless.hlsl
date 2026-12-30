// Wolfenstein: Youngblood, the final pass a second time without the UI, for frame generation. The same code on the same inputs, so where there is no UI it
// equals the game's image, film grain and dither included.
#define HUDLESS 1
#include "Includes/FinalPass.hlsl"

RWTexture2D<float4> Target : register(u0);

[numthreads(8, 8, 1)] void hudless_cs(uint3 id : SV_DispatchThreadID) {
   Target[id.xy] = float4(FinalPass(float2(id.xy) + 0.5), 1.0);
}
