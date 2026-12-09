// Mass Effect 2 (2010) HDR tonemap, split across the two colour passes that end a frame. The uber display-maps and
// encodes, so the canvas between the two holds vanilla's gamma domain for the feedback materials the player chain draws
// there (see "Includes/FXMaterial.hlsl"). The BioSceneEffect material then decodes, vignettes and contains the
// vignette's white point to peak. "Luma_ME2_DisplayMap.hlsl" finishes material-less frames, and FGammaCorrection, never
// yet seen drawing, handles whichever of those ran before it.

// clang-format off
// The order matters, so don't sort: the game-local "Common.hlsl" goes first, or GameSettings resolves to the empty dummy.
#include "Includes/Common.hlsl"             // game-local: defines LumaGameSettings before the LumaSettings cbuffer
#include "../Includes/Color.hlsl"
#include "../Includes/DICE.hlsl"            // DefaultDICESettings (ME2_ContainToPeak)
#include "../Includes/GammaCanvasDisplayMap.hlsl" // GammaCanvasDisplayMap
// clang-format on

#include "Includes/GameBindings.hlsl" // b3/b4, the dgVoodoo masks, ApplyDgvMask, PowUE3

// 1 (the default) takes the extended native grade, or the filmic permutation's scalar-gain recovery, through
// "GammaCanvasDisplayMap" (MacLeod-Boynton hue emulation and the C-infinity rolloff) on HDR displays, while SDR displays
// keep the vanilla grade. 0 keeps the vanilla clamped SDR grade everywhere.
#ifndef TONEMAP_TYPE
#define TONEMAP_TYPE 1
#endif

// Set by the UberPost file for its filmic hashes: that permutation runs the native filmic curve before the grade.
#ifndef ME2_UBER_FILMIC
#define ME2_UBER_FILMIC 0
#endif

// Set by the Material file for its grain hashes: that permutation adds native film grain.
#ifndef ME2_MATERIAL_GRAIN
#define ME2_MATERIAL_GRAIN 0
#endif

// ---------------------------------------- Shared ----------------------------------------

// The closing guard for anything stored in the fp16 canvas, two contracts in one place. NaN becomes 0: the recovery,
// the encode and the dither can each emit NaN, which reads back black from the canvas (a bit test, as the compiler folds
// "x != x" away). Negative becomes 0 as gamut containment, not sanitizing: every SDR path is non-negative by
// construction, but the HDR display map's MacLeod-Boynton return from BT.2020 (none of 20000 sampled hard-clip
// highlights went negative, but it's not guaranteed) and a saturation above 1 can leave negative channels, as can the
// material's signed grain and offset after its encode and the signed dither near black.
float3 Sanitize(float3 c)
{
   c = IsNaN_Strict(c) ? 0.0 : c;
   return max(0.0, c);
}

#if TONEMAP_TYPE >= 1
// The HDR display map with the user's contrast, saturation and highlights desaturation (see "GammaCanvasDisplayMap"):
// the vanilla clip's hue turn, then the C-infinity rolloff to the peak. Called by the uber (so the canvas after it is
// display-referred, as vanilla's was) and by FGammaCorrection on a raw scene. Takes and returns linear BT.709,
// 1 = paper white, and reads no cb4 row, so any pass can call it. "hueEmulation" is 0 where the input already carries
// the clip's hue turn (the filmic uber's per-channel curve), 1 otherwise.
float3 MapME2ToDisplay(float3 sceneHDR, float hueEmulation)
{
   return GammaCanvasDisplayMap(sceneHDR, LumaSettings.GameSettings.Contrast, LumaSettings.GameSettings.Saturation, LumaSettings.GameSettings.HighlightsDesaturation, hueEmulation);
}

