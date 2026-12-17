// Dark Souls Remastered - the five Fil_HDR tonemap variants (see "redirected_shader_hashes" in main.cpp): the linear scene
// (R11G11B10) to the gamma 2.2 (a pure power) encoded BGRA8 canvas. 0xF87B3349 Fil_HDR_PBL_ColAdj is the live one, the rest are
// library variants, not seen live.
// PBL: scene + bloom, exposure, a tone curve, saturate, gamma 2.2. Without it there is no curve and no gamma: saturate(c56.z scene)
// plus the bloom, taken as encoded like the other variants' output.
// ColAdj: the t3 layer, the bloom weight lerped by the bloom's alpha (depth factor) and the affine encoded-space grade.
// Menu: Hable from literals, with no cbuffer, exposure, bloom, grade or grain.
// HDR: the same chain with the operator extended (Hable along its tangent above its inflection, Reinhard above mid gray) and max(0)
// for the saturate; SDR displays: the vanilla operator with a shoulder for its clamps (see "TonemapToCanvas").
#include "Includes/Common.hlsl"
#include "Includes/Tonemap.hlsl"

#if _E964A312 || _F87B3349
#define FIL_PBL 1
#else
#define FIL_PBL 0
#endif

#if _1A35C7A1 || _F87B3349
#define FIL_COLADJ 1
#else
#define FIL_COLADJ 0
#endif

#if _58B16D09
#define FIL_MENU 1
#else
#define FIL_MENU 0
#endif

SamplerState gSMP_0Sampler_s : register(s0);
Texture2D<float4> gSMP_0 : register(t0); // scene, linear
#if !FIL_MENU
SamplerState gSMP_1Sampler_s : register(s1);
SamplerState gSMP_2Sampler_s : register(s2);
Texture2D<float4> gSMP_1 : register(t1); // bloom, .w = depth factor (ColAdj)
Texture2D<float4> gSMP_2 : register(t2); // film grain noise (wrap)
#endif
#if FIL_COLADJ
SamplerState gSMP_3Sampler_s : register(s3);
Texture2D<float4> gSMP_3 : register(t3);
#endif
#if FIL_PBL && FIL_COLADJ
SamplerState gSMP_5Sampler_s : register(s5);
Texture2D<float4> gSMP_5 : register(t5); // 1x1 adapted luminance
#endif

