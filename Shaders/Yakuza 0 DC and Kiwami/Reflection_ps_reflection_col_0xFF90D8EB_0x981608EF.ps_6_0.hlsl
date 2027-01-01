// Yakuza Kiwami ps_reflection_col (0xFF90D8EB, DXIL SM 6.0): the scene copy (1024x512) the puddles reflect, alpha = a fade at its borders.
// main.cpp upgrades the targets of that size to fp16 for the focus blur (see ps_focus_blur_pass1 0x3659FB11). The reflections keep the vanilla
// 8-bit one's clamp, which also dropped NaN.

Texture2D<float4> scene : register(t0);

SamplerState scene_sampler : register(s0);

float4 main(
    linear float4 COLOR : COLOR,
    linear float2 TEXCOORD : TEXCOORD) : SV_Target
{
   const float2 borders = min(saturate(TEXCOORD * 20.0), saturate((1.0 - TEXCOORD) * 20.0));
   return float4(saturate(scene.Sample(scene_sampler, TEXCOORD).rgb), min(borders.x, borders.y));
}