// DICE's beyond-peak step, run alone, for a gain applied after the map: the material's vignette, whose white point
// lifts blue x1.39 in linear. It desaturates over-peak channels toward white, and no hue restore follows it to undo
// that. Linear in and out.
float3 ME2_ContainToPeak(float3 mapped)
{
   // Paper and peak white, 1 = 80 nits, through the "Settings.hlsl" accessors (they carry the HDR_TONEMAP_* overrides and the
   // devkit white level). Floored, as there is no unset fallback outside DEVELOPMENT and this divides by paper white.
   const float paperWhite = max(GamePaperWhiteNits, 1.0) / sRGB_WhiteLevelNits;
   const float peakWhite = max(PeakWhiteNits, paperWhite * sRGB_WhiteLevelNits) / sRGB_WhiteLevelNits;
   const DICESettings ds = DefaultDICESettings(DICE_TYPE_BY_LUMINANCE_PQ_CORRECT_CHANNELS_BEYOND_PEAK_WHITE);
   const float smoothing = ds.GamutMappingSmoothing >= 0.0 ? ds.GamutMappingSmoothing : 1.0 - ds.ShoulderStart; // as DICE
   return BT2020_To_BT709(CorrectOutOfRangeColor(BT709_To_BT2020(mapped) * paperWhite, ds.Mirrored, true, ds.DesaturationVsDarkeningRatio, peakWhite, smoothing, ds.ProcessingColorSpace) / paperWhite);
}

// Display-mapped linear light to the canvas' post-process space. The pre-scale comes later, in "FinishME2Canvas", so
// the material's grain and offset between the two stay relative to the scene as vanilla had them.
float3 EncodeME2Canvas(float3 mapped)
{
#if POST_PROCESS_SPACE_TYPE == 0
   // Store gamma so the game's gamma-space HUD blends like vanilla; composition decodes and applies paper white.
   // GCT_POSITIVE, not MIRROR: no negative light may reach the canvas the gamma HUD blends onto.
   return linear_to_gamma(mapped, GCT_POSITIVE);
#else
   return mapped;
#endif
}

// The inverse of "EncodeME2Canvas". MIRROR, as the feedback materials between the uber and the material may leave
// negatives.
float3 DecodeME2Canvas(float3 encoded)
{
#if POST_PROCESS_SPACE_TYPE == 0
   return gamma_to_linear(encoded, GCT_MIRROR);
#else
   return encoded;
#endif
}

#if UI_DRAW_TYPE >= 2
// The scene's pre-scale, so the gamma-SDR HUD on this canvas lands at UIPaperWhite after composition rescales by it,
// in the canvas' post-process space: a pure-pow encode makes that multiply equal the linear one. Accessors, not
// LumaSettings (see "ME2_ContainToPeak"), and still guarded: a zero would black the scene and leave the HUD.
float ME2_CanvasUIPrescale()
{
   const float prescale = GetUIPaperWhitePreScale(GamePaperWhiteNits, UIPaperWhiteNits, true);
#if POST_PROCESS_SPACE_TYPE == 0
   return linear_to_gamma1(prescale, GCT_POSITIVE);
#else
   return prescale;
#endif
}
#endif

// The closing steps of every canvas writer, in the canvas' post-process space: UI pre-scale, dither, guard. "dither"
// is false only for a canvas that was already dithered once.
float3 FinishME2Canvas(float3 encoded, float2 ditherUV, bool dither)
{
#if UI_DRAW_TYPE >= 2
   encoded *= ME2_CanvasUIPrescale();
#endif

#if POST_PROCESS_SPACE_TYPE == 0
   // Anti-banding dither, one step of the output quantizer: the 8-bit code in SDR, 10-bit BT.2020 PQ in HDR.
   [branch] if (dither && LumaSettings.GameSettings.Dithering > 0.5)
   {
      ApplyOutputDithering(encoded, ditherUV, true, LumaSettings.DisplayMode != 0, UIPaperWhiteNits);
   }
#endif

   return Sanitize(encoded);
}
#endif // TONEMAP_TYPE >= 1

