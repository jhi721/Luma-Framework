// DOOM Eternal, the ray traced reflections as rough surfaces show them. The game sends one exact mirror ray per pixel, so its rough surfaces have a sharp
// picture. Right before the composite (0xE0BE29F7, AMD's 0xE222EDBB), from images that it has bound. The passes, whose list is in ReflectionsBlur.hpp:
//  - "prepare_cs": what to blur, and the surfaces
//  - "blur_cs" with a step of 2, if a block of pixels is larger than 2 x 2: without it a small lamp would flicker as it moves through the blocks
//  - "shrink_cs": light and surfaces of blocks of pixels, about 540 lines of them
//  - "blur_cs" on the small images, with steps of ..., 4, 2 and 1 of their pixels. The wide ones come first: the narrow ones, which all blurred pixels have,
//    then leave no hard line between hits of different distances.
//  - "resolve_cs": the last step on the large image for what is blurred little, the small image for the rest, both in between, for the composite's two inputs.
//    "resolve_undimmed_cs" also does what Luma_DoomEternal_ReflectionsOcclusion.hlsl would do with them.
// The time of the large passes goes with the bytes they read and write: they take the light from the game's images each time instead of a copy without its weight.
// Nothing is random: the same input gives the same picture.
//
// The neighbours' rays are the ones of this pixel's lobe: what a ray hit at the distance t is seen in the mirror at the surface's distance D + t, so a lobe's
// angle takes t / (D + t) of itself on the screen. 0 at a contact. Across the plane of view and normal it's narrower, by their cosine.
#include "Includes/Common.hlsl"
#include "Includes/ReflectionSurface.hlsl"
#include "Includes/ReflectionsOcclusion.hlsl"

// Shared with ReflectionsBlur.hpp
cbuffer Constants : register(b0)
{
   float2 DepthProjection; // projectionmatrixz.zw, of a depth with near 0 and far 1
   float2 WeaponDepth; // Of what is nearer than x (the weapon): the bias y
   float3 FrustumTopLeft; // In the world, at a view depth of 1
   float MinSmoothness; // ssrParms.z: nothing is traced below it, and the weight fades in above it
   float3 FrustumX;
   int Step; // Between the pixels that are read, a power of 2
   float3 FrustumY;
   int BlockSize; // Of the small images, in pixels of the large ones
   float2 Size; // Of the screen, in pixels of this pass. Not whole for the small images, whose last blocks may be over its border.
   float MaxVariance; // Of all steps on these images, in their pixels squared
   float BlockVariance; // What a block and the way back from it have already. 0 on the large images.
};

static const float NoHit = 65504.0;
static const float MinWeight = 1.5 / 255.0; // A smaller one in the mask's 8 bits doesn't say what part of it was hit
static const float MinVariance = 0.1; // A third of a pixel. Below it the pixel stays as it is, to the last bit.
static const float MinSmallVariance = 1.0; // Of the small images, in their pixels: with less, blocks would show

// The view ray of a pixel, to a view depth of 1
float3 GetRay(int2 pixel)
{
   const float2 uv = (pixel + 0.5) / Size;
   return FrustumTopLeft + FrustumX * uv.x + FrustumY * uv.y;
}

// What SSR and rays may give together to a surface
float GetSurfaceWeight(float smoothness)
{
   return saturate(1.0 - (1.0 - smoothness) / (1.0 - MinSmoothness));
}

// The deviation, in radians, of the Gaussian for a GGX lobe. Half of its normals are within an angle of atan(alpha), a reflection turns twice as far as its
// normal, and half of a Gaussian is within 1.18 deviations: 1.7. A little more fits the game's lobe with its visibility (EternalBlurCheck).
float GetLobe(float alpha)
{
   return 1.8 * alpha;
}

struct Surface
{
   float3 normal;
   float depth; // View depth, 0 for what has no reflection of its own. Negative for the weapon, which has another depth range.
   float reach; // t / (D + t), above 0 for a depth that isn't 0
   float smoothness;
};

