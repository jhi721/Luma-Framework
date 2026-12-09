// Dark Souls Remastered - textured UI pass (o0 = texture * COLOR0, SRC_ALPHA/INV_SRC_ALPHA onto the gamma canvas). It also draws the
// Bink movie (Video_0xBFAEA516.ps_4_0.hlsl) onto the canvas. The UNORM canvas clamped its output: the min/max below is that clamp
// exactly for UNORM textures (<= 1), so only an upgraded texture, the movie's, carries its AutoHDR highlights above 1 through.
// A tint above 1 still clips at 1 below the texture's own level, the alpha stays clamped (inverse source alpha).
// The library twins 0x5E93FEBC/0x27305ACC were not seen drawing the movie and keep the bytecode clamp (main.cpp).

SamplerState g_TextureSampler_s : register(s0);
Texture2D<float4> g_Texture : register(t0);

void main(float4 v0 : SV_Position0, float4 v1 : COLOR0, float2 v2 : TEXCOORD0, out float4 o0 : SV_Target0)
{
   const float4 color = g_Texture.Sample(g_TextureSampler_s, v2.xy);
   o0 = float4(min(max(0.0, color.rgb * v1.rgb), max(color.rgb, 1.0)), saturate(color.a * v1.a));
}
