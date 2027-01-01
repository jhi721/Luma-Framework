// DOOM Eternal, "computeviewcolorupsample", the final pass: see the include, which Luma's image without the UI shares
#include "Includes/FinalPass.hlsl"

[[vk::image_format("unknown")]] RWTexture2D<float4> Target : register(u5, space1);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   Target[GetTargetPixel(id)] = float4(FinalPass(id), 1.0);
}
