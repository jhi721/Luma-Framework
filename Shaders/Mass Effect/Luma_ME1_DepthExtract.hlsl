// The SMAA predication signal, ported from TW2. There's no depth texture: UE3 packs linear depth in the fp16 scene's
// alpha, and a plain difference fails (a plane's change grows as z^2), so this is the tangent plane deviation (see
// "PlaneDeviationEdgenessMirrored", based on "XeGTAO_CalculateEdges"), in [0,1].

#include "../Includes/DepthEdges.hlsl"
#include "Includes/GameCBuffers.hlsl"

Texture2D<float4> scene : register(t0); // fp16 scene color, .w is the linear depth in Unreal units
RWTexture2D<float> uav : register(u0);  // R16_FLOAT predication signal (0 = on the local plane, 1 = edge)

cbuffer PredCB : register(b0)
{
   CB::DepthExtractConstants extract;
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   const int3 p = int3(id.xy, 0);
   const float centerZ = scene.Load(p).w;
   const float leftZ = scene.Load(p - int3(1, 0, 0)).w;
   const float rightZ = scene.Load(p + int3(1, 0, 0)).w;
   const float topZ = scene.Load(p - int3(0, 1, 0)).w;
   const float bottomZ = scene.Load(p + int3(0, 1, 0)).w;

   // A depth proportional tolerance, as what matters scales with distance. Both terms are needed: the slope adjustment
   // alone degrades toward the vanishing point, and a depth proportional threshold alone can't reject a grazing plane.
   uav[id.xy] = PlaneDeviationEdgenessMirrored(id.xy, centerZ, leftZ, rightZ, topZ, bottomZ, DepthExtractTolerance(centerZ, extract.tolerance));
}
