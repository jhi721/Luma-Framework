#ifndef DOOM_ETERNAL_REFLECTIONS_OCCLUSION_HLSL
#define DOOM_ETERNAL_REFLECTIONS_OCCLUSION_HLSL

// The directional occlusion of the composite with ray traced reflections, and how to take it off the reflections. Used after "Includes/Common.hlsl".

static const float MaxHalf = 65504.0;

// As it will be stored in 16 bits, so that the composite's factor is this one's
float3 RoundOcclusion(float3 encoded)
{
   return round(saturate(encoded) * 65535.0) / 65535.0;
}

// The composite's factor
float GetOcclusion(float3 encoded, float3 normal)
{
   const float light = saturate(1.0 - pow(saturate(dot(encoded * 2.0 - 1.0, normal)), 0.7));
   return sqr(sqr(light));
}

// Of an opaque surface. `weight`: the reflection's, in the mask.
void UndoOcclusion(float3 normal, inout float3 reflections, inout float weight, inout float3 occlusion)
{
   const float factor = GetOcclusion(occlusion, normal);
   if (max3(reflections) < factor * MaxHalf)
   {
      reflections /= factor;
   }
   else
   {
      // The quotient doesn't fit. The probes are too dark here to be seen next to the reflection: none, with a direction behind the surface, which occludes nothing.
      weight = 1.0;
      occlusion = normal < 0.0 ? 1.0 : 0.0;
   }
}

#endif // DOOM_ETERNAL_REFLECTIONS_OCCLUSION_HLSL