// 64 bits: the normal has 2 x 12, the smoothness the 8 of the game's image, the depth and the reach 16. The latter is above 0: `y` is 0 only without a surface.
uint2 PackSurface(float3 normal, float depth, float reach, float encodedSmoothness)
{
   normal /= abs(normal.x) + abs(normal.y) + abs(normal.z);
   const float2 folded = (1.0 - abs(normal.yx)) * float2(normal.x >= 0.0 ? 1.0 : -1.0, normal.y >= 0.0 ? 1.0 : -1.0);
   const uint2 octahedral = uint2(int2(round((normal.z < 0.0 ? folded : normal.xy) * 2047.0))) & 0xFFF;
   return uint2(octahedral.x | (octahedral.y << 12) | (uint(saturate(encodedSmoothness) * 255.0 + 0.5) << 24), (f32tof16(depth) << 16) | uint(clamp(reach * 65535.0 + 0.5, 1.0, 65535.0)));
}

float GetEncodedSmoothness(uint2 packed)
{
   return (packed.x >> 24) / 255.0;
}

// GetNormal() without its check and its branch, for what PackSurface() made. Most of the time of a neighbour goes here.
float3 GetPackedNormal(float2 encoded)
{
   float3 normal = float3(encoded, 1.0 - abs(encoded.x) - abs(encoded.y));
   const float fold = saturate(-normal.z);
   normal.xy += float2(normal.x >= 0.0 ? -fold : fold, normal.y >= 0.0 ? -fold : fold);
   return normalize(normal);
}

Surface UnpackSurface(uint2 packed)
{
   Surface surface;
   surface.normal = GetPackedNormal(float2(int2(packed.xx << uint2(20, 8)) >> 20) / 2047.0);
   surface.depth = f16tof32(packed.y >> 16);
   surface.reach = (packed.y & 0xFFFF) / 65535.0;
   surface.smoothness = GetSmoothness(GetEncodedSmoothness(packed));
   return surface;
}

// Octahedral, of its two sides the upper one, in 8 bits
float2 PackPlane(float3 normal)
{
   return 127.0 / 255.0 + 127.0 / 255.0 * normal.xy * ((normal.z < 0.0 ? -1.0 : 1.0) / (abs(normal.x) + abs(normal.y) + abs(normal.z)));
}

// Where a step perpendicular to the ray goes on the screen, in pixels per radian. The view's forward axis has a length of 1.
float2 Project(float3 direction, float3 ray)
{
   const float3 forward = FrustumTopLeft + (FrustumX + FrustumY) * 0.5;
   const float3 change = (direction - ray * dot(direction, forward)) * length(ray);
   return float2(dot(change, FrustumX) / dot(FrustumX, FrustumX), dot(change, FrustumY) / dot(FrustumY, FrustumY)) * Size;
}

// Of the lobe's ellipse on the screen: xx, yy, xy in pixels squared. 0 for what isn't blurred.
float3 GetCovariance(Surface surface, int2 pixel)
{
   // A surface of 1 is the game's mirror, though its highlights still have a lobe
   const float alpha = sqr(GetRoughness(surface.smoothness)), mirrorAlpha = sqr(GetRoughness(1.0));
   const float squareAlpha = max(sqr(alpha) - sqr(mirrorAlpha), 0.0);
   const float deviation = GetLobe(sqrt(squareAlpha)) * surface.reach;
   const float3 ray = GetRay(pixel);
   const float3 view = normalize(ray);
   const float cosine = dot(surface.normal, view);
   float3 inPlane = surface.normal - view * cosine;
   inPlane = dot(inPlane, inPlane) > 1e-6 ? inPlane : FrustumX - view * dot(FrustumX, view); // Any axis will do for a surface that faces the view
   inPlane = normalize(inPlane);
   // At flat angles the lobe is wider than the cosine says: fitted to the game's, within 10% up to 86 degrees and from a smoothness of 0.5 on
   const float squareCosine = max(sqr(cosine), 1e-6);
   const float shortScale = sqrt(squareCosine + 5.0 * sqr(squareAlpha) / (squareAlpha + 0.15 * squareCosine));
   const float2 longAxis = Project(inPlane, ray) * deviation;
   const float2 shortAxis = Project(cross(view, inPlane), ray) * (deviation * shortScale);
   const float3 covariance = float3(sqr(longAxis) + sqr(shortAxis), longAxis.x * longAxis.y + shortAxis.x * shortAxis.y);
   return surface.depth != 0.0 && max(covariance.x, covariance.y) > MinVariance && all(abs(covariance) < 1e12) ? covariance : 0.0; // NaN too
}

