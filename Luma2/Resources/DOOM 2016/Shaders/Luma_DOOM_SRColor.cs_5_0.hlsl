// DOOM (2016), the scene before an upscaler, in place: what the game's R11G11B10_FLOAT couldn't hold. A blend can leave negative colors in the 16 bit
// one ("SceneShaders.hpp"), which upscalers keep in their history. Only the pixels that need it are written.
#include "Includes/Common.hlsl"
#include "Includes/Scene.hlsl"

RWTexture2D<float4> Scene : register(u0);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   const float3 color = Scene[id.xy].rgb;
   const float4 clean = SanitizeScene(color);
   [branch] if (!all(color == clean.rgb)) // NaN too
      Scene[id.xy] = clean;
}
