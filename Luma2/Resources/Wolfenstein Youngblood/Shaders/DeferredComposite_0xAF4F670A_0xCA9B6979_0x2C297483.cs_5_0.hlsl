// Youngblood, "computedeferredcomposite": occlusion and reflections on the opaque scene, then the sky's and the lights' scattering. The math is the
// game's, but for two things. Luma's occlusion, which Main.cpp binds in place of the game's, has the size of the scene: it needs none of the blur that
// brings the game's up from half of it, and none of the dither that hides the game's noise from the TAA. The blur of the traced reflections counts
// each ray by its own fade, so that rays without a hit don't darken it.
// The hashes are the same shader of the game's sets: NVIDIA, AMD, and NVIDIA with shading rate images. With ray traced reflections in place of the
// screen space ones it's "DeferredCompositeRT_*.hlsl", which includes this file with RAY_TRACING.
#include "Includes/Common.hlsl"

#ifndef RAY_TRACING
#define RAY_TRACING 0
#endif

// Ray Reconstruction wants the reflections as they were traced, and no pattern of the screen's pixels on the rest
#if RAY_TRACING
#define RAY_RECONSTRUCTION (SsrParms2.x == CB::COMPOSITE_WITHOUT_BLUR)
#define GAME_BLUR (SsrParms2.x == CB::COMPOSITE_GAME_BLUR)
// Luma's blur leaves out the pixels that no ray was traced for, and those of another normal or smoothness
#if DEVELOPMENT
#define SKIPS_UNTRACED (!GAME_BLUR && SsrParms2.x != CB::COMPOSITE_ALL_PIXELS)
#define SAME_SURFACE (SKIPS_UNTRACED && SsrParms2.x != CB::COMPOSITE_TRACED_PIXELS)
#else
#define SKIPS_UNTRACED (!GAME_BLUR)
#define SAME_SURFACE true
#endif
#else
#define RAY_RECONSTRUCTION false
#endif

cbuffer _viewUniforms_ubo : register(b0, space0)
{
   float4 SsdoParms; // x: on, zw: powers of the diffuse and the specular occlusion
   float4 NumMultiSamples; // zw: not 0 with a TAA
   float4 FrameNumber;
#if RAY_TRACING
   float4 SsrParms2; // x: how it filters, see "COMPOSITE_WITHOUT_BLUR", y: the blur's radius in pixels, z: the color compression, w: the longest hit distance
   float4 SsrParms; // y: the smoothness where the reflections begin, w: the offset of the blur's rotation
   float4 FrustumVecTL;
   float4 FrustumVecTR;
   float4 ResolutionScale; // The scale, 1 / the scale
   float4 FrustumVecBL;
   float4 FrustumVecBR;
#else
   float4 SsrParms; // x: on
#endif
   float4 SsdoParms2; // w: only the occlusion is shown, a debug view
   float4 LightScatteringRes;
   float4 FogParms; // w: the scattering's types, as bits
   float4 LightScatteringParms; // y: the volume's far plane
   float4 ProjectionMatrixZ;
   float4 GlobalViewOrigin;
#if !RAY_TRACING
   float4 FrustumVecTL;
   float4 FrustumVecTR;
   float4 ResolutionScale; // The scale, 1 / the scale
   float4 FrustumVecBL;
   float4 FrustumVecBR;
#endif
   float4 ZNearFar; // w: 1 / far
   float4 SkylightingParms; // w: the sun disk's scale
   float4 SunLatitude;
   float4 SunLongitude;
   float4 SunIntensity;
   float4 DecoupleSunColorFromSky;
   float4 SunColor;
   float4 ForcedAspectScale; // xy: where the image ends, black after it
}

cbuffer _instanceUniforms_ubo : register(b0, space1)
{
   float4 InstancePositionToViewTexture; // 1 / the size of the scene, 1 / size
}

#include "Includes/Reflections.hlsl"