// The depth-driven DoF weight of UE3's blend. The rows are passed in because each stage names them itself, since row
// meaning is per pass in this game.
float ME2_DoFSceneWeight(float depth, float4 dofParams, float4 maxBlurNearFar)
{
   const float signedDistance = depth - dofParams.x;
   const float normalizedDistance = saturate(abs(signedDistance) * dofParams.y);
   const float maxBlur = (signedDistance >= 0.0) ? maxBlurNearFar.y : maxBlurNearFar.x;
   const float blurAmount = min(PowUE3(max(normalizedDistance, 1e-4).xxx, dofParams.zzz).x, maxBlur); // 1e-4 as the original
   return saturate(1.0 - blurAmount);
}

// ---------- Stage 1: UberPostProcessBlend -> fp16 canvas, display-mapped and encoded (vanilla in SDR) ----------
// "sceneUV" is TEXCOORD1 (t0), "blurUV" is TEXCOORD0 (t1): the original samples t0 with v6 and t1 with v5.
#define DoFParams                 PsConstants[8]  // .x focus distance, .y 1/range, .z falloff exponent
#define DoFMaxBlur                PsConstants[10] // .x max blur near, .y max blur far
#define SceneShadowsAndDesat      PsConstants[11] // .xyz shadows lift (subtracted), .w saturation weight
#define SceneInverseHighLights    PsConstants[12] // .xyz scene scale
#define SceneMidTones             PsConstants[13] // .xyz grade gamma
#define SceneLuminanceWeights     PsConstants[14] // .xyz desaturation luminance weights
#define GammaColorScaleAndInverse PsConstants[15] // .xyz output scale (doubles as the engine fade), .w display encode
#define GammaOverlayColor         PsConstants[16] // .xyz tint offset

SamplerState SceneColorTextureSampler_s : register(s0);
SamplerState BlurredImageSampler_s : register(s1);
Texture2D<float4> SceneColorTexture : register(t0); // fp16 scene; .w carries scene depth, not alpha
Texture2D<float4> BlurredImage : register(t1);      // quarter-res DoF+bloom blur, stored pre-divided by 4

// Luma HDR bloom pyramid mip 0 ("Luma_Bloom_impl.hlsl"): half-res linear fp16, bound by "main.cpp" before the frame's
// first uber draw; the slot must match "kLumaBloomSlot". It replaces the game's bloom, which the gather replacement
// then stops writing.
Texture2D<float4> LumaBloomTexture : register(t6);

// The Luma glow, scene-referred linear, added where the vanilla glow was. Its gain is the engine's BloomScale times
// "Bloom Intensity": the pyramid preserves energy, so an intensity of 1 matches vanilla strength.
float3 LumaBloom(float2 sceneUV)
{
   if (LumaSettings.GameSettings.LumaBloomEnable <= 0.5)
      return 0.0;
   const float3 bloom = LumaBloomTexture.SampleLevel(SceneColorTextureSampler_s, sceneUV, 0.0).rgb;
   return max(0.0, bloom) * LumaSettings.GameSettings.BloomScaleLive * LumaSettings.GameSettings.BloomIntensity;
}

// The native Hejl-Burgess-Dawson filmic curve, transcribed from 0xDB1022A7. Its output is roughly gamma encoded, and
// the original squares it right away, back to roughly linear at gamma 2.0, before the grade.
float3 ME2_NativeToneCurve(float3 scene)
{
   const float3 x = max(scene - 0.004, 0.0);
   const float3 num = x * (6.2 * x + 0.5);
   const float3 den = x * (6.2 * x + 1.7) + 0.06;
   const float3 t = num / den; // den >= 0.06 for x >= 0, so it needs no floor
   return t * t;
}

// The HDR recovery for the filmic uber permutation. The vanilla per-channel curve and the game's grade stay the colour
// reference: this only decides one scalar linear gain on that colour, never which colour it is. "max3()" comes from
// "Math.hlsl", through "Common.hlsl".

#if TONEMAP_TYPE >= 1 && ME2_UBER_FILMIC

