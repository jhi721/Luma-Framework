// Yakuza Kiwami fx_dof0 (0x585BA5D7, DXIL SM 6.0): the DoF's first downsample (960x540). rgb = 3x3 box of the 4K scene (t0) plus its excess
// above the threshold c_ps_user[0].z (0.95) x the gain c_ps_user[0].w (1), a = the largest blur amount of the 5x5 depth (t1) taps.
// The vanilla 8-bit scene gave an excess of 0.05 at most, the fp16 one up to 1: only the excess reads the scene as vanilla stored it,
// the blurred color stays HDR.

#include "Includes/Common.hlsl"

Texture2D<float4> scene : register(t0);
Texture2D<float4> depth : register(t1);

SamplerState scene_sampler : register(s0);
SamplerState depth_sampler : register(s1);

cbuffer cb_user : register(b9)
{
   float4 c_ps_user[16] : packoffset(c000.x);
};

float4 main(
    linear float2 TEXCOORD : TEXCOORD,
    noperspective float4 SV_Position : SV_Position) : SV_Target
{
   float3 color = 0.0;
   float3 excess = 0.0;
   [unroll] for (int y = -2; y <= 2; y += 2)
   {
      [unroll] for (int x = -2; x <= 2; x += 2)
      {
         const float4 tap = YKR_FiniteScene(scene.Sample(scene_sampler, TEXCOORD, int2(x, y)));
         color += tap.rgb;
         // Mapped after the bilinear filter: the excess is too small for the difference to show
         excess += saturate(YKR_VanillaScene(tap).rgb - c_ps_user[0].z);
      }
   }

   float blur = 0.0;
   [unroll] for (int j = -2; j <= 2; j++)
   {
      [unroll] for (int i = -2; i <= 2; i++)
      {
         const float view_depth = -c_ps_user[0].y / (depth.Sample(depth_sampler, TEXCOORD, int2(i, j)).x + c_ps_user[0].x);
         blur = max(blur, saturate(c_ps_user[1].y - view_depth * c_ps_user[1].x));
      }
   }
   return float4((color + excess * c_ps_user[0].w) / 9.0, blur);
}
