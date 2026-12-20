// Yakuza Kiwami ps_ccr________________ (0x99116E8E, DXIL SM 6.0): the color correct of a stage without any grade, a plain copy with alpha 1. It is
// also the bytecode of ps_texture_a255, so main.cpp flags the color correct's draw (LumaData.CustomData1), which maps the scene to the display
// as the other permutations do. Every other draw is unchanged.

#include "Includes/ColorCorrect.hlsl"

Texture2D<float4> s0_t : register(t0);
SamplerState s0_s : register(s0);

float4 main(linear float2 TEXCOORD : TEXCOORD) : SV_Target
{
   const float4 scene = float4(s0_t.Sample(s0_s, TEXCOORD).rgb, 1.0);
   if (LumaData.CustomData1 == 0u)
   {
      return scene;
   }
   const float4 vanilla_graded = YKR_ColorCorrectScene(scene);
   ykr_color_correct_compressed = YKR_ColorCorrectHDR();
   return YKR_ColorCorrectOutput(vanilla_graded, YKR_ColorCorrectScene(scene));
}