// d/dx of ME2's exact native curve, F(x) = Hejl(x - 0.004)^2. The exponent is 2.0, not 2.2: the original squares a
// ~gamma-2.0 encoded value rather than applying a display exponent. Analytic, so the pivot cannot desync from the curve.
float ME2_NativeToneCurveSlope(float scene)
{
   const float u = max(scene - 0.004, 0.0);
   const float den = u * (6.2 * u + 1.7) + 0.06; // >= 0.06 for u >= 0, no floor needed
   const float t = u * (6.2 * u + 0.5) / den;
   const float dt = ((7.44 * u + 0.744) * u + 0.03) / (den * den);
   return 2.0 * t * dt;
}

// "scene" is the exposed, DoF and bloom mixed light the curve was fed, "curved" is "ME2_NativeToneCurve(scene)" before
// the grade, and "sdrRef" is "VanillaToLinear(GradeUE3(curved, true, 1.0))" without the fade: the clamped grade, so it
// carries the vanilla per-channel hue skew and whitening. The result is that colour times one scalar: RGB ratios are
// preserved, white stays neutral, black stays black, and a channel the vanilla grade zeroed gets no light back.
float3 ME2_RecoverFilmicBrightness(float3 scene, float3 curved, float3 sdrRef)
{
   // The HDR extension's onset, in the scene light the curve takes as input (not paper white, nits or a post-grade
   // value): scene mid gray 0.18, the pivot RenoDX's Zelda: Echoes of Wisdom uses on the same Hejl-Dawson curve with the
   // same 0.004 offset (raised to 2.2 there, squared here). The one hard bound is the inflection at 0.065: below it the
   // curve is still convex and the tangent would dip under it. The tangent's intercept goes negative below 0.145, but
   // only its part above the pivot is used, where the extension exceeds F(p) > 0. At 0.18, the point where vanilla
   // reaches 0.9 of white recovers 4.3x (2.8x with a 0.35 pivot), and a scene value of 10 reaches 13.4x white.
   const float pivot = 0.18;
   // The source excursion, not luminance: the native curve is per channel, so its hottest channel is the one the
   // shoulder compresses first, and F is monotone, so max3(F(scene)) == F(max3(scene)) below.
   const float sourcePeak = max3(scene);

   // Returning here keeps the whole lower range bit-exact vanilla.
   if (sourcePeak <= pivot)
      return sdrRef;

   const float pivotValue = ME2_NativeToneCurve(pivot.xxx).x;
   const float slope = ME2_NativeToneCurveSlope(pivot);
   const float extended = pivotValue + slope * (sourcePeak - pivot); // the curve continued along its own tangent

   // The denominator needs no floor: this branch only runs above the pivot, where F(sourcePeak) >= F(0.18) = 0.258. In
   // real arithmetic the ratio needs none either: F is concave from its inflection at 0.065 up (F'' < 0, checked to
   // 200), so the tangent sits above the curve and the extension can only brighten. "max(1, ...)" stays anyway:
   // "extended" and "max3(curved)" are evaluated independently in float32, and right at the pivot, where they coincide,
   // rounding lands the ratio a few ULP under 1 (1 - 1.2e-7 was measured just above a 0.35 pivot). The floor keeps the
   // invariant, HDR never darker than vanilla, after that rounding, and is not an artistic clamp. It also turns a NaN
   // ratio into vanilla, as max() returns its non-NaN operand. No saturate on the result: the display map owns the
   // rolloff.
   const float gain = max(1.0, extended / max3(curved));

   return sdrRef * gain;
}

#endif // TONEMAP_TYPE >= 1 && ME2_UBER_FILMIC

// The vanilla canvas value decoded to the linear light a gamma 2.2 display shows for it. Unlike in ME1 2007, the uber's
// grade already applied the display exponent ("GammaColorScaleAndInverse.w"), so this is a plain decode.
float3 VanillaToLinear(float3 graded)
{
   return gamma_to_linear(max(0.0, graded), GCT_MIRROR);
}

// The game's grade, verbatim from both ubers' disassembly (see "UE3Grade"). "clampSDR" false uses max(0) instead of
// "saturate()", keeping the real channel ratios. "outputScale" is 1 on the HDR path, as that row doubles as the engine
// fade, applied later.
float3 GradeUE3(float3 curved, bool clampSDR, float3 outputScale)
{
   return UE3Grade(curved, clampSDR, outputScale, SceneShadowsAndDesat, SceneInverseHighLights.xyz, SceneMidTones.xyz, SceneLuminanceWeights.xyz, GammaOverlayColor.xyz, GammaColorScaleAndInverse.w);
}