#if FIL_MENU
void main(float4 v0 : SV_Position0, float2 v1 : TEXCOORD1, out float4 o0 : SV_Target0)
#else
void main(float4 v0 : SV_Position0, float4 v1 : TEXCOORD1, out float4 o0 : SV_Target0)
#endif
{
   float4 sdrEncoded;
   float3 hdrEncoded;
   float3 hueReferenceEncoded; // See "TonemapToCanvas"

#if FIL_MENU
   const float4 scene = gSMP_0.Sample(gSMP_0Sampler_s, v1.xy);
   const float3 exposed = scene.rgb * LumaSettings.GameSettings.Exposure;
   // The live cb0's values
   const float4 abcd = float4(0.1, 0.3, 0.1, 0.25);
   const float2 ef = float2(0.02, 0.3);
   const float white = 4.0;
#elif FIL_PBL && FIL_COLADJ
   const float4 bloom = gSMP_1.Sample(gSMP_1Sampler_s, v1.xy);
   const float bloomWeight = lerp(DL_FREG_056.x, DL_FREG_071.y, saturate(bloom.w));
   const float3 bloomTerm = bloomWeight * max(0.000001, bloom.rgb) * LumaSettings.GameSettings.BloomIntensity;
   const float3 scene = max(0.000001, gSMP_0.Sample(gSMP_0Sampler_s, v1.xy).rgb) + bloomTerm + DL_FREG_056.y * gSMP_3.Sample(gSMP_3Sampler_s, v1.xy).rgb;
   const float adaptedLuminance = clamp(gSMP_5.Sample(gSMP_5Sampler_s, 0.5).x, DL_FREG_056.z, DL_FREG_056.w);
   const float3 exposed = scene * ExposureScale(adaptedLuminance);
#elif FIL_PBL
   const float4 scene = gSMP_0.Sample(gSMP_0Sampler_s, v1.xy);
   const float4 bloom = gSMP_1.Sample(gSMP_1Sampler_s, v1.xy);
   // A fixed exposure (c54.x / c56.z): the original routes it through the BT.709 relative luminance and back, which cancels
   const float3 exposed = (scene.rgb + DL_FREG_056.x * bloom.rgb * LumaSettings.GameSettings.BloomIntensity) * ExposureScale(DL_FREG_056.z);
#endif

#if FIL_PBL || FIL_MENU
#if !FIL_MENU
   const float4 abcd = DL_FREG_055;
   const float2 ef = DL_FREG_054.zw;
   const float white = DL_FREG_054.y;
#endif
#if FIL_COLADJ
   float3 sdr;
   float3 hdr;
   float3 hueReference;
   // The operator picked by c57.x
   switch (uint(DL_FREG_057.x))
   {
   case 0:
      sdr = Hable(exposed, abcd, ef, white);
      hdr = sdr;
      [branch] if (IsHdr())
      {
         hdr = HableExtended(exposed, sdr, abcd, ef, white);
      }
      hueReference = sdr;
      break;
   case 1:
      sdr = LuminanceReinhard(exposed, 0.0, false);
      hdr = LuminanceReinhard(exposed, 0.0, IsHdr());
      hueReference = hdr;
      break;
   case 2:
      sdr = LuminanceReinhard(exposed, 1.0 / sqr(white), false);
      hdr = LuminanceReinhard(exposed, 1.0 / sqr(white), IsHdr());
      hueReference = hdr;
      break;
   default:
      sdr = float3(1.0, 0.0, 1.0);
      hdr = sdr;
      hueReference = sdr;
      break;
   }
   // Alpha = BT.601 luma of the encoded output (FXAA's input), set after the grain
   sdrEncoded = float4(ApplyColorGrading(linear_to_gamma(saturate(sdr))), 0.0);
   hdrEncoded = ApplyColorGrading(linear_to_gamma(max(0.0, hdr)));
   hueReferenceEncoded = ApplyColorGrading(linear_to_gamma(max(0.0, hueReference)));
#else
   const float3 sdr = Hable(exposed, abcd, ef, white);
#if FIL_MENU
   sdrEncoded = float4(linear_to_gamma(saturate(sdr)), scene.a);
#else
   sdrEncoded = float4(linear_to_gamma(saturate(sdr)), saturate(scene.a + DL_FREG_056.x * bloom.a));
#endif
   float3 hdr = sdr;
   [branch] if (IsHdr())
   {
      hdr = HableExtended(exposed, sdr, abcd, ef, white);
   }
   hdrEncoded = linear_to_gamma(max(0.0, hdr));
   hueReferenceEncoded = linear_to_gamma(max(0.0, sdr));
#endif
#elif FIL_COLADJ
   const float3 scene = DL_FREG_056.z * gSMP_0.Sample(gSMP_0Sampler_s, v1.xy).rgb * LumaSettings.GameSettings.Exposure;
   const float4 bloom = gSMP_1.Sample(gSMP_1Sampler_s, v1.xy);
   const float3 layers = lerp(DL_FREG_056.x, DL_FREG_071.y, bloom.w) * bloom.rgb * LumaSettings.GameSettings.BloomIntensity + DL_FREG_056.y * gSMP_3.Sample(gSMP_3Sampler_s, v1.xy).rgb;
   const float3 sdr = saturate(scene) + layers;
   // The grade's w row is the alpha
   sdrEncoded = float4(ApplyColorGrading(sdr), mul(float4(sdr, 1.0), DL_FREG_062).w);
   hdrEncoded = ApplyColorGrading(max(0.0, scene) + layers);
   hueReferenceEncoded = hdrEncoded;
#else
   const float4 bloom = gSMP_1.Sample(gSMP_1Sampler_s, v1.xy);
   const float4 scene = gSMP_0.Sample(gSMP_0Sampler_s, v1.xy);
   const float3 scaled = DL_FREG_056.z * scene.rgb * LumaSettings.GameSettings.Exposure;
   const float3 bloomTerm = DL_FREG_056.x * bloom.rgb * LumaSettings.GameSettings.BloomIntensity;
   sdrEncoded = float4(saturate(scaled) + bloomTerm, saturate(scene.a) + DL_FREG_056.x * bloom.a);
   hdrEncoded = max(0.0, scaled) + bloomTerm;
   hueReferenceEncoded = hdrEncoded;
#endif

#if !FIL_MENU
   ApplyFilmGrain(gSMP_2.Sample(gSMP_2Sampler_s, v1.zw), sdrEncoded, hdrEncoded, hueReferenceEncoded);
#endif

   o0.rgb = TonemapToCanvas(sdrEncoded.rgb, hdrEncoded, hueReferenceEncoded, v1.xy);
#if FIL_PBL && FIL_COLADJ
   o0.a = saturate(dot(sdrEncoded.rgb, float3(0.299, 0.587, 0.114)));
#else
   o0.a = saturate(sdrEncoded.a);
#endif
}
