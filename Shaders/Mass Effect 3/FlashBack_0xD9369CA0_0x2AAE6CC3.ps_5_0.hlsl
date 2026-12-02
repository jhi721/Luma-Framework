// Mass Effect 3 (2012) - flashback feedback material (FlashBack_FB_Mat, FB_Flashback chain; base game, Leviathan, Omega).
// See Includes/FXMaterial.hlsl. Rows: c3 = (Color_Burn, time, time * 2, FilmGrain).
#include "Includes/FXMaterial.hlsl"

// Everything after the burn and vignette: film grain, half desaturation, a slightly warm tint. Linear in "c".
float3 FlashBackGrade(float3 c, float3 grain)
{
   const float3 grained = lerp(c, c * grain, PsConstants[11].w);
   return lerp(grained, dot(grained, float3(0.3, 0.59, 0.11)), 0.5) * float3(1.0, 1.0, 0.9);
}

void main(DGV_MAIN_SIGNATURE)
{
   const float3 grain = ApplyDgvMask(Tex1.Sample(Sampler1, FX_GrainUV(v5.xy, PsConstants[11].z)), 1).xyz + 0.8;
   const float vignette = FX_RoundVignette(v5.xy);
   const float3 sceneHDR = FX_PixelSceneHDR(v10);
   const float3 scene = saturate(sceneHDR);
   const float3 vanilla = FlashBackGrade(vignette * FX_FilmBurn(scene, PsConstants[11].x), grain) + PsConstants[8].xyz;
   // The excess skips the burn: it takes only the linear path vanilla gives the scene.
   o0 = FX_Output(vanilla, FlashBackGrade(vignette * (sceneHDR - scene), grain), FX_Alpha(v10));
}