float3 RunME2Uber(float2 blurUV, float2 sceneUV)
{
   // 1. Scene mix, exactly as vanilla: depth-driven DoF weight, bloom at x4, normalized by the weight sum.
   const float4 scene = ApplyDgvMask(SceneColorTexture.Sample(SceneColorTextureSampler_s, sceneUV), DgvMaskT0, DgvFillT0);

   const float depth = scene.w; // UE3 packs scene depth in the fp16 alpha; read for the DoF weight, not written back

   const float sceneWeight = ME2_DoFSceneWeight(depth, DoFParams, DoFMaxBlur);

   const float4 blurred = ApplyDgvMask(BlurredImage.Sample(BlurredImageSampler_s, blurUV), DgvMaskT1, DgvFillT1);
   // Stored pre-divided by 4, hence the x4. Not scaled by a bloom slider: DoF and bloom are summed into this buffer,
   // so the vanilla glow can only be touched inside the gather replacement.
   const float3 bloom = blurred.xyz * 4.0;
   const float weightSum = blurred.w * 4.0 + sceneWeight;

   // Into the numerator, where the vanilla glow was, so the DoF weight sum divides it too. In focus w = 1, plain
   // additive. The filmic perm then compresses the glow through its curve, as vanilla did, so the halo differs per perm.
   float3 untonemapped = scene.xyz * sceneWeight + bloom + LumaBloom(sceneUV);
   untonemapped *= (abs(weightSum) > 0.0) ? rcp(weightSum) : FLT_MAX; // rcp guard, as the original does

   // Exposure is scene-referred, before the grade. The SDR reference derives from the same value, so the grade tracks it.
   untonemapped *= LumaSettings.GameSettings.Exposure;

   // 2. The native curve, per channel, feeding the grade untouched so the vanilla white blowout survives into HDR.
   // The hard-clip permutation has no curve; its only compression is the grade's own saturate.
#if ME2_UBER_FILMIC
   const float3 curved = ME2_NativeToneCurve(untonemapped);
#else
   const float3 curved = untonemapped;
#endif

   // The grade's output scale doubles as the engine fade (level start, cutscenes). It stays out of the HDR
   // references and is re-applied as a gain at the end.
   const float3 outputScale = GammaColorScaleAndInverse.xyz;

   // 3. The game's own grade, vanilla-exact, fade included. This is the output on the TONEMAP_TYPE 0 path.
   const float3 sdr_vanilla = GradeUE3(curved, true, outputScale);

   float3 outColor = sdr_vanilla; // vanilla display-encoded value, also the SDR display output
#if TONEMAP_TYPE >= 1
   [branch] if (LumaSettings.DisplayMode == 1)
   {
#if ME2_UBER_FILMIC
      // The native per-channel curve and the clamped grade stay the color reference (no fade, decoded to the linear
      // light the vanilla canvas displays), so they already carry the vanilla channel skew and whitening. Only the level
      // is recovered, by one scalar gain from the curve's own tangent above the pivot (see
      // "ME2_RecoverFilmicBrightness"), so the display map gets no hue emulation.
      const float3 sdr_ref = VanillaToLinear(GradeUE3(curved, true, 1.0));
      const float3 recovered = ME2_RecoverFilmicBrightness(untonemapped, curved, sdr_ref);
      const float hueEmulation = 0.0;
#else
      // Hard clip permutation: the grade with its upper saturate()s as max(0), vanilla below the clip and its analytic
      // continuation above it. The display map restores the clip's hue turn.
      const float3 recovered = VanillaToLinear(GradeUE3(curved, false, 1.0));
      const float hueEmulation = 1.0;
#endif
      // The engine fade goes after the display map, in linear: the map's contrast pivots on mid gray and its rolloff
      // must not see the fade. It's the gain vanilla's chain gives it: the scale sits before the grade's exponent and
      // the display decode, so in linear it's "VanillaToLinear(scale^w)", as in ME1 2007, not the scale itself. At rest
      // (scale 1) it's a no-op, and mid fade it follows the vanilla curve at any in-game gamma. Then the encode: the
      // canvas carries vanilla's domain to the feedback materials drawn before the BioSceneEffect material.
      const float3 fade = VanillaToLinear(PowUE3(outputScale, GammaColorScaleAndInverse.www));
      outColor = EncodeME2Canvas(MapME2ToDisplay(Sanitize(recovered), hueEmulation) * fade);
   }
#endif

#if DEVELOPMENT
   // Debug views (all off = normal): DevSetting01 solid magenta (the replacement is bound), 02 the reconstructed scene
   // mix (t0, t1, the UVs and the masks read right), 03 the vanilla grade.
   if (LumaSettings.DevSetting01 > 0.5)
      return float3(1.0, 0.0, 1.0);
   if (LumaSettings.DevSetting02 > 0.5)
      return saturate(untonemapped);
   if (LumaSettings.DevSetting03 > 0.5)
      return saturate(sdr_vanilla);
   // 04 paints the engine fade as a flat colour, mid gray at rest (1.0) and darker as it fades down: the HDR path holds
   // that row out of its references and applies it after the display map.
   if (LumaSettings.DevSetting04 > 0.5)
      return saturate(outputScale * 0.5);
#endif

   return Sanitize(outColor);
}

