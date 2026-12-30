// Yakuza: Like a Dragon - the UI's "texture * color + color" shader (exe embedded). The sum can pass 1: we clamp it, as the vanilla UNORM
// target did before the blend.
Texture2D<float4> t0 : register(t0);
SamplerState s0_s : register(s0);

void main(float4 v0 : COLOR0, float4 v1 : COLOR1, float2 v2 : TEXCOORD0, out float4 o0 : SV_Target0)
{
   const float4 color = t0.Sample(s0_s, v2);
   o0 = saturate(float4(v0.rgb * color.rgb + v1.rgb, v0.a * color.a));
}
