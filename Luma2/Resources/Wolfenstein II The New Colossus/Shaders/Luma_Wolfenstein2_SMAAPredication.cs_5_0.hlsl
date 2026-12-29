// Wolfenstein II: The New Colossus, SMAA's predication from the scene's depth (not inverted, the sky at 1). See "PlaneDeviationEdgeness" and "RelativeViewDepth".
#include "Includes/Effects/DepthEdges.hlsl"

Texture2D<float> Depth : register(t0);
RWTexture2D<float> Edgeness : register(u0);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   Edgeness[id.xy] = DepthPredicationEdgeness(Depth, id.xy, false);
}