// End of stage 1. The cb4 aliases above name game content, whose meaning is per pass, and stages 2 and 3 re-use rows
// 8, 10 and 11 for other things, so retiring them here makes a leak a compile error instead of a naming convention.
#undef DoFParams
#undef DoFMaxBlur
#undef SceneShadowsAndDesat
#undef SceneInverseHighLights
#undef SceneMidTones
#undef SceneLuminanceWeights
#undef GammaColorScaleAndInverse
#undef GammaOverlayColor

// ---------- Stage 2: BioSceneEffect material -> the canvas the present blit takes, the frame's last pass ----------
// Its own register map: PsConstants[8] means something different here than on the uber.
#define MatOffset      PsConstants[8]  // .xyz additive offset, applied last in the encoded domain
#define MatScreenUV    PsConstants[9]  // .xy ScreenPosition scale, .wz its bias (note the swizzle order)
#define MatGrainOffset PsConstants[10] // .xy grain UV offset, added before the 0.5 scale
#define MatGrainBias   PsConstants[11] // .xy grain UV bias, added after it

SamplerState MatSceneSampler_s : register(s0);
SamplerState MatGrainSampler_s : register(s1);
Texture2D<float4> MatSceneTexture : register(t0); // the canvas the uber (and any feedback material after it) wrote
Texture2D<float4> MatGrainTexture : register(t1); // grain permutation only

// The native BioSceneEffect radial vignette, from 0x277DA7AE / 0xCF0CB35A. Its centre value is a blue-tinted white
// point (1.010363, 1.000006, 1.163092), so the slider scales only the darkening around it. It runs in vanilla's place,
// on vanilla's UV.
float3 ME2_Vignette(float2 uv)
{
   float2 vc = (uv - 0.5) * float2(0.832050323, 0.554700196);
   // The 1e-4 floors are the original's, at the ops the disassembly puts them on (`max r1.x, r0.x, l(0.0001)`
   // before each log): PowUE3's own 1e-30 is only a log2(0) guard, a different fact, so it is not a substitute.
   const float d = sqrt(dot(vc, vc));
   float falloff = 1.0 - PowUE3(max(d, 1e-4).xxx, 6.5.xxx).x;
   falloff = PowUE3(max(falloff, 1e-4).xxx, 200.0.xxx).x;

   const float3 tint = float3(0.010363, 0.000006, 0.163092);
   // Scale only the darkening: at intensity 0 the frame keeps the native white point instead of turning flat grey.
   // Vanilla is falloff = 1 at the centre, so the white point is tint + 1 and intensity 1 is the vanilla value.
   return lerp(tint + 1.0, tint + falloff, LumaSettings.GameSettings.VignetteIntensity);
}

