// The game's linear depth (R32F, the target of "0xA0DB5141") without this frame's projection jitter, drawn over it after the upscaler
// (DLSS-Best-Practices JIT-9): the depth of field and the post family's CoC read it with the upscaler's de-jittered color. The
// jitter moved the geometry by "jitter" pixels, so the unjittered depth at a pixel is the jittered one at pixel + jitter, filtered
// bilinearly (clamped at the edges) from a copy of it.

#include "Includes/GameCBuffers.hlsl"

cbuffer DepthDejitter : register(b0)
{
   CB::DepthDejitterConstants constants;
};

Texture2D<float> jittered_depth : register(t0);

float main(float4 pos : SV_Position) : SV_Target0
{
   int2 size;
   jittered_depth.GetDimensions(size.x, size.y);
   const float2 texel = pos.xy + constants.jitter - 0.5;
   const int2 base = int2(floor(texel));
   const float2 weight = texel - base;
   const int2 p0 = clamp(base, 0, size - 1);
   const int2 p1 = clamp(base + 1, 0, size - 1);
   const float top = lerp(jittered_depth.Load(int3(p0.x, p0.y, 0)), jittered_depth.Load(int3(p1.x, p0.y, 0)), weight.x);
   const float bottom = lerp(jittered_depth.Load(int3(p0.x, p1.y, 0)), jittered_depth.Load(int3(p1.x, p1.y, 0)), weight.x);
   return lerp(top, bottom, weight.y);
}