// 1 on the plane of the center, 0 off it. `planeDistance`: from it to a point that is `depthChange` deeper than the center and `width` beside it. More with
// those two, for a normal that is a few degrees off.
float GetPlaneWeight(float planeDistance, float depth, float depthChange, float width)
{
   return saturate(2.0 - abs(planeDistance) / (0.003 * depth + 0.04 * (abs(depthChange) + width)));
}

// ---- What is blurred: the light of the hits by their coverage, without the surface's own weight ----

Texture2D<float> DepthMap : register(t0); // Near 1, far 0
Texture2D<float4> SpecularMap : register(t1); // In alpha the signed square root of the smoothness
Texture2D<float2> NormalMap : register(t2); // Signed octahedral, in the world
Texture2D<float2> ReflectionsMaskMap : register(t3); // The reflection's weight, and whose it is / 255: 1 the opaque surface's
Texture2D<float4> ReflectionsMap : register(t4); // Light by the weight. In alpha -distance to the hit, -65504 for a miss, 0 without a ray.

RWTexture2D<uint2> PreparedSurfaceOutput : register(u0);
RWTexture2D<float2> PreparedPlaneOutput : register(u1); // The geometry's normal, without the normal map

float3 GetValidLight(float3 light)
{
   return light >= 0.0 ? min(light, 65504.0) : 0.0; // NaN too
}

bool IsOpaque(float2 mask)
{
   return uint(mask.y * 255.0 + 0.5) == 1;
}

// Between near 0 and far 1, as the game has it
float GetDepth(int2 pixel)
{
   return 1.0 - DepthMap.Load(int3(pixel, 0));
}

float GetViewDepth(float depth)
{
   depth += depth < WeaponDepth.x ? WeaponDepth.y : 0.0;
   return DepthProjection.y / (saturate(depth) + DepthProjection.x);
}

// From the nearer one in depth of the two neighbours in each axis
float3 GetPlaneNormal(int2 pixel, float3 position, float viewDepth)
{
   const int2 size = Size;
   float3 edges[2];
   [unroll] for (uint axis = 0; axis < 2; axis++)
   {
      const int2 offset = axis == 0 ? int2(1, 0) : int2(0, 1);
      const int2 before = max(pixel - offset, 0), after = min(pixel + offset, size - 1);
      const float beforeDepth = GetViewDepth(GetDepth(before)), afterDepth = GetViewDepth(GetDepth(after));
      const bool usesAfter = any(before == pixel && after != pixel) || !(any(after == pixel && before != pixel) || abs(beforeDepth - viewDepth) < abs(afterDepth - viewDepth));
      edges[axis] = usesAfter ? GetRay(after) * afterDepth - position : position - GetRay(before) * beforeDepth;
   }
   return normalize(cross(edges[0], edges[1]));
}

[numthreads(8, 8, 1)] void prepare_cs(uint3 id : SV_DispatchThreadID) {
   const int2 pixel = id.xy;
   const int3 texel = int3(pixel, 0);
   const float2 mask = ReflectionsMaskMap.Load(texel);
   const float4 reflection = ReflectionsMap.Load(texel);
   const float depth = GetDepth(pixel);
   const float encodedSmoothness = SpecularMap.Load(texel).a;
   const float surfaceWeight = GetSurfaceWeight(GetSmoothness(encodedSmoothness));
   // Without a ray there is nothing to say how wide the blur is, and nothing for the neighbours
   [branch] if (!IsOpaque(mask) || !(reflection.a < 0.0) || !(depth < 1.0) || !(surfaceWeight >= MinWeight))
   {
      PreparedSurfaceOutput[pixel] = 0; // The other isn't read without it
      return;
   }

   const float viewDepth = GetViewDepth(depth);
   const float3 position = GetRay(pixel) * viewDepth;
   const float3 planeNormal = GetPlaneNormal(pixel, position, viewDepth);
   const float reach = reflection.a <= -NoHit ? 1.0 : -reflection.a / (-reflection.a + length(position));
   PreparedSurfaceOutput[pixel] = PackSurface(GetNormal(NormalMap.Load(texel)), clamp(viewDepth, 1e-3, 65000.0) * (depth < WeaponDepth.x ? -1.0 : 1.0), reach, encodedSmoothness);
   PreparedPlaneOutput[pixel] = PackPlane(planeNormal);
}

