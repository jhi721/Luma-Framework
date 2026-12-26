// The upscalers' exposure, a texture of one texel: what the tonemap multiplies the scene by, before its curve

#include "Includes/Common.hlsl"

RWTexture2D<float> exposure : register(u0);

[numthreads(1, 1, 1)] void main() {
   exposure[uint2(0, 0)] = LumaData.CustomData3;
}
