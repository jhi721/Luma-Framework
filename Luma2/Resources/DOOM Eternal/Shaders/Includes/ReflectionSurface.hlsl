#ifndef DOOM_ETERNAL_REFLECTION_SURFACE_HLSL
#define DOOM_ETERNAL_REFLECTION_SURFACE_HLSL

// What the composite with ray traced reflections reads of a surface, decoded as the game does. Used after "Includes/Common.hlsl".

// 0 where it isn't above 0, as the game reads it: nothing is traced there
float GetSmoothness(float encoded)
{
   const float signedSmoothness = encoded * 2.0 - 1.0;
   return signedSmoothness > 0.0 ? min(sqr(signedSmoothness), 1.0) : 0.0;
}

// The square root of the game's GGX alpha
float GetRoughness(float smoothness)
{
   return sqr(1.0 - smoothness * 0.8);
}

float3 GetNormal(float2 encoded)
{
   encoded = all(abs(encoded) < 65504.0) ? encoded : 0.0; // NaN too
   float3 normal = float3(encoded, 1.0 - abs(encoded.x) - abs(encoded.y));
   if (normal.z < 0.0)
   {
      normal.xy = (1.0 - abs(encoded.yx)) * float2(encoded.x >= 0.0 ? 1.0 : -1.0, encoded.y >= 0.0 ? 1.0 : -1.0);
   }
   return normalize(normal);
}

#endif // DOOM_ETERNAL_REFLECTION_SURFACE_HLSL
