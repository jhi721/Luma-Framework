#ifndef YOUNGBLOOD_REFLECTIONS_HLSL
#define YOUNGBLOOD_REFLECTIONS_HLSL

// The game's math of the traced reflections, for the composite and for Ray Reconstruction's guides. Included after a constant buffer with the view's
// corners.

// From the view's origin, at a depth of 1
float3 GetFrustumVector(float2 uv)
{
   const float2 position = uv * ResolutionScale.zw;
   return lerp(lerp(FrustumVecBL.xyz, FrustumVecBR.xyz, position.x), lerp(FrustumVecTL.xyz, FrustumVecTR.xyz, position.x), 1.0 - position.y);
}

float GetRoughness(float smoothness)
{
   return sqr(saturate(1.0 - smoothness));
}

// How far the rays go. The hit distance is stored as the square root of its part of this.
float GetMaxHitDistance(float smoothness, float longest)
{
   return min(300.0 * pow(saturate(smoothness) * 0.9 + 0.1, 4.0), longest);
}

// What the traced light is multiplied by. "cosine": between the view and the normal.
float3 GetReflectance(float3 specular, float roughness, float cosine)
{
   return specular + (1.0 - specular) * pow(saturate(1.0 - cosine), 5.0 * exp(-2.69 * roughness)) / (1.0 + 22.7 * pow(saturate(roughness), 1.5));
}

// What the image based light is multiplied by, as in the pass of the environment's probes. "cosine": as above, 0 from behind.
float3 GetImageReflectance(float3 specular, float smoothness, float cosine)
{
   const float dielectric = (0.095 + smoothness * (0.6 + 4.19 * smoothness)) * (cosine + 0.025) * exp2(1.0 - 14.0 * cosine);
   const float metal = 0.4 + 0.6 * (1.0 - exp2(-9.5 * smoothness * cosine));
   return lerp(dielectric, metal, specular);
}

// How much of the reflections is traced, the rest is image based. Without what fades a hit that is far.
float GetTracedPart(float smoothness, float minimum)
{
   return saturate((smoothness - minimum) / 0.2);
}

#endif // YOUNGBLOOD_REFLECTIONS_HLSL
