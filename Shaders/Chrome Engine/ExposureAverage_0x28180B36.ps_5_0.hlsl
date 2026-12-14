// Chrome Engine (Dead Island DE, Riptide DE, Dying Light): avg.mat (render_loop.ppfx), the auto exposure: averages a 4x4 grid of
// LUM_16x16 (metered scene luminance), eases the last exposure (LUM_16x16_PRV at t1) toward target / average in an x^(1/8) space and
// clamps it to the game's range, into the 1x1 exposure the glow and the tonemap read. main.cpp reads t1 at this draw
// ("SHADER_HASH_EXPOSURE_AVERAGE"). With Luma's HDR lighting (see SCENE_SPECULAR_MAX) small glints and lights meter far brighter
// than in vanilla and darken the whole frame: Auto Exposure Clamp rolls each sample off to 10 (RenoDX's Dying Light mod, its
// "Clamp Autoexposure"). Otherwise the stock shader.
#include "Includes/Common.hlsl"

Texture2D<float4> s_luminance : register(t0);         // LUM_16x16
Texture2D<float4> s_previous_exposure : register(t1); // LUM_16x16_PRV texel (0, 0)
SamplerState s_luminance_sampler : register(s0);
SamplerState s_previous_exposure_sampler : register(s1);

cbuffer cb0 : register(b0)
{
   // x: 1 - e^x is this frame's blend weight, y = target luminance, z = min exposure, w = max exposure
   float4 cb0[1];
}

void main(float4 v0 : SV_POSITION0, out float o0 : SV_TARGET0)
{
   float average = 0.0;
   [unroll] for (int y = 0; y < 4; y++)
   {
      [unroll] for (int x = 0; x < 4; x++)
      {
         float luminance = s_luminance.Sample(s_luminance_sampler, float2(0.03125 + 0.0625 * x, 0.03125 + 0.0625 * y)).x;
#if TONEMAP_TYPE >= 1
         if (LumaSettings.GameSettings.AutoExposureClamp != 0.0)
         {
            luminance = Neutwo(luminance, 10.0);
         }
#endif
         // Vanilla skips NaN samples
         if (luminance * luminance >= 0.0)
         {
            average += luminance * 0.0625;
         }
      }
   }
   const float target_exposure = cb0[0].y / average;
   const float previous_exposure = s_previous_exposure.Sample(s_previous_exposure_sampler, float2(0, 0)).x;
   const float previous_eighth_root = exp2(0.125 * log2(abs(previous_exposure)));
   const float target_eighth_root = exp2(0.125 * log2(abs(target_exposure)));
   const float blend = 1.0 - exp2(1.44269502 * cb0[0].x);
   float exposure = abs((target_eighth_root - previous_eighth_root) * blend + previous_eighth_root);
   exposure *= exposure;
   exposure *= exposure;
   exposure *= exposure;
   exposure = min(cb0[0].w, max(cb0[0].z, exposure));
   // Vanilla writes 0 for a NaN previous exposure
   o0 = previous_exposure * previous_exposure >= 0.0 ? exposure : 0.0;
}
