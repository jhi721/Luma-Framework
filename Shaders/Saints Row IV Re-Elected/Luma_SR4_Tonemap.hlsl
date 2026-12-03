// Saints Row IV (2022 Re-Elected build) - Luma HDR replacements for the rl_hdr final composite.
//
// The game writes the final composite straight into the r8g8b8a8 swapchain; the PostProcess 2 diffusion DoF and the
// rl_prim_2d UI then run on that display-encoded image. So the output stays gamma-encoded
// (POST_PROCESS_SPACE_TYPE 0, 1.0 = paper white) and the Core display composition linearizes at present.
//
// Every rl_hdr final (exe technique names in brackets) first builds its scene input: distortion offsets from t4, a
// depth-of-field lerp towards the t3 blur by a t5 depth/focal weight, and in the "diffracted" techniques a sine wobble
// that splits the channels. Then Saints Row: The Third's grade, unchanged:
//   lerp(weightedRGB, scene, sat) * tint + bloom -> saturate(c / 1.49) -> 1.5u - 0.5u^3 -> vignette -> film grain ->
//   32^3 LUT read at sqrt(t) from a 256x128 atlas (8x4 slices, sliced by blue), or pow(1/2.2) without a LUT.
// The LUT is per game state (blended every frame by rl_lut_blend), so the vanilla result through the live LUT stays the
// colour reference and HDR only decides how much brighter it gets: the cubic shoulder continued along its own tangent
// past a pivot, as ONE scalar over the clamped vanilla output (the Mass Effect 2 filmic recovery construction).
// rl_hdr_09 0xED6DDA24 [final] (PostProcess 1/2), rl_hdr_10 0xD742C62C [final_no_lut], rl_hdr_08 0x966367E4
// [final_diffracted], rl_hdr_06 0x9F1F6557 [final_no_lut_diffracted]: that path.
// rl_hdr_05 0xC235DDDD [no_tonemapping] (PostProcess 0): no bloom, shoulder or LUT; the grain's saturate and the UNORM
// swapchain were its only clip.
// Left vanilla: rl_hdr_07 0xFEE7D6DC (no technique name, not seen; its Debug_bloom_buffer / Debug_lummap switches mark a
// debug view) and the whole rl_hdr_prince family (never loaded by the exe).
//
// The scene peak is the C-infinity max-channel rolloff's, which keeps RGB ratios, so hue and purity stay the LUT's. Nothing
// before it clamps to the peak and only the dither runs after it.

// clang-format off
// The order matters: the game-local Common defines the settings struct before the shared includes.
#include "Includes/Common.hlsl"
#include "../Includes/CInfinityRolloff.hlsl" // Tonemap::CInfinityRollOff::MaxChannel (the display map)
#include "../Includes/Reinhard.hlsl" // Reinhard::ReinhardPiecewise (highlights desaturation reference)
#include "../Includes/MacLeodBoynton.hlsl" // MacLeodBoynton::HueAndPurityEmulationBT2020
// clang-format on

#ifndef TONEMAP_TYPE
#define TONEMAP_TYPE 1
#endif

// The original shaders' bindings, which must stay identical.
cbuffer vc0 : register(b0)
{
   float4 Grain_params2 : packoffset(c1); // x grain amount, y colour grain amount, z vignette strength, w vignette power
   float Blur_scale : packoffset(c3.x);
   float3 Distortion_scale : packoffset(c4);
   float4 Blur_tint : packoffset(c5);
   float4 Near_clip_params : packoffset(c6); // x near, y far
   float4 Focal_params : packoffset(c7);     // x near blur end, y focus start, z focus end, w far blur start (x < y <= z < w, view depth)
   float2 Override_blur_percent : packoffset(c8);
   float Depth_map_scale : packoffset(c9.x);
   float Bloom_amount : packoffset(c11.x);
   float3 Signal_noise : packoffset(c12); // x frequency, y amplitude, z phase (diffracted techniques only)
}

cbuffer vc4 : register(b4)
{
   float2 Tint_saturation : packoffset(c0);
   float4 Tint_color : packoffset(c1);
}

SamplerState Base_samplerSampler : register(s0);
SamplerState Grain_textureSampler : register(s2);
SamplerState blurred_samplerSampler : register(s3);
SamplerState distortion_samplerSampler : register(s4);
SamplerState depth_samplerSampler : register(s5);
SamplerState Final_bloomSampler : register(s6);
SamplerState Lut_sampler_2dSampler : register(s8);
Texture2D<float4> Base_samplerTexture : register(t0);
Texture2D<float4> Grain_textureTexture : register(t2);
Texture2D<float4> blurred_samplerTexture : register(t3);
Texture2D<float4> distortion_samplerTexture : register(t4);
Texture2D<float4> depth_samplerTexture : register(t5);
Texture2D<float4> Final_bloomTexture : register(t6);
Texture2D<float4> Lut_sampler_2dTexture : register(t8);

