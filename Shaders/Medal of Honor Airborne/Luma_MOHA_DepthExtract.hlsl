// Medal of Honor: Airborne SMAA predication signal, ported from The Witcher 2 ("Luma_TW2_DepthExtract.hlsl"). The game has
// no depth texture: UE3 packs linear depth in Unreal units into the alpha of the fp16 scene color, already bound at t0 on
// the hooked final pass (measured; the sky pins at the fp16 maximum 65504, so it isn't device depth). Rescaling it wouldn't
// work: SMAA's predication is a plain first difference between adjacent pixels, and on linear depth a plane's per pixel
// change grows as z^2, so a distant floor moves more than a nearby silhouette and no remap or threshold fixes that ratio.
// So we measure the deviation from the local tangent plane (see "DepthEdges.hlsl"), against the left and top neighbors
// only, as SMAA compares the center against the left on one axis and against the top on the other. Normalized by the
// center depth, it's a unitless edge-ness in [0, 1], so SMAA_PREDICATION_THRESHOLD stays 0.5 whatever the scale, FOV or
// resolution: tune RelativeTolerance.x instead.

#include "../Includes/DepthEdges.hlsl"

Texture2D<float4> scene : register(t0); // fp16 scene color, alpha = linear depth in Unreal units
RWTexture2D<float> uav : register(u0);  // R16_FLOAT predication signal (0 = on the local plane, 1 = edge)

cbuffer PredCB : register(b0)
{
   float4 RelativeTolerance; // .x = plane deviation counted as a full edge, as a fraction of view depth
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   const int3 p = int3(id.xy, 0);
   const float centerZ = scene.Load(p).w;
   const float leftZ = scene.Load(p - int3(1, 0, 0)).w;
   const float rightZ = scene.Load(p + int3(1, 0, 0)).w;
   const float topZ = scene.Load(p - int3(0, 1, 0)).w;
   const float bottomZ = scene.Load(p + int3(0, 1, 0)).w;

   // Both terms are needed: the slope adjustment alone degrades toward the vanishing point, and a depth proportional
   // tolerance alone can't reject a grazing plane.
   uav[id.xy] = PlaneDeviationEdgenessMirrored(id.xy, centerZ, leftZ, rightZ, topZ, bottomZ, DepthExtractTolerance(centerZ, RelativeTolerance.x));
}
