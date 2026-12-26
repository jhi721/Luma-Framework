// What goes around Core's XeGTAO and GT-VBAO in Check.py: the scenes, traced, with their depth, normals and motion, what rays make of their
// occlusion, and the passes that a game has for half the size.
#include "Includes/Effects/HalfSizeOcclusion.hlsl"
#include "Includes/Effects/MotionVectorFill.hlsl"

#ifdef SCENE
#define MAX_OBJECTS 768

struct Object
{
   float4 Center; // w: 1 for a sphere
   float4 Extent; // Half the size, or the radius
   float4 Rotation; // Quaternion, object to world
   float4 Movement; // Since the last frame. w: 1 if it moves on its own
};

cbuffer Scene : register(b0)
{
   float4 Origin; // The camera's
   float4 Axes[3]; // Right, up and forward
   float4 PreviousOrigin;
   float4 PreviousAxes[3];
   float2 UvToViewMul;
   float2 UvToViewAdd; // With the jitter
   float2 ViewToUvMul; // Without it
   uint2 Size;
   uint Count;
   uint RayIndex;
   float Radius;
   float Falloff;
   Object Objects[MAX_OBJECTS];
}

static const float FAR = 1000.0;

float3 Rotate(float3 v, float4 q)
{
   return v + 2.0 * cross(q.xyz, cross(q.xyz, v) + q.w * v);
}

// Distance and normal of what a ray meets first, FAR without anything. An object's own surface isn't met from inside.
float Trace(float3 origin, float3 ray, float limit, out float3 normal, out uint index)
{
   float nearest = limit;
   normal = 0.0;
   index = MAX_OBJECTS;
   for (uint i = 0; i < Count; i++)
   {
      const Object object = Objects[i];
      const float3 offset = origin - object.Center.xyz;
      if (object.Center.w > 0.5)
      {
         const float a = dot(ray, ray), b = dot(offset, ray), c = dot(offset, offset) - object.Extent.x * object.Extent.x;
         const float root = b * b - a * c;
         const float distance = (-b - sqrt(max(root, 0.0))) / a;
         if (root > 0.0 && distance > 1e-4 && distance < nearest)
         {
            nearest = distance;
            normal = normalize(offset + ray * distance);
            index = i;
         }
         continue;
      }
      const float4 inverse = float4(-object.Rotation.xyz, object.Rotation.w);
      const float3 localRay = Rotate(ray, inverse);
      const float3 direction = float3(abs(localRay.x) < 1e-9 ? 1e-9 : localRay.x, abs(localRay.y) < 1e-9 ? 1e-9 : localRay.y, abs(localRay.z) < 1e-9 ? 1e-9 : localRay.z);
      const float3 localOrigin = Rotate(offset, inverse);
      const float3 t0 = (-object.Extent.xyz * sign(direction) - localOrigin) / direction;
      const float3 t1 = (object.Extent.xyz * sign(direction) - localOrigin) / direction;
      const float enter = max(max(t0.x, t0.y), t0.z), leave = min(min(t1.x, t1.y), t1.z);
      if (enter < leave && enter > 1e-4 && enter < nearest)
      {
         nearest = enter;
         const float3 face = t0.x == enter ? float3(1, 0, 0) : (t0.y == enter ? float3(0, 1, 0) : float3(0, 0, 1));
         normal = Rotate(-face * sign(direction), object.Rotation);
         index = i;
      }
   }
   return nearest;
}

float3 GetRay(uint2 pixel)
{
   const float2 view = (pixel + 0.5) / Size * UvToViewMul + UvToViewAdd;
   return Axes[0].xyz * view.x + Axes[1].xyz * view.y + Axes[2].xyz;
}

RWTexture2D<float> DepthOutput : register(u0); // View Z
RWTexture2D<float4> NormalOutput : register(u1); // View space, z away from the camera
RWTexture2D<float2> MotionOutput : register(u2); // Previous - current UV of what moves on its own, or MOTION_VECTOR_MARKER
RWTexture2D<float> IndexOutput : register(u3);

[numthreads(8, 8, 1)] void scene_cs(uint2 pixel : SV_DispatchThreadID) {
   if (any(pixel >= Size))
      return;
   const float3 ray = GetRay(pixel);
   float3 normal;
   uint index;
   const float depth = Trace(Origin.xyz, ray, FAR, normal, index);
   float2 motion = MOTION_VECTOR_MARKER;
   if (index < MAX_OBJECTS && Objects[index].Movement.w > 0.5)
   {
      const float3 position = Origin.xyz + ray * depth;
      const float3 now = position - Origin.xyz, before = position - Objects[index].Movement.xyz - PreviousOrigin.xyz;
      const float2 current = float2(dot(now, Axes[0].xyz), dot(now, Axes[1].xyz)) / dot(now, Axes[2].xyz);
      const float2 previous = float2(dot(before, PreviousAxes[0].xyz), dot(before, PreviousAxes[1].xyz)) / dot(before, PreviousAxes[2].xyz);
      motion = (previous - current) * ViewToUvMul;
   }
   if (index == MAX_OBJECTS)
      normal = -Axes[2].xyz;
   DepthOutput[pixel] = depth;
   NormalOutput[pixel] = float4(dot(normal, Axes[0].xyz), dot(normal, Axes[1].xyz), dot(normal, Axes[2].xyz), 0.0);
   MotionOutput[pixel] = motion;
   IndexOutput[pixel] = index == MAX_OBJECTS ? -1.0 : float(index);
}

// Cosine weighted rays, with XeGTAO's falloff over the radius. Adds to what the passes before found.
Texture2D<float> LastTruth : register(t0);
RWTexture2D<float> TruthOutput : register(u0);
#define TRUTH_RAYS 16

