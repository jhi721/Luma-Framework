// DOOM Eternal, what goes around Core's XeGTAO in place of the game's directional occlusion (0xE16AF1A5, 0x84BF7890, 0x9CBF7A73): its depth, normals and
// motion from the game's, and its result as the game's shaders read it: 0.5 + 0.5 * (the mean direction that is occluded, in the world). Each takes
// (1 - saturate(dot(direction, its own normal))^0.7)^2 of it, sampled bilinearly. All at half the scene's size.
#include "Includes/Common.hlsl"
#include "Includes/Effects/MotionVectorFill.hlsl"

// Shared with AmbientOcclusion.hpp
cbuffer AoInputs : register(b0)
{
   float4 ViewToWorldX; // World.x = dot(xyz, view), looking down -Z, Y up
   float4 ViewToWorldY;
   float4 ViewToWorldZ;
   float4 UvToView; // The occlusion's UV to view space at a depth of 1: scale, offset
   float2 DepthProjection; // View depth = x / (depth + y), 1 is near
   uint2 Size; // The occlusion's
   uint2 SceneSize;
   float2 VelocityScale; // From UV of the scene to the occlusion's, 0 without a velocity
   float GunMinDepth; // The first person gun is nearer
   float GunScale;
   float MaxDistance; // Where the occlusion has faded out, in meters
   float Padding;
}

Texture2D<float4> Source0 : register(t0);
Texture2D<float4> Source1 : register(t1);
Texture2D<float4> Source2 : register(t2);

RWTexture2D<float> DepthOutput : register(u0);
RWTexture2D<float4> NormalOutput : register(u1); // In Core's view space, z away from the camera. In w how much of the occlusion stays, 0 in the sky.
RWTexture2D<float2> MotionOutput : register(u2); // Previous - current UV, or MOTION_VECTOR_MARKER

float LoadDepth(int2 pixel)
{
   return saturate(Source0.Load(int3(clamp(pixel, 0, int2(Size) - 1), 0)).x);
}

// The depth's change per pixel, which is the same all over a plane: of the side that goes on straight for two pixels, or of both
float GetSlope(int2 pixel, int2 axis)
{
   // The last one of an odd size that is rounded up has one row of the scene's pixels, a shorter step away: the slope of the one before it
   if (any(pixel * axis * 2 + axis > int2(SceneSize) - 1))
   {
      pixel -= axis;
   }
   const float center = LoadDepth(pixel);
   const float before = LoadDepth(pixel - axis), after = LoadDepth(pixel + axis);
   const float beforeBend = LoadDepth(pixel - axis * 2) - 2.0 * before + center;
   const float afterBend = LoadDepth(pixel + axis * 2) - 2.0 * after + center;
   const float tiny = 1e-30;
   const float beforeWeight = all(pixel >= axis * 2) ? sqr(afterBend) + tiny : 0.0;
   const float afterWeight = all(pixel + axis * 2 < int2(Size)) ? sqr(beforeBend) + tiny : 0.0;
   return ((center - before) * beforeWeight + (after - center) * afterWeight) / (beforeWeight + afterWeight);
}

// Half size depth (the farthest of each 2x2, without the gun's bias), the geometry's ids (0: the gun) and the velocity (current - previous UV, from 1 on
// where only the camera moves), both of the scene's size
[numthreads(8, 8, 1)] void inputs_cs(uint3 id : SV_DispatchThreadID) {
   if (any(id.xy >= Size))
      return;
   const int2 pixel = id.xy;
   const float depth = LoadDepth(pixel);
   float viewDepth = DepthProjection.x / max(depth + DepthProjection.y, 1e-6);
   bool isGun = depth > GunMinDepth;
   bool isMoving = VelocityScale.x > 0.0;
   [unroll] for (uint i = 0; i < 4; i++)
   {
      const int3 tap = int3(min(id.xy * 2 + uint2(i & 1, i >> 1), SceneSize - 1), 0);
      isGun = isGun && Source1.Load(tap).x == 0.0;
      // The farthest pixel is behind what moves
      isMoving = isMoving && Source2.Load(tap).x < 1.0;
   }

   // On a plane, 1 / view depth is linear on the screen, and its gradient there is along the normal
   const float2 ray = (pixel + 0.5) / Size * UvToView.xy + UvToView.zw;
   const float2 slope = float2(GetSlope(pixel, int2(1, 0)), GetSlope(pixel, int2(0, 1))) * Size / UvToView.xy;
   const float3 normal = float3(slope, depth + DepthProjection.y - dot(ray, slope));
   NormalOutput[id.xy] = depth > 0.0 ? float4(-normal / max(length(normal), 1e-30), saturate((MaxDistance - viewDepth) / 5.0)) : float4(0.0, 0.0, -1.0, 0.0);

   // Towards the camera the gun looks the same from there, and is in front of the near plane
   DepthOutput[id.xy] = isGun ? viewDepth * GunScale : viewDepth;
   MotionOutput[id.xy] = isMoving ? -Source2.Load(int3(min(id.xy * 2, SceneSize - 1), 0)).xy * VelocityScale : MOTION_VECTOR_MARKER;
}