// The native film grain, in whatever domain the caller is in: vanilla applies it after the display encode, so both
// paths pass an encoded value. Amplitude tracks the sqrt of the vignetted colour, i.e. it is signal dependent.
#if ME2_MATERIAL_GRAIN
float3 ME2_Grain(float3 color, float2 grainUV, float intensity)
{
   const float2 nuv = (grainUV * 5.0 + MatGrainOffset.xy) * 0.5 + MatGrainBias.xy;
   const float3 grain = ApplyDgvMask(MatGrainTexture.Sample(MatGrainSampler_s, nuv), DgvMaskT1, DgvFillT1).xyz - 0.6;
   const float3 amplitude = sqrt(max(color, 0.0)) * float3(0.1, 0.15, 0.15);
   return color + amplitude * grain * intensity;
}
#endif

float3 RunME2Material(float2 grainUV, float3 screenPosition)
{
   // ScreenPosition fetch, exactly as vanilla: perspective divide, then the pass's own scale/bias.
   const float invW = (abs(screenPosition.z) > 0.0) ? rcp(screenPosition.z) : FLT_MAX;
   const float2 sceneUV = (screenPosition.xy * invW) * MatScreenUV.xy + MatScreenUV.wz;
   const float3 scene = ApplyDgvMask(MatSceneTexture.Sample(MatSceneSampler_s, sceneUV), DgvMaskT0, DgvFillT0).xyz;

   // Vanilla: the canvas holds the vanilla display-encoded value, so every operation here is the original's,
   // including the vignette, which stays in this pass and in the encoded domain exactly as the game had it. This is
   // also the SDR display output.
   float3 outColor = scene * ME2_Vignette(grainUV);
#if TONEMAP_TYPE >= 1
   const bool hdrDisplay = LumaSettings.DisplayMode == 1;
   [branch] if (hdrDisplay)
   {
      // The vignette in vanilla's place: the encode is a pure pow, so multiplying by gamma_to_linear(vig) in linear is
      // the vanilla multiply in the encoded domain. The material is appended to the player chain's uber (NOTES.md,
      // "Player post-process chain"), so t0 always holds the uber's display-mapped, encoded scene. Its vignette white
      // point lifts blue past peak (vanilla's 8-bit canvas clipped it). The display map ran before that gain, so DICE's
      // beyond-peak step contains it.
      const float3 vignette = gamma_to_linear(ME2_Vignette(grainUV), GCT_POSITIVE); // vig >= 0
      outColor = EncodeME2Canvas(ME2_ContainToPeak(DecodeME2Canvas(scene) * vignette));
   }
#endif

   // Grain and the pass's additive offset are shared by both paths: vanilla applied them after its display encode,
   // which is where both branches above leave off.
#if ME2_MATERIAL_GRAIN
   // TONEMAP_TYPE is a preprocessor constant, so the ternary folds; the vanilla path stays bit-exact because the
   // slider is an HDR-path control.
   outColor = ME2_Grain(outColor, grainUV, TONEMAP_TYPE >= 1 ? LumaSettings.GameSettings.FilmGrainIntensity : 1.0);
#endif
   outColor += MatOffset.xyz;

#if TONEMAP_TYPE >= 1
   // SDR displays clamp as vanilla's 8-bit canvas did (see below)
   return FinishME2Canvas(hdrDisplay ? outColor : saturate(outColor), sceneUV, true);
#else
   // Vanilla wrote this into an 8-bit UNORM canvas, which clamped grain and offset along with the vignette's white
   // point; the fp16 canvas needs the clamp spelled out.
   return Sanitize(saturate(outColor));
#endif
}

// End of stage 2: the gamma pass reads rows 8, 10 and 11 as something else again.
#undef MatOffset
#undef MatScreenUV
#undef MatGrainOffset
#undef MatGrainBias

