// SMAA's predication signal from the scene depth (dgVoodoo's D24S8, standard depth, LESS_EQUAL; the pre-rendered background writes it
// through oDepth, so its edges count too): the plane deviation edge-ness of "DepthEdges.hlsl" on 1 / (1 - device depth). The tolerance
// is a fraction of view depth, so the unknown near plane cancels. Thief Remastered's form.

#include "../Includes/DepthEdges.hlsl"

Texture2D<float> depth : register(t0); // R24_UNORM_X8_TYPELESS view of the scene depth
RWTexture2D<float> uav : register(u0); // R16_FLOAT predication signal (0 = on the local plane, 1 = edge)

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   uav[id.xy] = DepthPredicationEdgeness(depth, id.xy, false);
}
