// Mass Effect (2007) UE3 FGammaCorrectionPixelShader, always the frame's last color pass: it reads the intermediate and
// writes the canvas the HUD blends onto. "UberRanThisFrame" tells whether the uber ran before it (it doesn't in
// elevators and loading scenes). See "Luma_ME1_Tonemap.hlsl".
#include "Luma_ME1_Tonemap.hlsl"

// All 13 interpolators declared in order, as linkage is by register (see "Luma_ME1_Tonemap.hlsl"). This pass reads
// only TEXCOORD0, the scene UV in v5.
void main(DGV_MAIN_SIGNATURE)
{
   // The original writes alpha 1 (UberPostProcessBlend writes -0.0), and this canvas' alpha is never read.
   o0 = float4(RunME1GammaCorrection(v5.xy), 1.0);
}