// Saturation around the game's (0.30, 0.59, 0.11) weighted sum of the linear scene, then tint: the head of every rl_hdr final.
float3 SR4_ApplyTintSaturation(float3 scene)
{
   const float weightedRGB = dot(float3(0.3, 0.59, 0.11), scene);
   return lerp(weightedRGB, scene, Tint_saturation.x) * Tint_color.rgb;
}

// The vanilla cubic shoulder on the 1.49 clip, u = c / 1.49.
float SR4_Shoulder(float u)
{
   return 1.5 * u - 0.5 * u * u * u;
}
float3 SR4_Shoulder(float3 u)
{
   return 1.5 * u - 0.5 * u * u * u;
}

// The vanilla LUT read, transcribed from the disassembly: slice = floor(b * 31) picks one 32x32 tile in an 8x4 grid,
// red and green address it with a half-texel centre, and the next slice (capped at 31) is lerped by b's fraction.
// "index" must already be in [0, 1]: past it the tile maths walks into the neighbouring slice and row.
float3 SR4_SampleLUT(float3 index)
{
   const float slice = floor(index.b * 31.0);
   const float nextSlice = min(slice + 1.0, 31.0);
   const float2 tileUV = (index.rg * 31.0 + 0.5) * float2(1.0 / 256.0, 1.0 / 128.0);
   const float2 uv0 = float2(trunc(frac(slice * 0.125) * 8.0), trunc(slice * 0.125)) * float2(0.125, 0.25) + tileUV;
   const float2 uv1 = float2(trunc(frac(nextSlice * 0.125) * 8.0), trunc(nextSlice * 0.125)) * float2(0.125, 0.25) + tileUV;
   const float3 lut0 = Lut_sampler_2dTexture.Sample(Lut_sampler_2dSampler, uv0).rgb;
   const float3 lut1 = Lut_sampler_2dTexture.Sample(Lut_sampler_2dSampler, uv1).rgb;
   return lerp(lut0, lut1, index.b * 31.0 - slice);
}

// Linear BT.709 HDR (1.0 = paper white) -> the gamma-encoded post-process space, rolled off to the user's peak.
float3 SR4_DisplayMap(float3 hdrLinear, float2 uv)
{
   hdrLinear = IsNaN_Strict(hdrLinear) ? 0.0 : hdrLinear; // NaN -> 0; "x != x" can be compiled away
   hdrLinear = max(hdrLinear, 0.0);
   // Highlights Desaturation, as in Persona 5 Strikers: only the whitening (MacLeod-Boynton purity) of a per-channel Reinhard with
   // ceiling 5 and shoulder 1.5, identity below it, so the hue stays the LUT's. Skipped below the shoulder.
   [branch] if (LumaSettings.GameSettings.HighlightDechroma > 0.0)
   {
      const float3 color2020 = BT709_To_BT2020(hdrLinear);
      [branch] if (max3(color2020) > 1.5)
      {
         // fxc flags the early return of "MacLeodBoynton::SolvePurity()" as an uninitialized result (X4000)
#pragma warning(push)
#pragma warning(disable : 4000)
         hdrLinear = BT2020_To_BT709(MacLeodBoynton::HueAndPurityEmulationBT2020(color2020, Reinhard::ReinhardPiecewise(color2020, 5.0, 1.5),
                                                                                 0.0, LumaSettings.GameSettings.HighlightDechroma));
#pragma warning(pop)
      }
   }
   // Contrast, a power of relative luminance around mid gray, and saturation, a scale of the RGB residual from relative luminance.
   // They run here because the rolloff has no such parameters.
   const float contrast = LumaSettings.GameSettings.Contrast;
   [branch] if (contrast != 1.0)
   {
      hdrLinear *= pow(max(GetLuminance(hdrLinear, CS_BT709), FLT_MIN) / MidGray, contrast - 1.0);
   }
   [branch] if (LumaSettings.GameSettings.Saturation != 1.0)
   {
      hdrLinear = Saturation(hdrLinear, LumaSettings.GameSettings.Saturation, CS_BT709);
   }
   // Max-channel rolloff to the peak with strength 1, as in the sibling mods, which keeps paper white within 1%. The peak is kept at
   // or above paper white, since the rolloff needs it above its 0.18 anchor.
   const float paperWhite = max(LumaSettings.GamePaperWhiteNits, 1.0);
   hdrLinear = Tonemap::CInfinityRollOff::MaxChannel(hdrLinear, max(LumaSettings.PeakWhiteNits, paperWhite) / paperWhite, 0.18, 1.0);
   float3 encoded = SR4_EncodeOutput(hdrLinear);
   // Anti-banding dither, one step of the output quantizer: 10-bit BT.2020 PQ, as this path only runs in HDR (see "SR4_Output").
   // The composition scales this image by UIPaperWhite, so that is the PQ scale.
   [branch] if (LumaSettings.GameSettings.Dithering > 0.5)
   {
      ApplyOutputDithering(encoded, uv, true, LumaSettings.DisplayMode != 0, LumaSettings.UIPaperWhiteNits);
   }
   return encoded;
}

