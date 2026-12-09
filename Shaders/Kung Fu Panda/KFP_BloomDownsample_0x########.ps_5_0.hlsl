// Hashes registered from C++ ("redirected_shader_hashes"): originally 0xE95AFB2C.
// Kung Fu Panda: the bloom chain's 16-tap box (Game.exe VA 0x931160, dgVoodoo 2.87.6 -> ps_5_0 0xE95AFB2C, 2.81.3 -> ps_4_0
// 0xF023D534), transcribed from the translation. It downsamples the scene copy (1280x720 -> 320x192) for the bright pass, and upsamples
// the blurred bloom back. Each tap is saturated first: the scene copy was UNORM in vanilla, its fp16 mirror goes above 1, and the
// average of unclamped taps (clamped only by the target) bloomed more around small highlights than vanilla's average of clamped ones.
// The bright pass reads only this output (already <= 1), so it keeps its original shader and output clamp ("SATURATE").

#include "../Includes/DgVoodoo.hlsl"

cbuffer cb3 : register(b3)
{
   float4 cb3[77]; // dgVoodoo state: [44]/[45] t0's masks
}

cbuffer cb4 : register(b4)
{
   float4 cb4[236]; // D3D9 constants at c<N> = cb4[N + 8]: c0-c15 the 16 tap offsets
}

Texture2D<float4> t0 : register(t0);
SamplerState s0_s : register(s0);

void main(DGV_MAIN_SIGNATURE)
{
   float4 sum = 0.0;
   [unroll] for (int i = 0; i < 16; i++)
   {
      sum += saturate(ApplyDgvMask(t0.Sample(s0_s, v5.xy + cb4[8 + i].xy), cb3[44], cb3[45]));
   }
   o0 = sum * 0.0625;
}
