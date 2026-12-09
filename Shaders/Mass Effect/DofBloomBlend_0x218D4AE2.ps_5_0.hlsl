// Mass Effect (2007) UE3 DOFAndBloomBlend, the standalone DoF and bloom composite of chains without an uber
// (Space_PostProcess_DOF2, the default UI and thumbnail chains). It runs the vanilla mix ("ME1SceneMix") with the Luma
// glow, which only the uber composites otherwise, as the replaced gather drops the native glow. It leaves linear light
// and the depth in alpha for the gamma pass, which runs the HDR block itself on uber-less frames.
#include "Luma_ME1_Tonemap.hlsl"

// All 13 interpolators declared in order, as linkage is by register (see "Luma_ME1_Tonemap.hlsl").
void main(DGV_MAIN_SIGNATURE)
{
   float sceneDepth;
   const float4 mix = ME1SceneMix(v5.xy, v6.xy, sceneDepth);
   o0 = float4(mix.xyz * rcp(max(mix.w, 0.001)), sceneDepth);
}
