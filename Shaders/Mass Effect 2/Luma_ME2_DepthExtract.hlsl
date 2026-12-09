// Mass Effect 2 (2010) SMAA predication signal, ported from ME1 2007. There's no depth texture: UE3 packs linear depth
// in the fp16 scene's alpha, captured at the uber draw. A plain difference fails (a plane's change grows as z^2), so
// this is the tangent plane deviation (see "PlaneDeviationEdgenessMirrored"), in [0,1], and a threshold of 0.5 holds at
// any scale.

#include "../Includes/DepthEdges.hlsl"

Texture2D<float4> scene : register(t0); // fp16 scene colour; .w carries linear depth in Unreal units
RWTexture2D<float> uav : register(u0);  // R16_FLOAT predication signal (0 = on the local plane, 1 = edge)

cbuffer PredCB : register(b0)
{
   float4 P; // P.x = relative tolerance: plane deviation counted as a full edge, as a fraction of view depth
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   const int3 p = int3(id.xy, 0);
   const float centerZ = scene.Load(p).w;
   const float leftZ = scene.Load(p - int3(1, 0, 0)).w;
   const float rightZ = scene.Load(p + int3(1, 0, 0)).w;
   const float topZ = scene.Load(p - int3(0, 1, 0)).w;
   const float bottomZ = scene.Load(p + int3(0, 1, 0)).w;

   // Depth-proportional tolerance: what matters scales with distance. Both terms are required: the slope adjustment
   // alone degrades toward the vanishing point, and a depth-proportional threshold alone cannot reject a grazing plane.
   uav[id.xy] = PlaneDeviationEdgenessMirrored(id.xy, centerZ, leftZ, rightZ, topZ, bottomZ, DepthExtractTolerance(centerZ, P.x));
}
