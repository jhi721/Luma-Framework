// Medal of Honor: Airborne UE3 FGammaCorrectionPixelShader (VS 0xA2F269CA), which writes the final LDR canvas in place of
// UberPostProcessBlend when "bAllowDepthOfField = False". The HDR replacement is in "Luma_MOHA_Tonemap.hlsl".
#include "Luma_MOHA_Tonemap.hlsl"

// This pass reads only TEXCOORD0, the scene UV in v5.
void main(DGV_MAIN_SIGNATURE)
{
   // The original writes alpha 1 (UberPostProcessBlend -0.0), never read either way (see "UberPost_0xB9548800").
   o0 = float4(RunMOHAGammaCorrection(v5.xy), 1.0);
}