GAME_TEXTURE(HalfDepthMap, 0, 1) // 1 - the farthest device depth of each 2x2
SamplerState PointSampler : register(s2, space0);
GAME_TEXTURE(DepthMap, 0, 3)
[[vk::combinedImageSampler]] Texture3D<float4> LightScatteringMap0 : register(t4, space0);
[[vk::combinedImageSampler]] SamplerState LightScatteringMap0_sampler : register(s4, space0);
[[vk::combinedImageSampler]] Texture3D<float4> LightScatteringMap1 : register(t5, space0);
[[vk::combinedImageSampler]] SamplerState LightScatteringMap1_sampler : register(s5, space0);
[[vk::combinedImageSampler]] Texture3D<float4> SkyLightingMap : register(t6, space0);
[[vk::combinedImageSampler]] SamplerState SkyLightingMap_sampler : register(s6, space0);
Texture2D<float4> OcclusionMap : register(t1, space1); // The game's at half the size, or Luma's at the full one
#if RAY_TRACING
GAME_TEXTURE(ReflectionMap, 1, 2) // Compressed color, view depth x 0.01
GAME_TEXTURE(SpecularMap, 1, 3) // Square root of the specular color, smoothness
GAME_TEXTURE(NormalMap, 1, 4)
GAME_TEXTURE(HitDistanceMap, 1, 5) // Square root of the part of the longest one
GAME_TEXTURE(SpecularLightMap, 1, 6) // Image based
[[vk::image_format("unknown")]] RWTexture2D<float4> Target0 : register(u7, space1); // The diffuse light, then all of it
[[vk::image_format("unknown")]] RWTexture2D<float4> Target1 : register(u8, space1);
#else
GAME_TEXTURE(SpecularLightMap, 1, 2)
GAME_TEXTURE(ReflectionMap, 1, 3)
GAME_TEXTURE(ReflectionMaskMap, 1, 4)
[[vk::image_format("unknown")]] RWTexture2D<float4> Target0 : register(u5, space1); // The diffuse light, then all of it
[[vk::image_format("unknown")]] RWTexture2D<float4> Target1 : register(u6, space1);
#endif

groupshared float HalfDepth[64];
groupshared float HalfOcclusion[64];

uint GetReversedBits4(uint value)
{
   return reversebits(value) >> 28;
}

float2 GetHammersley(uint count, uint index)
{
   return float2((index + 1) / float(count), GetReversedBits4(index + 1) / 16.0);
}

float GetBayer3x3(uint2 pixel, uint offset)
{
   const uint2 cell = pixel % 3;
   const uint index = (cell.x + cell.y * 3 + offset) % 9;
   return index == 0 ? 0.0 : ((2168608311u >> ((index - 1) << 2)) & 0xF) / 9.0;
}

float FastAtan(float x)
{
   const float magnitude = abs(x);
   const float t = magnitude < 1.0 ? magnitude : 1.0 / magnitude;
   const float t2 = t * t;
   const float angle = (1.0 + (-0.301895 + 0.0872929 * t2) * t2) * t;
   const float positive = magnitude < 1.0 ? angle : PI / 2.0 - angle;
   return x < 0.0 ? -positive : positive;
}

float FastAtan2(float y, float x)
{
   return FastAtan(y / x) + (x < 0.0 ? (y >= 0.0 ? PI : -PI) : 0.0);
}

// The game's occlusion from the 4x4 around the pixel, by how near their device depths are
float GetGameOcclusion(uint3 localId, float depth)
{
   const uint first = localId.x / 2 + localId.y / 2 * 8;
   float2 sum = 0.0;
   [unroll] for (uint y = 0; y < 4; y++)
   {
      [unroll] for (uint x = 0; x < 4; x++)
      {
         const uint index = first + x + y * 8;
         const float difference = HalfDepth[index] - depth;
         const float weight = exp(-difference * difference * 1000000.0);
         sum += float2(HalfOcclusion[index] * weight, weight);
      }
   }
   return sum.x / sum.y;
}

#if RAY_TRACING
static const float2 Poisson[16] = {
   float2(-0.0936476, -0.7899283), float2(-0.1209752, -0.2627860), float2(-0.5646901, -0.7059856), float2(-0.8277994, -0.1538168),
   float2(-0.4620740, 0.1951437), float2(-0.7517998, 0.5998214), float2(-0.0812514, 0.2904110), float2(-0.2397440, 0.7581663),
   float2(0.2446934, 0.9202285), float2(0.4943011, 0.5736654), float2(0.3415412, 0.1412707), float2(0.8744238, 0.3246290),
   float2(0.7406740, -0.1434729), float2(0.3658852, -0.3596551), float2(0.7880974, -0.5802425), float2(0.3776688, -0.7620423)};

float GetBayer4x4(uint2 pixel, uint offset)
{
   const uint2 cell = pixel & 3;
   const uint values = cell.x < 2 ? 2068378560u : 1500172770u;
   return (((values >> ((cell.y + ((cell.x & 1) << 2)) << 2)) + offset) & 0xF) / 16.0;
}