// ---------- Stage 3: UE3 FGammaCorrection -> a canvas, on whatever frame reaches it ----------
// Never yet seen drawing, but not proven unreachable: UE3 draws it for a view that skips uber post. What it
// reads depends on what ran before it this frame, which "main.cpp" reports through LumaData: nothing (t0 is the raw
// fp16 scene and this pass is the whole grade), the uber (t0 holds its display-mapped, encoded output), or a finished
// canvas (the material, the material-less display map or an earlier gamma draw wrote it, pre-scaled). Same t0/s0 as
// the material.
#define GcColorScale   PsConstants[8]  // .xyz ColorScale
#define GcOverlayColor PsConstants[10] // .xyz OverlayColor, .w its blend weight (this pass's fade)
#define GcInverseGamma PsConstants[11] // .x inverse display gamma

float3 RunME2GammaCorrection(float2 sceneUV)
{
   const float3 scene = ApplyDgvMask(MatSceneTexture.Sample(MatSceneSampler_s, sceneUV), DgvMaskT0, DgvFillT0).rgb;

#if TONEMAP_TYPE >= 1
   const bool canvasFinished = LumaData.GameData.CanvasFinishedThisFrame > 0.5;
   const bool rawScene = !canvasFinished && LumaData.GameData.UberRanThisFrame <= 0.5;

   // This pass's input in vanilla's own domain. On a raw frame that is the linear scene, exposed as the uber would.
   // Otherwise the input already carries the uber's display encode and vanilla encodes it a second time: reproduced,
   // not corrected, so the picture stays what the game shows. Only the clamps go.
   float3 input;
   if (rawScene)
   {
      input = scene * LumaSettings.GameSettings.Exposure; // no Luma bloom: the pyramid is injected at the uber draw
   }
   else
   {
      float3 canvas = scene;
#if UI_DRAW_TYPE >= 2
      if (canvasFinished)
         canvas /= ME2_CanvasUIPrescale();
#endif
#if POST_PROCESS_SPACE_TYPE == 0
      input = max(canvas, 0.0);
#else
      input = linear_to_gamma(canvas, GCT_POSITIVE);
#endif
   }

   // Vanilla's grade with the saturate() as a lower-only max(0), so highlights keep their real channel ratio, and the
   // overlay (this pass's fade) held out until after the creative sliders.
   float3 outColor = VanillaToLinear(PowUE3(max(input * GcColorScale.xyz, 0.0), GcInverseGamma.xxx));

   // Vanilla lerps toward the overlay before its inverse-gamma pow and the display decode, so the fade is taken in that
   // domain: re-encoded through the inverse of both exponents, blended, decoded again. Below 1.0 this is the vanilla
   // fade exactly; above it, its continuation. Branched: .w is 0 whenever no fade runs.
   [branch] if (GcOverlayColor.w > 0.0)
   {
      const float invGamma = max(GcInverseGamma.x, 1e-4);
      const float3 encoded = PowUE3(linear_to_gamma(outColor, GCT_POSITIVE), (1.0 / invGamma).xxx);
      outColor = VanillaToLinear(PowUE3(lerp(encoded, GcOverlayColor.xyz, GcOverlayColor.w), invGamma.xxx));
   }

   // The uber's output and a finished canvas are already display-mapped, and the exponents above only pull them inward
   // (below peak), so they are re-encoded as is; only a finished canvas was dithered already. A raw scene is mapped here.
   // SDR displays take vanilla's saturate() instead (after the overlay lerp, as vanilla, and a pow commutes with it).
   if (LumaSettings.DisplayMode != 1)
      outColor = saturate(outColor);
   else if (rawScene)
      outColor = MapME2ToDisplay(outColor, 1.0);
   return FinishME2Canvas(EncodeME2Canvas(outColor), sceneUV, !canvasFinished);
#else
   // Vanilla: pow(saturate(lerp(c * ColorScale, Overlay.rgb, Overlay.a)), InverseGamma).
   const float3 c = lerp(scene * GcColorScale.xyz, GcOverlayColor.xyz, GcOverlayColor.w);
   return PowUE3(max(saturate(c), 1e-4), GcInverseGamma.xxx);
#endif
}