// ---- What the steps read ----

Texture2D<float4> SignalMap : register(t0); // Light by coverage, and coverage
Texture2D<uint2> SurfaceMap : register(t1);
Texture2D<float2> PlaneMap : register(t2);

RWTexture2D<float4> SignalOutput : register(u0);
RWTexture2D<uint2> SurfaceOutput : register(u1);
RWTexture2D<float2> PlaneOutput : register(u2);

// Of a pixel with a surface. `isGames`: from the game's images, which have it by the surface's weight. Before the first step there is nothing else.
float4 GetSignal(int2 pixel, float smoothness, bool isGames)
{
   float4 signal;
   [branch] if (isGames)
   {
      const float surfaceWeight = GetSurfaceWeight(smoothness);
      signal = float4(min(GetValidLight(ReflectionsMap.Load(int3(pixel, 0)).rgb) / surfaceWeight, 65504.0), saturate(ReflectionsMaskMap.Load(int3(pixel, 0)).x / surfaceWeight));
   }
   else
   {
      signal = SignalMap.Load(int3(pixel, 0));
   }
   return signal;
}

// A pixel that others are compared with
struct Center
{
   Surface surface;
   float3 planeNormal;
   float rayHeight; // How far along that normal its view ray goes
   float2 rayHeightChange; // By pixel
   float roughness;
   float normalScale; // From the square of the distance between two normals to the exponent of 2
   float pixelWidth; // At its depth
};

Center GetCenter(Surface surface, int2 pixel)
{
   Center center;
   center.surface = surface;
   center.planeNormal = GetNormal(PlaneMap.Load(int3(pixel, 0)) * (255.0 / 127.0) - 1.0);
   center.rayHeight = dot(center.planeNormal, GetRay(pixel));
   center.rayHeightChange = float2(dot(center.planeNormal, FrustumX), dot(center.planeNormal, FrustumY)) / Size;
   center.roughness = GetRoughness(surface.smoothness);
   center.normalScale = -2.0 * 1.44269504 / sqr(GetLobe(sqr(center.roughness))); // log2(e)
   center.pixelWidth = length(FrustumX) / Size.x * abs(surface.depth);
   return center;
}

// 1 for a pixel on the same plane, `offset` pixels away. 0 for one off it, and between the weapon and the scene.
float GetPlaneSimilarity(Center center, Surface other, float2 offset)
{
   const float viewDepth = abs(center.surface.depth), otherDepth = abs(other.depth);
   const float width = max(abs(offset.x), abs(offset.y)) * center.pixelWidth;
   const float planeDistance = (center.rayHeight + dot(center.rayHeightChange, offset)) * otherDepth - center.rayHeight * viewDepth;
   return center.surface.depth * other.depth > 0.0 ? GetPlaneWeight(planeDistance, viewDepth, otherDepth - viewDepth, width) : 0.0;
}

// 1 for a pixel of the same surface, 0 for one of another
float GetSimilarity(Center center, Surface other, float2 offset)
{
   const float3 normalChange = other.normal - center.surface.normal;
   float similarity = GetPlaneSimilarity(center, other, offset);
   similarity *= exp2(dot(normalChange, normalChange) * center.normalScale); // Its ray left in another direction, by twice the angle: what the lobe has there
   similarity *= saturate(2.0 - abs(GetRoughness(other.smoothness) - center.roughness) * (1.0 / 0.07));
   return similarity;
}

// ---- The small images ----