// How much of a ray's light counts, by its hit distance as it is stored: all of it up to 3/4 of the longest one, none without a hit
float4 GetHitFade(float4 encodedDistance)
{
   return 1.0 - saturate((sqr(encodedDistance) - 0.75) / 0.25);
}

// Of a bilinear read's texels, in a gather's order. "blend": where between their centers it is.
float4 GetGatherWeights(float2 blend)
{
   return float4((1.0 - blend.x) * blend.y, blend.x * blend.y, blend.x * (1.0 - blend.y), (1.0 - blend.x) * (1.0 - blend.y));
}

// The same of what a bilinear read of the reflections at "uv" gets, by the texels that it blends. x: of all of them, y: of those with a hit, which are the only
// ones with light.
float2 GetTapFade(float2 uv, float2 texelSize)
{
   const float2 position = uv / texelSize - 0.5;
   const float4 weights = GetGatherWeights(frac(position));
   const float4 distances = HitDistanceMap.GatherRed(HitDistanceMap_sampler, (floor(position) + 1.0) * texelSize);
   const float hits = dot(weights, distances < 1.0 ? 1.0 : 0.0);
   const float fade = dot(weights, GetHitFade(distances));
   return float2(fade, hits > 0.0 ? fade / hits : 0.0);
}

// Which of a gather's texels the scene has. The rays leave the sky's as they were, and those next to a scaled scene: anything can be in them.
bool4 GetTraced(float2 gatherUV, float2 texelSize)
{
   const float2 first = round(gatherUV / texelSize) - 1.0;
   const float2 last = round(1.0 / texelSize) - 1.0, end = round(1.0 / InstancePositionToViewTexture.xy);
   const float2 low = clamp(first, 0.0, last), high = clamp(first + 1.0, 0.0, last);
   const bool4 isInside = float4(low.x, high.x, high.x, low.x) < end.x && float4(high.y, high.y, low.y, low.y) < end.y;
   return DepthMap.GatherRed(DepthMap_sampler, gatherUV) < 1.0 && isInside;
}

// How much a texel's ray says about a pixel of another normal or roughness: all up to half of the limits, nothing past them. The normals' limit is about
// the width of the lobe, but no less than the detail of normal maps.
float GetSurfaceWeight(float3 normal, float roughness, float2 encodedNormal, float encodedSmoothness)
{
   const float signedSmoothness = encodedSmoothness * 2.0 - 1.0;
   const float difference = abs(roughness - GetRoughness(signedSmoothness > 0.0 ? sqr(signedSmoothness) : 0.0));
   const float normalWeight = saturate(2.0 - 2.0 * length(normal - DecodeNormal(encodedNormal)) / max(3.0 * sqr(roughness), 0.25));
   return normalWeight * saturate(2.0 - 2.0 * difference / (0.02 + 0.3 * roughness));
}

struct BlurTap
{
   float3 color; // The sum of what counts, by each ray's own fade
   float fade;
   float weight;
   float viewDepth; // The mean
};

// A bilinear read of the reflections at "uv" without the texels that the blur leaves out
BlurTap ReadTap(float2 uv, float2 texelSize, float3 normal, float roughness)
{
   const float2 position = uv / texelSize - 0.5;
   const float2 blend = frac(position);
   const float2 gatherUV = (floor(position) + 1.0) * texelSize;
   float4 weights = GetGatherWeights(blend);
   const bool4 isTraced = GetTraced(gatherUV, texelSize);
   [branch] if (SAME_SURFACE)
   {
      const float4 x = NormalMap.GatherRed(NormalMap_sampler, gatherUV);
      const float4 y = NormalMap.GatherGreen(NormalMap_sampler, gatherUV);
      const float4 smoothness = SpecularMap.GatherAlpha(SpecularMap_sampler, gatherUV);
      [unroll] for (uint i = 0; i < 4; i++)
      {
         weights[i] *= GetSurfaceWeight(normal, roughness, float2(x[i], y[i]), smoothness[i]);
      }
   }
   // Not a product with 0: the sky's can be infinite
   weights = isTraced ? weights : 0.0;
   const float4 hitFades = GetHitFade(isTraced ? HitDistanceMap.GatherRed(HitDistanceMap_sampler, gatherUV) : 1.0);
   const float4 fades = weights * hitFades;
   BlurTap tap;
   tap.color = 0.0;
   tap.fade = dot(fades, 1.0);
   tap.weight = dot(weights, 1.0);
   tap.viewDepth = 0.0;
   [branch] if (all(isTraced) && tap.weight > 0.9999 && all(hitFades == hitFades.x))
   {
      // Nothing to leave out, as on most surfaces: one filtered read. Away from the texels' centers, where the filter's rounding could reach the next ones.
      const float4 color = SAMPLE(ReflectionMap, (floor(position) + 0.5 + clamp(blend, 1.0 / 256.0, 255.0 / 256.0)) * texelSize);
      tap.color = color.rgb * tap.fade;
      tap.viewDepth = color.a / 0.01;
   }
   else if (tap.weight > 0.0)
   {
      const float4 depth = isTraced ? ReflectionMap.GatherAlpha(ReflectionMap_sampler, gatherUV) : 0.0;
      tap.viewDepth = dot(depth, weights) / tap.weight / 0.01;
      [branch] if (tap.fade > 0.0) // Without a hit there is no light
      {
         const float4 red = isTraced ? ReflectionMap.GatherRed(ReflectionMap_sampler, gatherUV) : 0.0;
         const float4 green = isTraced ? ReflectionMap.GatherGreen(ReflectionMap_sampler, gatherUV) : 0.0;
         const float4 blue = isTraced ? ReflectionMap.GatherBlue(ReflectionMap_sampler, gatherUV) : 0.0;
         tap.color = float3(dot(red, fades), dot(green, fades), dot(blue, fades));
      }
   }
   return tap;
}

