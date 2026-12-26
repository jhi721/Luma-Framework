// SMAA's predication: how far each pixel is from its neighbors' plane, 0 (on it) to 1 (an edge). The depth is decoded first, as its encoding
// is quadratic: a plane isn't one in it.

#include "Includes/Common.hlsl"
#include "Includes/Effects/DepthEdges.hlsl"
#include "Includes/SceneDepth.hlsl"

Texture2D<float4> scene : register(t0);
RWTexture2D<float> edges : register(u0);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   const int3 p = int3(id.xy, 0);
   const float center = DecodeSceneDepth(scene.Load(p).a);
   const float left = DecodeSceneDepth(scene.Load(p - int3(1, 0, 0)).a);
   const float right = DecodeSceneDepth(scene.Load(p + int3(1, 0, 0)).a);
   const float top = DecodeSceneDepth(scene.Load(p - int3(0, 1, 0)).a);
   const float bottom = DecodeSceneDepth(scene.Load(p + int3(0, 1, 0)).a);
   edges[id.xy] = PlaneDeviationEdgenessMirrored(id.xy, center, left, right, top, bottom, DepthExtractTolerance(center, LumaData.CustomData3));
}