// A block has the mean of the pixels with the same surface as one of them. A block of 2 x 2 also takes the ones around it, by half: they overlap.
// That one is next to the middle. In a block with one surface behind another it's in the front one or in the back one, by turns: so a pole, or a gap between
// two, has some of the blocks wherever it is.
[numthreads(8, 8, 1)] void shrink_cs(uint3 id : SV_DispatchThreadID) {
   const int2 first = id.xy * BlockSize;
   int2 chosen = first + (BlockSize - 1) / 2;
   uint2 packed = all(chosen < int2(Size)) ? SurfaceMap.Load(int3(chosen, 0)) : 0;
   const float side = ((id.x + id.y) & 1) == 0 ? 1.0 : -1.0; // The front or the back
   int2 outermost = 0;
   uint2 outermostPacked = 0;
   float outermostDepth = 1e6;
   uint2 inner[4]; // Of a block of 2 x 2
   int2 offset;
   for (offset.y = 0; offset.y < BlockSize; offset.y++)
   {
      for (offset.x = 0; offset.x < BlockSize; offset.x++)
      {
         const int2 pixel = first + offset;
         const uint2 otherPacked = all(pixel < int2(Size)) ? SurfaceMap.Load(int3(pixel, 0)) : 0;
         inner[(offset.y & 1) * 2 + (offset.x & 1)] = otherPacked;
         const float depth = abs(f16tof32(otherPacked.y >> 16)) * side;
         if (otherPacked.y != 0 && depth < outermostDepth)
         {
            outermost = pixel;
            outermostPacked = otherPacked;
            outermostDepth = depth;
         }
      }
   }
   [branch] if (packed.y == 0 || GetPlaneSimilarity(GetCenter(UnpackSurface(packed), chosen), UnpackSurface(outermostPacked), outermost - chosen) <= 0.0)
   {
      chosen = outermost;
      packed = outermostPacked;
   }
   [branch] if (packed.y == 0)
   {
      SurfaceOutput[id.xy] = 0;
      return;
   }

   const Center center = GetCenter(UnpackSurface(packed), chosen);
   float4 signal = 0.0;
   float3 normal = 0.0;
   float reach = 0.0, encodedSmoothness = 0.0, weights = 0.0;
   const int border = BlockSize == 2 ? 1 : 0;
   for (offset.y = -border; offset.y < BlockSize + border; offset.y++)
   {
      for (offset.x = -border; offset.x < BlockSize + border; offset.x++)
      {
         const int2 pixel = first + offset;
         const bool2 isInside = offset >= 0 && offset < BlockSize;
         uint2 otherPacked = 0;
         [branch] if (BlockSize == 2 && all(isInside))
         {
            otherPacked = inner[offset.y * 2 + offset.x];
         }
         else if (all(pixel >= 0) && all(pixel < int2(Size)))
         {
            otherPacked = SurfaceMap.Load(int3(pixel, 0));
         }
         [branch] if (otherPacked.y != 0)
         {
            const Surface other = UnpackSurface(otherPacked);
            const float weight = GetSimilarity(center, other, pixel - chosen) * min(other.reach / center.surface.reach, 1.0) * (isInside.x ? 1.0 : 0.5) * (isInside.y ? 1.0 : 0.5);
            signal += GetSignal(pixel, other.smoothness, BlockSize == 2) * weight;
            normal += other.normal * weight;
            reach += min(other.reach, center.surface.reach) * weight; // Far light among near hits doesn't make them blurred
            encodedSmoothness += GetEncodedSmoothness(otherPacked) * weight;
            weights += weight;
         }
      }
   }
   SignalOutput[id.xy] = signal / weights;
   SurfaceOutput[id.xy] = PackSurface(normalize(normal), center.surface.depth, reach / weights, encodedSmoothness / weights);
   PlaneOutput[id.xy] = PlaneMap.Load(int3(chosen, 0));
}

// ---- One step of the blur ----

// Of the ellipse, what is left for the steps on these images
float3 GetStepsCovariance(float3 covariance)
{
   const float largest = max(covariance.x, covariance.y);
   const float3 limited = covariance * (min(max(largest, BlockVariance > 0.0 ? MinSmallVariance : 0.0), MaxVariance) / max(largest, 1e-9));
   // On the large images each axis has its own limit: before blocks are made, the light is spread by what BlockVariance counts on, in the narrow one too
   covariance = float3(BlockVariance > 0.0 ? limited.xy : min(covariance.xy, MaxVariance), limited.z);
   covariance.xy = max(covariance.xy - BlockVariance, 0.0);
   const float slant = sqrt(covariance.x * covariance.y);
   return float3(covariance.xy, clamp(covariance.z, -slant, slant));
}