uint Hash(uint v)
{
   v = (v ^ 61u) ^ (v >> 16);
   v *= 9u;
   v ^= v >> 4;
   v *= 0x27d4eb2du;
   return v ^ (v >> 15);
}

[numthreads(8, 8, 1)] void truth_cs(uint2 pixel : SV_DispatchThreadID) {
   if (any(pixel >= Size))
      return;
   const float3 ray = GetRay(pixel);
   float3 normal;
   uint index;
   const float depth = Trace(Origin.xyz, ray, FAR, normal, index);
   float visibility = TRUTH_RAYS;
   if (index < MAX_OBJECTS)
   {
      const float3 position = Origin.xyz + ray * depth + normal * 1e-3;
      const float3 tangent = normalize(cross(abs(normal.y) < 0.9 ? float3(0, 1, 0) : float3(1, 0, 0), normal));
      const float3 bitangent = cross(normal, tangent);
      const uint seed = Hash(pixel.x + Hash(pixel.y));
      const float2 shift = float2(seed & 0xFFFF, seed >> 16) / 65536.0;
      visibility = 0.0;
      for (uint i = 0; i < TRUTH_RAYS; i++)
      {
         const float2 random = frac(shift + (RayIndex * TRUTH_RAYS + i) * float2(0.7548776662466927, 0.5698402909980532));
         const float angle = random.x * 6.283185307, side = sqrt(random.y);
         const float3 direction = tangent * (cos(angle) * side) + bitangent * (sin(angle) * side) + normal * sqrt(1.0 - random.y);
         float3 hitNormal;
         uint hitIndex;
         const float distance = Trace(position, direction, Radius, hitNormal, hitIndex);
         visibility += hitIndex == MAX_OBJECTS ? 1.0 : saturate((distance - Radius * (1.0 - Falloff)) / (Radius * Falloff));
      }
   }
   visibility /= TRUTH_RAYS;
   TruthOutput[pixel] = RayIndex == 0 ? visibility : lerp(LastTruth.Load(int3(pixel, 0)), visibility, 1.0 / (RayIndex + 1));
}
#else

cbuffer HalfSize : register(b0)
{
   float2 UvToViewMul;
   float2 UvToViewAdd;
   uint2 Size;
   uint FrameIndex;
   uint Padding;
}

Texture2D<float> Depth : register(t0);
Texture2D<float4> Normals : register(t1);

float3 GetRay(float2 position)
{
   return float3(position / Size * UvToViewMul + UvToViewAdd, 1.0);
}

// Of each 2x2 one pixel. PICK 1: the first, as games do. 0: the nearest and the farthest one in turns, as a checkerboard, 2: the nearest,
// 3: the farthest, 4: another one per frame
#ifndef PICK
#define PICK 1
#endif

Texture2D<float2> Motion : register(t2);
RWTexture2D<float> HalfDepth : register(u0);
RWTexture2D<float4> HalfNormals : register(u1);
RWTexture2D<float2> HalfMotion : register(u2);

[numthreads(8, 8, 1)] void inputs_cs(uint2 id : SV_DispatchThreadID) {
   if (any(id >= Size / 2))
      return;
#if PICK == 0 || PICK == 2 || PICK == 3
   const bool takesNearest = PICK == 2 || (PICK == 0 && ((id.x + id.y) & 1) == 0);
   uint2 pixel = 0;
   float viewDepth = 0.0;
   [unroll] for (uint i = 0; i < 4; i++)
   {
      const uint2 candidate = id * 2 + uint2(i & 1, i >> 1);
      const float candidateDepth = Depth.Load(int3(candidate, 0));
      if (i == 0 || (takesNearest ? candidateDepth < viewDepth : candidateDepth > viewDepth))
      {
         pixel = candidate;
         viewDepth = candidateDepth;
      }
   }
#else
   const uint corner = PICK == 1 ? 0u : (FrameIndex * 3u) & 3u;
   const uint2 pixel = id * 2 + uint2(corner & 1, corner >> 1);
   const float viewDepth = Depth.Load(int3(pixel, 0));
#endif
   const float3 normal = Normals.Load(int3(pixel, 0)).xyz;
   HalfDepth[id] = GetHalfSizeDepth(viewDepth, normal, GetRay(pixel + 0.5), GetRay(id * 2 + 1.0));
   HalfNormals[id] = float4(normal, 0.0);
   HalfMotion[id] = Motion.Load(int3(pixel, 0));
}

Texture2D<float> HalfVisibility : register(t2);
Texture2D<float> HalfDepthInput : register(t3);
RWTexture2D<float> VisibilityOutput : register(u0);

// From the 2x2 around the pixel, what is on its plane
[numthreads(8, 8, 1)] void upsample_cs(uint2 id : SV_DispatchThreadID) {
   if (any(id >= Size))
      return;
   const float viewDepth = Depth.Load(int3(id, 0));
   const float3 normal = normalize(Normals.Load(int3(id, 0)).xyz);
   const HalfSizeTaps taps = GetHalfSizeTaps(id);
   float visibility = 0.0;
   float weights = 0.0;
   [unroll] for (uint i = 0; i < 4; i++)
   {
      const uint2 offset = uint2(i & 1, i >> 1);
      const uint2 tap = uint2(clamp(taps.First + int2(offset), 0, int2(Size / 2) - 1));
      const float weight = GetHalfSizeWeight(taps, offset, HalfDepthInput.Load(int3(tap, 0)), GetRay(tap * 2 + 1.0), viewDepth, normal, GetRay(id + 0.5));
      visibility += HalfVisibility.Load(int3(tap, 0)) * weight;
      weights += weight;
   }
   VisibilityOutput[id] = saturate(visibility / weights);
}
#endif