// For the blur's radius where the pixel's own ray missed: the largest fade of the 4x4 rays around it, and the mean distance of their hits as a part of the longest
float2 GetNearHits(uint2 pixel, float2 texelSize)
{
   const float2 size = round(1.0 / InstancePositionToViewTexture.xy); // Nothing next to a scaled scene
   const float2 corner = min(float2(pixel), size - 3.0);
   float2 sum = 0.0;
   float fade = 0.0;
   [unroll] for (uint i = 0; i < 4; i++)
   {
      const float2 gatherUV = (corner + float2(i & 1, i >> 1) * 2.0) * texelSize;
      float4 distances = HitDistanceMap.GatherRed(HitDistanceMap_sampler, gatherUV);
      [branch] if (SKIPS_UNTRACED)
      {
         distances = DepthMap.GatherRed(DepthMap_sampler, gatherUV) < 1.0 ? distances : 1.0;
      }
      const float4 fades = GetHitFade(distances);
      sum += float2(dot(fades, sqr(distances)), dot(fades, 1.0));
      fade = max(fade, max(max(fades.x, fades.y), max(fades.z, fades.w)));
   }
   return float2(fade, sum.y > 0.0 ? sum.x / sum.y : 0.0);
}

// How much what is seen at "uv" and that depth counts, by how far it is from the surface at "position"
float GetPlaneWeight(float2 uv, float tapDepth, float3 normal, float3 position, float viewDepth)
{
   const float distance = dot(normal, GetFrustumVector(uv) * tapDepth - position);
   return saturate(1.0 - abs(distance) * (100.0 / viewDepth));
}