// The part of a variance that this step adds: the narrower ones come first, with at most half of their squares each
float3 GetStepVariance(float3 variance)
{
   const float square = float(Step) * float(Step);
   return clamp(variance - (square - 1.0) / 6.0, 0.0, square * 0.5);
}

// With the 8 neighbours at a distance of `Step`, whose weights have the variance that this step has to add, to the exact covariance. What a neighbour can't give
// stays the pixel's own. So an even light stays as it is at every edge, and nothing gets darker.
float4 GetBlurred(Center center, float3 covariance, int2 pixel, bool isGames)
{
   const float4 signal = GetSignal(pixel, center.surface.smoothness, isGames);
   const float largest = max(covariance.x, covariance.y);
   const float3 variances = GetStepVariance(float3(covariance.xy, largest));
   [branch] if (variances.z <= 0.0) return signal;
   int2 size;
   SignalMap.GetDimensions(size.x, size.y);
   const float2 axes = variances.xy / (2.0 * float(Step) * float(Step)); // Of both neighbours in an axis, each: at most 1/4
   // The slant of the ellipse is in the diagonals, as much as they can take
   const float smallest = min(axes.x, axes.y);
   const float slant = clamp(covariance.z / max(min(covariance.x, covariance.y), 1e-6), -1.0, 1.0) * smallest;
   const float diagonals = max(2.0 * axes.x * axes.y, abs(slant));
   const float2 straight = axes - diagonals;

   static const int2 Offsets[8] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(-1, -1), int2(1, -1), int2(-1, 1)};
   const float weights[8] = {straight.x, straight.x, straight.y, straight.y, (diagonals + slant) * 0.5, (diagonals + slant) * 0.5, (diagonals - slant) * 0.5, (diagonals - slant) * 0.5};
   float4 change = 0.0;
   [unroll] for (uint i = 0; i < 8; i++)
   {
      const int2 other = pixel + Offsets[i] * Step;
      [branch] if (weights[i] > 1e-5 && all(other >= 0) && all(other < size))
      {
         const Surface neighbour = UnpackSurface(SurfaceMap.Load(int3(other, 0)));
         // What is nearer in the mirror than the pixel's own is only seen from as near as that
         const float share = GetStepVariance(largest * min(sqr(neighbour.reach / center.surface.reach), 1.0)).x / variances.z;
         const float weight = weights[i] * share * GetSimilarity(center, neighbour, Offsets[i] * Step);
         [branch] if (weight > 0.0)
         {
            change += (GetSignal(other, neighbour.smoothness, isGames) - signal) * weight;
         }
      }
   }
   return max(signal + change, 0.0);
}

[numthreads(8, 8, 1)] void blur_cs(uint3 id : SV_DispatchThreadID) {
   const int2 pixel = id.xy;
   const uint2 packed = SurfaceMap.Load(int3(pixel, 0));
   [branch] if (packed.y != 0)
   {
      const Surface surface = UnpackSurface(packed);
      SignalOutput[pixel] = GetBlurred(GetCenter(surface, pixel), GetStepsCovariance(GetCovariance(surface, pixel)), pixel, BlockVariance == 0.0);
   }
}

// ---- The last step, and the composite's inputs ----

// The mask and the reflections stay at the registers of "prepare_cs"
Texture2D<float4> SmallSignalMap : register(t5);
Texture2D<uint2> SmallSurfaceMap : register(t6);
RWTexture2D<float4> ReflectionsOutput : register(u0);
RWTexture2D<float2> MaskOutput : register(u1);
// Only for "resolve_undimmed_cs"
Texture2D<float3> OcclusionMap : register(t7); // Can be smaller than the scene
Texture2D<float2> WorldNormalMap : register(t8); // NormalMap
SamplerState LinearSampler : register(s1);
RWTexture2D<float4> OcclusionOutput : register(u2);

