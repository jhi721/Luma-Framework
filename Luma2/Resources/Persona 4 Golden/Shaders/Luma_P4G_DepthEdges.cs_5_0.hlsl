// Makes SMAA's predication mask from the scene depth (D24S8, not reversed), which Main.cpp ("DrawPredication") copies into an R24G8
// texture. It's the plane deviation from "DepthEdges.hlsl", measured on 1 / (1 - device depth). That is proportional to view depth, and the
// tolerance is a fraction of view depth, so we need no camera constants.

#include "Includes/Common.hlsl"
#include "Includes/Effects/DepthEdges.hlsl"

Texture2D<float> depth : register(t0); // R24_UNORM_X8_TYPELESS view of the scene depth copy
RWTexture2D<float> uav : register(u0); // R8_UNORM predication signal (0 = on the local plane, 1 = edge)

// CustomData3 is the plane deviation counted as a full edge, as a fraction of view depth
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   uav[id.xy] = DepthPredicationEdgeness(depth, id.xy, false, LumaData.CustomData3);
}