// The traced reflections, blurred by how rough the surface and how far the hit is, over the image based ones. The occlusion is only the latter's.
float3 GetReflections(int3 pixel, float2 uv, float2 texelSize, float occlusion)
{
   const float4 center = ReflectionMap.Load(pixel);
   const float4 encodedSpecular = SpecularMap.Load(pixel);
   const float3 specular = sqr(encodedSpecular.rgb);
   const float3 normal = DecodeNormal(NormalMap.Load(pixel).xy);
   const float signedSmoothness = encodedSpecular.a * 2.0 - 1.0;
   const float smoothness = signedSmoothness > 0.0 ? sqr(signedSmoothness) : 0.0;
   const float roughness = GetRoughness(smoothness);

   const float maxHitDistance = GetMaxHitDistance(smoothness, SsrParms2.w);
   const float encodedDistance = HitDistanceMap.Load(pixel).x;
   const float hitDistance = sqr(encodedDistance) * maxHitDistance;
   const float distanceFade = GetHitFade(encodedDistance).x;
   const float tracedPart = GetTracedPart(smoothness, SsrParms.y);
   float fade = min(distanceFade, tracedPart);

   const float viewDepth = center.w / 0.01;
   const float3 position = GetFrustumVector(uv) * viewDepth;
   const float3 reflectance = GetReflectance(specular, roughness, abs(dot(normalize(-position), normal)));

   float3 reflections = center.rgb;
   [branch] if (!RAY_RECONSTRUCTION)
   {
      float radiusFade = fade;
      float radiusDistance = hitDistance;
      [branch] if (distanceFade < 1.0 && tracedPart > 0.0 && !GAME_BLUR)
      {
         const float2 nearHits = GetNearHits(pixel.xy, texelSize);
         radiusFade = min(nearHits.x, tracedPart);
         radiusDistance = nearHits.y * maxHitDistance;
      }
      [branch] if (radiusFade <= 0.0) // Nothing traced here nor around it
      {
         return SpecularLightMap.Load(pixel).rgb * occlusion;
      }
      const float2 radius = texelSize * abs(SsrParms2.y) * roughness * radiusFade * (saturate(radiusDistance / 0.5) * 0.9 + 0.1);
      const float angle = GetBayer4x4(pixel.xy, uint(SsrParms.w)) * (PI * 2.0);
      const float2 rotation = float2(cos(angle), sin(angle));
      // Each ray's light by its own fade. The surface's part is the pixel's for all of them, so the taps need no smoothness.
      float3 sum = center.rgb * (GAME_BLUR ? 1.0 : distanceFade);
      float fades = distanceFade;
      float weights = 1.0;
      [unroll] for (uint i = 0; i < 16; i++)
      {
         const float2 offset = Poisson[i] * radius;
         const float2 tapUV = uv + offset.x * float2(rotation.x, -rotation.y) + offset.y * float2(rotation.y, rotation.x);
         [branch] if (SKIPS_UNTRACED)
         {
            const BlurTap read = ReadTap(tapUV, texelSize, normal, roughness);
            const float part = GetPlaneWeight(tapUV, read.viewDepth, normal, position, viewDepth);
            sum += read.color * part;
            fades += read.fade * part;
            weights += read.weight * part;
         }
         else
         {
            const float4 tap = SAMPLE(ReflectionMap, tapUV);
            const float weight = GetPlaneWeight(tapUV, tap.w / 0.01, normal, position, viewDepth);
            float2 tapFade = 1.0;
            [branch] if (!GAME_BLUR)
            {
               tapFade = GetTapFade(tapUV, texelSize);
            }
            sum += tap.rgb * weight * tapFade.y;
            fades += tapFade.x * weight;
            weights += weight;
         }
      }
      reflections = sum / (GAME_BLUR ? weights : max(fades, 0.0001)); // Black without a hit
      fade = GAME_BLUR ? fade : min(fades / weights, tracedPart);
   }
   float compression = 1.0 - dot(reflections, float3(0.299, 0.587, 0.114)) * SsrParms2.z; // As the rays compressed them
   if (RAY_RECONSTRUCTION)
   {
      compression = max(compression, 0.001); // Below it is only the format's rounding, down to 0, which the filter evens out
   }
   reflections /= compression;
   return lerp(SpecularLightMap.Load(pixel).rgb * occlusion, reflections * reflectance, fade);
}
#else
// The screen space reflections, over the image based ones. The occlusion is both's.
float3 GetReflections(int3 pixel, float2 uv, float2 texelSize, float occlusion)
{
   float3 specular = SpecularLightMap.Load(pixel).rgb;
   if (SsrParms.x > 0.0)
   {
      specular = lerp(specular, SAMPLE(ReflectionMap, uv + texelSize * 0.25).rgb, ReflectionMaskMap.Load(pixel).x);
   }
   return specular * occlusion;
}
#endif

