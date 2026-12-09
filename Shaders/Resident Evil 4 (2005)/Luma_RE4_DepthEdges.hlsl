// SMAA's predication signal from the scene depth (dgVoodoo's D24S8, standard depth cleared to 1, LESS_EQUAL). It stays bound as
// the bloom add's depth target until the clear after the HUD, and main.cpp reads it there. The plane deviation edge-ness of
// "DepthEdges.hlsl" on 1 / (1 - device depth): the tolerance is a fraction of view depth, so the unknown near plane cancels.
// With the game's MSAA on the depth is multisampled and can't be resolved: sample 0 is read.

#include "../Includes/DepthEdges.hlsl"
#include "Includes/GameCBuffers.hlsl"

Texture2D<float> depth : register(t0);      // R24_UNORM_X8 view of the scene depth, MSAA off
Texture2DMS<float> depth_ms : register(t1); // The same with MSAA on
RWTexture2D<float> uav : register(u0);      // R16_FLOAT predication signal (0 = on the local plane, 1 = edge)

cbuffer PredCB : register(b0)
{
   CB::DepthEdgesConstants edges;
}

float LoadViewDepth(int2 pixel)
{
   const float device_depth = edges.multisampled ? depth_ms.Load(pixel, 0) : depth.Load(int3(pixel, 0));
   return RelativeViewDepth(device_depth, false);
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   const int2 p = int2(id.xy);
   const float center = LoadViewDepth(p);
   const float left = LoadViewDepth(p - int2(1, 0));
   const float right = LoadViewDepth(p + int2(1, 0));
   const float top = LoadViewDepth(p - int2(0, 1));
   const float bottom = LoadViewDepth(p + int2(0, 1));
   uav[id.xy] = PlaneDeviationEdgenessMirrored(id.xy, center, left, right, top, bottom, center * max(edges.tolerance, 1e-4));
}