// The pass result: the vanilla SDR reference (TONEMAP_TYPE 0, SDR displays), or the HDR recovery of it through the display map.
float4 SR4_Output(float3 vanillaLinear, float recoveryGain, float2 uv, float alpha)
{
#if TONEMAP_TYPE >= 1
   // SDR displays keep the vanilla reference
   [branch] if (LumaSettings.DisplayMode == 1)
   {
      return float4(SR4_DisplayMap(vanillaLinear * recoveryGain, uv), alpha);
   }
#endif
   return float4(SR4_EncodeOutput(vanillaLinear), alpha);
}

// HDR recovery gain: how much brighter the clamped vanilla output gets, one scalar for all channels.
// The pivot is in u, the curve's own input. F'(p) = 1.5(1 - p^2), and the tangent's intercept F(p) - p F'(p) = p^3 is
// positive while F'' = -3u < 0, so every pivot in (0, 1) extends above the curve and the gain is >= 1. With no inflection
// the pivot only sets brightness: lower is brighter, up to SDR white 1.5x at the u -> 0 limit. We pivot at scene mid gray
// 0.18 (u 0.121), as Mass Effect 2 and RenoDX Zelda: Echoes of Wisdom: SDR white recovers 1.48x and a scene value of 10
// reaches ~9.9x paper white before the display map (0.35 gave 1.36x and 8.9x). The vignette and grain after the shoulder
// scale the vanilla output this multiplies, so they carry into the highlights.
float SR4_RecoveryGain(float3 u)
{
   const float pivot = 0.18 / 1.49;
   // The hottest channel is the one the per-channel shoulder compresses first; F is monotone, so max3(F(u)) == F(max3(u)).
   const float sourcePeak = max3(u);
   if (sourcePeak <= pivot)
      return 1.0;
   const float extended = SR4_Shoulder(pivot) + 1.5 * (1.0 - pivot * pivot) * (sourcePeak - pivot);
   // max(1, ...) holds "never darker than vanilla" through float rounding at the pivot, and turns NaN into vanilla.
   return max(1.0, extended / SR4_Shoulder(min(sourcePeak, 1.0)));
}

// The scene input every final starts from, in the pass's "TEXCOORD1" space (texcoord1.xy = screen UV): the distortion
// map's offsets, in the diffracted techniques a per-channel sine-wobbled split, then the DoF lerp towards the blur. The map is
// read as its 8-bit target stored it (see "SR4_SampleDistortionMap").
float4 SR4_SceneInput(float4 texcoord1, bool diffracted, out float2 uv)
{
   const float4 distortion = SR4_SampleDistortionMap(distortion_samplerTexture, texcoord1.xy);
   float4 scene;
   if (diffracted)
   {
      const float2 offset = floor(distortion.xy * 256.0) * (1.0 / 128.0) - 1.0;
      uv = offset * Distortion_scale.xy + texcoord1.xy;
      const float2 spread = offset * Distortion_scale.xy + 0.0005;
      const float wobble = Signal_noise.y * sin((texcoord1.y + Signal_noise.z) * Signal_noise.x * 3.141593) + (1.0 - distortion.w);
      scene = Base_samplerTexture.Sample(Base_samplerSampler, uv);
      scene.g = Base_samplerTexture.Sample(Base_samplerSampler, uv + 0.5 * float2(wobble * spread.x, (1.0 - distortion.w) * spread.y)).g;
      scene.b = Base_samplerTexture.Sample(Base_samplerSampler, uv + spread * wobble).b;
   }
   else
   {
      uv = (distortion.xy * 2.0 - (1.0 + 0.5 / 255.0)) * Distortion_scale.xy + texcoord1.xy; // bias bit-exact with vanilla's 0xBF804040
      scene = Base_samplerTexture.Sample(Base_samplerSampler, uv);
   }

   // DoF weight from view depth z: 1 outside [Focal.x, Focal.w], ramping from 1 to 0 over [x, y] and from 0 to 1
   // over [z, w], 0 in focus; then the distortion map's blur and the override floor.
   const float near = Near_clip_params.x;
   const float far = Near_clip_params.y;
   const float depth = depth_samplerTexture.Sample(depth_samplerSampler, uv).x * Depth_map_scale;
   const float z = min(max(near * far / (far - (far - near) * depth), 0.0), Override_blur_percent.y);
   const float4 f = Focal_params;
   float blur = 0.0;
   if (f.x < z && z < f.y)
      blur = (f.y - z) / (f.y - f.x);
   if (f.z < z && z < f.w)
      blur = 1.0 - (f.w - z) / (f.w - f.z);
   if (f.w < z || z < f.x)
      blur = 1.0;
   blur = max(max(blur, min(distortion.z * Blur_scale, 1.0)), Override_blur_percent.x);
   const float3 blurred = blurred_samplerTexture.Sample(blurred_samplerSampler, uv).rgb * Blur_tint.rgb;
   return float4(lerp(scene.rgb, blurred, blur), scene.a);
}

