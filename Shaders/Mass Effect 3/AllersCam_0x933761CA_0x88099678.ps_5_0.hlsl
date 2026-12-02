// Mass Effect 3 (2012) - Diana Allers' camera feed material (PP_AllersCam_MAT, Normandy cabin interviews).
// See Includes/FXMaterial.hlsl. Rows: c3 = Color, c4-c6 = panning time offsets, c7.w = ScanLines, c8.z = Cloud,
// c8.w = Color_Burn, c9 = (Border, time * 2, Noise, Desaturation), c10.x = Intensity.
#include "Includes/FXMaterial.hlsl"

// Everything after the burn and vignette: film grain, desaturation, then the cloud/scan line/noise overlay, Color and
// Intensity. Linear in "c".
float3 AllersCamGrade(float3 c, float3 grain, float3 overlay)
{
   const float3 grained = c * grain;
   const float3 desaturated = lerp(grained, dot(grained, float3(0.3, 0.59, 0.11)), PsConstants[17].w);
   return desaturated * overlay * PsConstants[11].xyz * (PsConstants[18].x * float3(1.0, 1.0, 0.9));
}

void main(DGV_MAIN_SIGNATURE)
{
   const float vignette = FX_RoundVignette(v5.xy) + PsConstants[17].x;
   const float3 grain = PsConstants[17].z * ApplyDgvMask(Tex4.Sample(Sampler4, FX_GrainUV(v5.xy, PsConstants[17].y)), 4).xyz + 0.8;
   const float4 cloud = ApplyDgvMask(Tex3.Sample(Sampler3, v5.xy + PsConstants[14].xy), 3);
   const float3 scanLines = ApplyDgvMask(Tex2.Sample(Sampler2, v5.xy + PsConstants[13].xy), 2).xyz;
   const float3 noise = ApplyDgvMask(Tex1.Sample(Sampler1, v5.xy * float2(1.0, 0.1) + PsConstants[12].xy), 1).xyz;
   const float3 overlay = cloud.xyz * (cloud.w * PsConstants[16].z) + PsConstants[15].w * scanLines + noise * 0.2;

   const float3 sceneHDR = FX_PixelSceneHDR(v10);
   const float3 scene = saturate(sceneHDR);
   const float3 vanilla = AllersCamGrade(vignette * FX_FilmBurn(scene, PsConstants[16].w), grain, overlay) + PsConstants[8].xyz;
   // The excess skips the burn: it takes only the linear path vanilla gives the scene.
   o0 = FX_Output(vanilla, AllersCamGrade(vignette * (sceneHDR - scene), grain, overlay), FX_Alpha(v10));
}
