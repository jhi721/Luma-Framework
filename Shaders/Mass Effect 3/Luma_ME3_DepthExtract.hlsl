// SMAA predication signal (ME1 2007 / TW2 port). There's no depth texture to read: UE3 packs 1 - device Z in the fp16
// scene alpha, which the uber turns into view depth as 1 / (min(a, 65504) * MinZ_MaxZRatio.z - MinZ_MaxZRatio.w) with
// MinZ_MaxZRatio = cb4[10] (measured (9.99, 0.001, 0.1001, 0.0001)). ME1's alpha is already linear, here every tap is
// decoded the same way before the test. A plain difference fails (a plane's change grows as z^2), so this is the
// tangent-plane deviation of "XeGTAO_CalculateEdges", in [0,1].

#include "../Includes/DepthEdges.hlsl"

Texture2D<float4> scene : register(t0); // fp16 scene colour, .w carries 1 - device Z
RWTexture2D<float> uav : register(u0);  // R16_FLOAT predication signal (0 = on the local plane, 1 = edge)

cbuffer PredCB : register(b0)
{
   float4 P; // P.x = relative tolerance: plane deviation counted as a full edge, as a fraction of view depth
}

// A GPU copy of the uber's own PS constants (dgVoodoo b4), taken at the uber draw of the same frame.
cbuffer UberConstants : register(b1)
{
   float4 UberPsConstants[236];
}

float ViewDepth(int3 p)
{
   const float z = min(scene.Load(p).w, 65504.0) * UberPsConstants[10].z - UberPsConstants[10].w;
   return z > 0.0 ? rcp(z) : 65504.0; // the uber's rcp guard maps to "far"; clamp it to a finite fp16-scale value
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   const int3 p = int3(id.xy, 0);
   const float centerZ = ViewDepth(p);
   const float leftZ = ViewDepth(p - int3(1, 0, 0));
   const float rightZ = ViewDepth(p + int3(1, 0, 0));
   const float topZ = ViewDepth(p - int3(0, 1, 0));
   const float bottomZ = ViewDepth(p + int3(0, 1, 0));

   // Depth-proportional tolerance, as what matters scales with distance. Both terms are needed: the slope adjustment
   // alone degrades toward the vanishing point, and a depth-proportional threshold alone can't reject a grazing plane.
   uav[id.xy] = PlaneDeviationEdgenessMirrored(id.xy, centerZ, leftZ, rightZ, topZ, bottomZ, DepthExtractTolerance(centerZ, P.x));
}