float3 GetSkyScattering(float2 uv, float depth, float viewDepth)
{
   const float3 direction = GetFrustumVector(uv);
   const float3 view = normalize(direction);
   float3 position;
   position.x = clamp(FastAcos(view.z) / PI, 0.5 / 128.0, 1.0 - 0.5 / 128.0);
   position.y = FastAtan2(view.y, view.x) / (PI * 2.0);
   position.z = clamp(sqrt(viewDepth * ZNearFar.w), 0.5 / 32.0, 1.0 - 0.5 / 32.0);
   float3 scattering = SAMPLE(SkyLightingMap, position).rgb;
   if (SkylightingParms.w > 0.0)
   {
      const float theta = SunLatitude.x * (PI * 0.5);
      const float alpha = SunLongitude.x * PI;
      const float3 sunDirection = float3(sin(theta) * cos(alpha), sin(theta) * sin(alpha), cos(theta));
      const float3 sun = 10.0 * SunIntensity.x * (DecoupleSunColorFromSky.x > 0.0 ? 1.0 : SunColor.rgb);
      scattering += SkylightingParms.w * 10.0 * sun * saturate(pow(saturate(dot(view, sunDirection)), 10000.0) * (depth == 1.0 ? 1.0 : 0.0));
   }
   return scattering;
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID, uint3 localId : SV_GroupThreadID, uint localIndex : SV_GroupIndex) {
   const int3 pixel = int3(id.xy, 0);
   const float2 texelSize = InstancePositionToViewTexture.zw;
   const float2 uv = (id.xy + 0.5) * texelSize;
   const float2 cornerUV = id.xy * texelSize;

   uint2 occlusionSize, depthSize;
   OcclusionMap.GetDimensions(occlusionSize.x, occlusionSize.y);
   DepthMap.GetDimensions(depthSize.x, depthSize.y);
   const bool isLumaOcclusion = all(occlusionSize == depthSize);

   const float2 tapUV = (float2(id.xy - localId.xy) - 2.0 + localId.xy * 2.0 + 0.5) * texelSize;
   [branch] if (!isLumaOcclusion)
   {
      HalfDepth[localIndex] = 1.0 - SAMPLE(HalfDepthMap, tapUV).x;
      HalfOcclusion[localIndex] = OcclusionMap.SampleLevel(PointSampler, tapUV, 0.0).x;
   }
   GroupMemoryBarrierWithGroupSync();

   const float depth = DepthMap.Load(pixel).x;
   const float viewDepth = ProjectionMatrixZ.w / (depth + ProjectionMatrixZ.z);
   const bool hasDither = dot(NumMultiSamples.zw, 1.0) > 0.0 && !RAY_RECONSTRUCTION; // For the TAA
   float3 color = 0.0;
   if (depth < 1.0)
   {
      float2 occlusion = 1.0; // Diffuse, specular
      if (SsdoParms.x > 0.0)
      {
         occlusion = saturate(pow(max(isLumaOcclusion ? OcclusionMap.Load(pixel).x : GetGameOcclusion(localId, depth), 0.0), SsdoParms.zw));
         if (hasDither && !isLumaOcclusion)
         {
            const float dither = (GetBayer3x3(id.xy, GetReversedBits4(uint(int(FrameNumber.x)) % 9)) - 0.5) * (50.0 / 255.0);
            occlusion = saturate(occlusion + saturate(occlusion * 2.0) * dither);
         }
      }
      const float3 specular = SsdoParms2.w > 0.0 ? OcclusionMap.SampleLevel(PointSampler, uv, 0.0).x : GetReflections(pixel, uv, texelSize, occlusion.y);
      color = specular + Target0[id.xy].rgb * occlusion.x;
   }

   const uint scatteringTypes = asuint(FogParms.w);
   float4 localScattering = 0.0;
   float sunShadow = 1.0;
   if ((scatteringTypes & 6) != 0)
   {
      const uint2 cell = id.xy & 3;
      const float2 jitter = hasDither ? GetHammersley(16, (cell.x + cell.y * 4 + uint(int(FrameNumber.x))) & 7) * 2.0 - 1.0 : 0.0;
      const float zNear = 0.1;
      const float slice = pow(max((viewDepth - zNear) / (LightScatteringParms.y - zNear), 0.0), 0.5) * (LightScatteringRes.z - 1.0) / LightScatteringRes.z;
      const float3 position = float3(cornerUV + jitter * 0.5 / LightScatteringRes.xy, slice);
      const float2 packed1 = SAMPLE(LightScatteringMap1, position).xy;
      localScattering = float4(SAMPLE(LightScatteringMap0, position).rgb, packed1.x);
      sunShadow = packed1.y;
   }
   if ((scatteringTypes & 2) != 0)
   {
      color += GetSkyScattering(cornerUV, depth, viewDepth) * sunShadow;
   }
   if ((scatteringTypes & 4) != 0)
   {
      color = color * localScattering.w + localScattering.rgb;
   }
   if (any((id.xy + 0.5) * InstancePositionToViewTexture.xy > ForcedAspectScale.xy))
   {
      color = 0.0;
   }
   // As Core has the game's own shader write to the 16 bit targets. The compression of the rays can be 0 or below for very bright ones, which
   // makes the color infinite, NaN or negative.
   const float4 result = float4(color >= 0.0 ? min(color, 65024.0) : 0.0, 1.0);
   Target0[id.xy] = result;
   Target1[id.xy] = result;
}