RWTexture2D<float4> EncodedOutput : register(u0);

// About as dark as the game's own occlusion gets at its medium quality, measured in EternalAoCheck's scenes. XeGTAO alone gets almost black.
static const float MinVisibility = 0.13;

// How long the direction along the normal is for the visibility
float GetLength(float visibility)
{
   return visibility < 1.0 ? pow(1.0 - sqrt(max(visibility, MinVisibility)), 1.0 / 0.7) : 0.0;
}

float3 ToWorld(float3 direction)
{
   direction.z = -direction.z;
   return float3(dot(ViewToWorldX.xyz, direction), dot(ViewToWorldY.xyz, direction), dot(ViewToWorldZ.xyz, direction));
}

// Visibility, and the normals of "inputs_cs". Along the normal alone, two walls that meet would each read half of the other's direction, as light in the
// corner. So the direction is also turned in the surface's plane, to what suits the 3x3 pixels around with their normals: least squares, which leaves
// what the pixel itself reads as it is.
[numthreads(8, 8, 1)] void encode_cs(uint3 id : SV_DispatchThreadID) {
   if (any(id.xy >= Size))
      return;
   const float4 surface = Source1.Load(int3(id.xy, 0));
   [branch] if (surface.w <= 0.0)
   {
      EncodedOutput[id.xy] = float4(0.5, 0.5, 0.5, 1.0);
      return;
   }
   const float3 normal = surface.xyz;
   const float3 tangent = normalize(cross(abs(normal.y) < 0.9 ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0), normal));
   const float3 bitangent = cross(normal, tangent);
   const float center = GetLength(lerp(1.0, Source0.Load(int3(id.xy, 0)).x, surface.w));
   [branch] if (center <= 0.0)
   {
      // 8 bits don't have 0.5. So this is the last half before it, behind the surface on each axis, whatever is rounded: nothing is occluded then.
      EncodedOutput[id.xy] = float4(0.5 - (ToWorld(normal) > 0.0 ? 1.0 : -1.0) * exp2(-12.0), 1.0);
      return;
   }
   // Without the damping the small differences between the normals of one surface would turn it far
   const float damping = 0.1;
   float3 squares = float3(damping, 0.0, damping); // xx, xy, yy
   float2 products = 0.0;
   [unroll] for (int y = -1; y <= 1; y++)
   {
      [unroll] for (int x = -1; x <= 1; x++)
      {
         const int3 tap = int3(clamp(int2(id.xy) + int2(x, y), 0, int2(Size) - 1), 0);
         const float4 other = Source1.Load(tap);
         const float2 tilt = float2(dot(tangent, other.xyz), dot(bitangent, other.xyz)) * (other.w > 0.0 ? 1.0 : 0.0);
         squares += float3(tilt.x * tilt.x, tilt.x * tilt.y, tilt.y * tilt.y);
         products += tilt * (GetLength(lerp(1.0, Source0.Load(tap).x, other.w)) - center * dot(normal, other.xyz));
      }
   }
   float2 turn = float2(squares.z * products.x - squares.y * products.y, squares.x * products.y - squares.y * products.x) / (squares.x * squares.z - squares.y * squares.y);
   // By 45 degrees at most, which is what two walls at a right angle need. At the edges of thin objects the neighbors want more than any direction has.
   turn *= saturate(center / max(length(turn), 1e-6));
   // Three quarters long at most, with MinVisibility, so it fits into 0 to 1
   EncodedOutput[id.xy] = float4(ToWorld(normal * center + tangent * turn.x + bitangent * turn.y) * 0.5 + 0.5, 1.0);
}
