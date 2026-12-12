// Chrome Engine, Dying Light only: game_saturation.mat, the pass of the game's saturation option. It runs every frame after the
// post grade, on the upgraded 1_RGBA8_SRGB_A copy, and lerps each channel away from the plain RGB average by cb0[0].x.
// Vanilla saturated all 4 outputs (mad_sat), which clipped the HDR frame at 1. Here only the vanilla lower clip remains on rgb:
// the frame is display mapped at the final copy (FinalCopy_0x096C74CA_0x558540C8), which also emulates the clip in vanilla mode.
Texture2D<float4> s_tex : register(t0);
SamplerState s_tex_sampler : register(s0);

cbuffer CONST : register(b0)
{
   float4 saturation : packoffset(c0); // x = GAME_SATURATION
}

void main(float4 v0 : SV_POSITION0, float2 uv : TEXCOORD0, out float4 o0 : SV_TARGET0)
{
   float4 color = s_tex.Sample(s_tex_sampler, uv);
   float rgb_average = (color.r + color.g + color.b) / 3.0;
   o0.rgb = max(0.0, rgb_average + saturation.x * (color.rgb - rgb_average));
   // Alpha keeps the vanilla clip (as RenoDX's DL mod does); it also lerps around the rgb average
   o0.a = saturate(rgb_average + saturation.x * (color.a - rgb_average));
}