// Radial vignette and the two film grain layers the finals apply after the shoulder (or the tint, in no_tonemapping).
// The monochrome grain ends in a saturate in vanilla; the HDR no_tonemapping path passes "clampGrain" false.
// The user's Vignette / Film Grain Intensity scale the vignette strength (not its power) and both grain amounts.
float3 SR4_VignetteAndGrain(float3 color, float2 texcoord0, float4 texcoord1, bool clampGrain)
{
   const float2 centered = (texcoord1.xy - 0.5) * 2.0;
   color *= 1.0 - saturate(pow(length(centered), Grain_params2.w) * Grain_params2.z * LumaSettings.GameSettings.VignetteIntensity);
   const float grain = dot(Grain_textureTexture.Sample(Grain_textureSampler, texcoord1.zw).rgb, 1.0) - 1.0;
   color += max(color, 0.02) * grain * Grain_params2.x * LumaSettings.GameSettings.FilmGrainIntensity;
   color = clampGrain ? saturate(color) : max(color, 0.0);
   return color * (1.0 + Grain_params2.y * LumaSettings.GameSettings.FilmGrainIntensity * (Grain_textureTexture.Sample(Grain_textureSampler, texcoord0).rgb - 1.0));
}

// final / final_no_lut / final_diffracted / final_no_lut_diffracted. Returns the gamma-encoded colour; alpha is the
// scene's, as vanilla.
float4 SR4_TonemapFinal(float2 texcoord0, float4 texcoord1, bool diffracted, bool lut)
{
   float2 uv;
   const float4 scene = SR4_SceneInput(texcoord1, diffracted, uv);
   const float3 bloom = Final_bloomTexture.Sample(Final_bloomSampler, uv).rgb * Bloom_amount * LumaSettings.GameSettings.BloomIntensity * (1.0 / 3.0);
   const float3 u = (SR4_ApplyTintSaturation(scene.rgb) + bloom) * LumaSettings.GameSettings.Exposure * (1.0 / 1.49);
   const float3 curved = SR4_VignetteAndGrain(SR4_Shoulder(saturate(u)), texcoord0, texcoord1, true);
   float3 vanilla;
   if (lut)
   {
      const float3 index = sqrt(curved);
      // The LUT's identity returns its own index, so the grading fades out in the encoded space it was authored in.
      vanilla = gamma_to_linear(lerp(index, SR4_SampleLUT(index), LumaSettings.GameSettings.ColorGradingIntensity));
   }
   else
   {
      // The gamma 2.2 decode exactly inverts the vanilla pow(1/2.2), so the linear reference is the shoulder's output itself.
      vanilla = curved;
   }
   return SR4_Output(vanilla, SR4_RecoveryGain(u), texcoord1.xy, scene.a);
}

// no_tonemapping, see the header.
float4 SR4_TonemapNoPost(float2 texcoord0, float4 texcoord1)
{
   float2 uv;
   const float4 scene = SR4_SceneInput(texcoord1, false, uv);
   const float3 color = SR4_ApplyTintSaturation(scene.rgb) * LumaSettings.GameSettings.Exposure;
   return SR4_Output(SR4_VignetteAndGrain(color, texcoord0, texcoord1, TONEMAP_TYPE <= 0), 1.0, texcoord1.xy, scene.a);
}
