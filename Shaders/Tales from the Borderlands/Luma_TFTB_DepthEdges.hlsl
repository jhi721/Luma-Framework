// SMAA's predication signal from the game's linear depth (R32F, written by "0xA0DB5141" as cb4[34].y / (device depth - cb4[34].x), so
// proportional to view depth). This is the plane deviation edge-ness of "DepthEdges.hlsl", with a tolerance relative to the center's
// depth so the unknown scale cancels. We don't use "DepthExtractTolerance": its 1e-3 depth floor is above most of this depth's range
// (~2e-5 to 0.2).
// Adapted from the Kung Fu Panda mod's "Luma_KFP_DepthEdges.hlsl" (which linearizes a hardware depth first).

#include "../Includes/DepthEdges.hlsl"
#include "Includes/GameCBuffers.hlsl"

cbuffer DepthEdges : register(b0)
{
   CB::DepthEdgesConstants constants;
};

Texture2D<float> depth : register(t0); // The game's linear depth
RWTexture2D<float> uav : register(u0); // R8_UNORM predication signal (0 = on the local plane, 1 = edge)

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   const int3 p = int3(id.xy, 0);
   const float centerZ = depth.Load(p);
   uav[id.xy] = PlaneDeviationEdgenessMirrored(id.xy, centerZ, depth.Load(p - int3(1, 0, 0)), depth.Load(p + int3(1, 0, 0)), depth.Load(p - int3(0, 1, 0)), depth.Load(p + int3(0, 1, 0)),
                                               max(centerZ * constants.tolerance, 1e-12));
}
