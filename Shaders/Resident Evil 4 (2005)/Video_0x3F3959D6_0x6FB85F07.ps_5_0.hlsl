// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings (VideoAutoHDR*) before the shared Settings.hlsl, keep FIRST
// clang-format on
#include "../Includes/DgVoodoo.hlsl"

// Resident Evil 4 (2005) Sofdec movie pass (bio4.exe HLSL at file offsets 0x7a6218 / 0x7a9d90, compiled at runtime; dgVoodoo 2.87.6 ->
// ps_5_0 0x3F3959D6, 2.81.3 -> ps_4_0 0x6FB85F07, both seen live): planar Y'CbCr to R'G'B' into the back buffer, with the decoder's alpha and depth paths.
// Transcribed from the translated disassembly. This translation has no alpha or depth plane bound: dgVoodoo folded both samples to 0.
// Then the vanilla clamp, which the 8 bit back buffer gave and its fp16 mirror doesn't, and a light PumboAutoHDR. The movie goes
// through the rest of the frame as the scene does (color filter, display map in the present blit).

cbuffer cb3 : register(b3)
{
   float4 cb3[77]; // dgVoodoo state: the texture masks, one (and, or) pair per sampler, s0 at 44/45
}

cbuffer cb4 : register(b4)
{
   float4 cb4[236]; // D3D9 constants: c0..c3 at [8..11] (depth near/far, alpha key range), the bools b0..b3 at [232], b4..b5 at [233] (tested as bits, like the translation's if_nz)
}

Texture2D<float4> t0 : register(t0); // Y'
Texture2D<float4> t1 : register(t1); // Cb
Texture2D<float4> t2 : register(t2); // Cr
SamplerState s0_s : register(s0);
SamplerState s1_s : register(s1);
SamplerState s2_s : register(s2);

// The alpha and depth planes of this translation (no texture bound)
static const float kAlphaPlane = 0.0;
static const float kDepthPlane = 0.0;

// The custom conversion's color difference expansion: a third of the slope up to 24/255, then 1.154 from 8/255
float ExpandColorDifference(float c)
{
   const float excess = abs(c) - 0.094118;
   return (excess >= 0.0) ? ((excess * 1.153846 + 0.031373) * sign(c)) : (c * 0.333333);
}

void main(DGV_MAIN_SIGNATURE, out float oDepth : SV_DEPTH)
{
   float y_prime = ApplyDgvMask(t0.Sample(s0_s, v5.xy), cb3[44], cb3[45]).x;
   const float cb = ApplyDgvMask(t1.Sample(s1_s, v5.xy), cb3[46], cb3[47]).x - 0.501961;
   const float cr = ApplyDgvMask(t2.Sample(s2_s, v5.xy), cb3[48], cb3[49]).x - 0.501961;

   // Alpha: the alpha plane (keyed in 3 steps, or expanded from limited range), or a key on Y' between c2 and c3
   float alpha = 1.0;
   if (asuint(cb4[232].y) != 0)
   {
      const float key_low = y_prime - cb4[10].x;
      const float key_high = cb4[11].x - y_prime;
      const float key_range = DgVoodooRcp(cb4[11].x - cb4[10].x);
      if (asuint(cb4[232].w) != 0)
      {
         const float2 steps = float2(0.158293, 0.434464) - (kAlphaPlane - 0.062745);
         alpha = (steps.x >= 0.0) ? 0.0 : ((steps.y >= 0.0) ? 0.5 : 1.0);
      }
      else if (asuint(cb4[233].x) != 0)
      {
         alpha = (key_low >= 0.0) ? ((key_high >= 0.0) ? (key_range * ((cb4[11].x - cb4[10].x) - key_low)) : 0.0) : 1.0;
      }
      else if (asuint(cb4[233].y) != 0)
      {
         alpha = (key_low >= 0.0) ? ((key_high >= 0.0) ? (key_low * key_range) : 1.0) : 0.0;
      }
      else
      {
         alpha = (kAlphaPlane - 0.062745) * 1.164384;
      }
   }

   // Depth: the depth plane between c0 and c1
   oDepth = 0.0;
   if (asuint(cb4[232].z) != 0)
   {
      const float4 steps = kDepthPlane + float4(-0.0625, -0.092821, -0.119774, -0.817166);
      float depth = (steps.x * 1.164 - 0.066667) * 1.237864 * (cb4[9].x - cb4[8].x) + cb4[8].x;
      depth = (steps.w >= 0.0) ? ((kDepthPlane - 0.871071 >= 0.0) ? 1.0 : cb4[9].x) : depth;
      depth = (steps.z >= 0.0) ? depth : cb4[8].x;
      oDepth = (steps.y >= 0.0) ? depth : 0.0;
   }

   float3 rgb;
   if (asuint(cb4[232].x) != 0)
   {
      // The custom conversion: a piecewise expansion of Y' and of the color differences
      const float4 steps = y_prime + float4(-0.062745, -0.690196, -0.752941, -0.282353);
      float y_expanded = (steps.z >= 0.0) ? (steps.z * 2.0 + 0.470588) : steps.w;
      y_expanded = (steps.y >= 0.0) ? y_expanded : (steps.x * 0.5 + 0.094118);
      y_expanded = (steps.x >= 0.0) ? y_expanded : (y_prime * 1.5);
      const float cb_expanded = ExpandColorDifference(cb);
      const float cr_expanded = ExpandColorDifference(cr);
      rgb.r = cr_expanded * 1.3656 + (cb_expanded * -0.0025 + y_expanded);
      rgb.g = cr_expanded * -0.6998 + (cb_expanded * -0.3336 + y_expanded);
      rgb.b = cr_expanded * -0.0061 + (cb_expanded * 1.7318 + y_expanded);
   }
   else
   {
      // BT.601 limited range; with b3 the Y' plane is taken as it is
      if (asuint(cb4[232].w) == 0)
      {
         y_prime = (y_prime - 0.062745) * 1.164384;
      }
      rgb.r = cr * 1.596027 + y_prime;
      rgb.g = cr * -0.812813 + (cb * -0.391607 + y_prime);
      rgb.b = cb * 2.017232 + y_prime;
   }

   rgb = saturate(rgb);
   rgb = linear_to_gamma(VideoAutoHDR(gamma_to_linear(rgb), LumaSettings.DisplayMode == 1 && LumaSettings.GameSettings.VideoAutoHDREnable > 0.5, LumaSettings.GameSettings.VideoAutoHDRBoost, LumaSettings.GamePaperWhiteNits));
   o0 = float4(rgb, saturate(alpha));
}