// From the 3 x 3 blocks around the pixel, by a curve of the second degree, which is as wide everywhere in a block. `found`: how much of it is the same surface.
float4 GetSmallSignal(Center center, int2 pixel, out float found)
{
   int2 size;
   SmallSignalMap.GetDimensions(size.x, size.y);
   const float2 position = (pixel + 0.5) / BlockSize;
   const int2 block = position;
   const float2 inBlock = position - block - 0.5;
   const float2 weights[3] = {0.5 * sqr(0.5 - inBlock), 0.75 - sqr(inBlock), 0.5 * sqr(0.5 + inBlock)};
   float4 signal = 0.0;
   found = 0.0;
   [unroll] for (int y = 0; y < 3; y++)
   {
      [unroll] for (int x = 0; x < 3; x++)
      {
         const int2 other = block + int2(x, y) - 1;
         const uint2 packed = all(other >= 0) && all(other < size) ? SmallSurfaceMap.Load(int3(other, 0)) : 0;
         [branch] if (packed.y != 0)
         {
            const Surface surface = UnpackSurface(packed);
            const float weight = weights[x].x * weights[y].y * min(surface.reach / center.surface.reach, 1.0) * GetSimilarity(center, surface, (other + 0.5) * BlockSize - (pixel + 0.5));
            signal += SmallSignalMap.Load(int3(other, 0)) * weight;
            found += weight;
         }
      }
   }
   return signal / max(found, 1e-6);
}

void Resolve(int2 pixel, out float4 reflection, out float2 mask)
{
   reflection = ReflectionsMap.Load(int3(pixel, 0));
   reflection.rgb = GetValidLight(reflection.rgb);
   mask = ReflectionsMaskMap.Load(int3(pixel, 0));
   const uint2 packed = SurfaceMap.Load(int3(pixel, 0));
   [branch] if (packed.y != 0)
   {
      const Surface surface = UnpackSurface(packed);
      const float3 covariance = GetCovariance(surface, pixel);
      const float largest = max(covariance.x, covariance.y);
      [branch] if (largest > 0.0)
      {
         const Center center = GetCenter(surface, pixel);
         // Both have together the variance that is wanted, where it's more than the one's and less than the other's
         const float smallPart = saturate((largest - MaxVariance) / (MinSmallVariance * BlockSize * BlockSize - MaxVariance));
         float4 small = 0.0;
         float found = 0.0;
         [branch] if (smallPart > 0.0)
         {
            small = GetSmallSignal(center, pixel, found);
         }
         const float part = smallPart * saturate(found * 10.0);
         float4 blurred = small;
         [branch] if (part < 1.0)
         {
            blurred = lerp(GetBlurred(center, GetStepsCovariance(covariance), pixel, BlockSize == 2), small, part);
         }
         const float surfaceWeight = GetSurfaceWeight(surface.smoothness);
         reflection.rgb = blurred.rgb * surfaceWeight;
         mask.x = saturate(blurred.a) * surfaceWeight;
      }
   }
}

[numthreads(8, 8, 1)] void resolve_cs(uint3 id : SV_DispatchThreadID) {
   float4 reflection;
   float2 mask;
   Resolve(id.xy, reflection, mask);
   ReflectionsOutput[id.xy] = reflection;
   MaskOutput[id.xy] = mask;
}

[numthreads(8, 8, 1)] void resolve_undimmed_cs(uint3 id : SV_DispatchThreadID) {
   float4 reflection;
   float2 mask;
   Resolve(id.xy, reflection, mask);
   float3 occlusion = RoundOcclusion(OcclusionMap.SampleLevel(LinearSampler, (id.xy + 0.5) / Size, 0.0));
   [branch] if (IsOpaque(mask))
   {
      UndoOcclusion(GetNormal(WorldNormalMap.Load(int3(id.xy, 0))), reflection.rgb, mask.x, occlusion);
   }
   ReflectionsOutput[id.xy] = reflection;
   MaskOutput[id.xy] = mask;
   OcclusionOutput[id.xy] = float4(occlusion, 1.0);
}
