// PS_LinearDepthCameraVelocity, drawn full screen with VS_2dPosTex0 0xA993990F. Vanilla writes the linear view depth to RT0 (R32F)
// and the camera velocity to RT1 (R8G8_UNORM), which we write without the jitter. We add RT2, the R16G16_FLOAT motion vectors
// that C++ binds for SR and SMAA T2x (unbound otherwise). The object velocity pass draws over both velocity targets. See
// "Includes/Velocity.hlsl".

#include "Includes/Velocity.hlsl"

cbuffer MultiPerViewportCB : register(b0)
{
   float4 g_VP_Unused0[27];
   float2 g_VP_LinearDepthConsts; // Linear depth = y / (x - device depth)
}

SamplerState g_PointClampSampler : register(s0);
Texture2D<float4> g_ViewDepthBuffer : register(t0);
// Luma's wind motion (UV motion as two halves, view depth bits) of the swaying instanced G-buffer draws, bound by C++ with the motion
// vectors (see "Luma_SO_WindMotionVectors.hlsl"). Unbound, it loads 0: no wind.
Texture2D<uint2> g_WindMotion : register(t1);

// The wind motion's depth against the final one, relative: a mismatch is a surface drawn in front later, or an alpha test hole
#define WIND_MOTION_DEPTH_TOLERANCE 0.002

void main(float4 v0 : SV_POSITION0, float2 v1 : TEXCOORD0, out float o0 : SV_Target0, out float2 o1 : SV_Target1, out float2 o2 : SV_Target2)
{
   const float device_depth = g_ViewDepthBuffer.SampleLevel(g_PointClampSampler, v1, 0).x;
   const float view_depth = g_VP_LinearDepthConsts.y / (g_VP_LinearDepthConsts.x - device_depth);
   o0 = view_depth;

   const float3 prev_view_pos = PreviousViewPosition(v1, view_depth);
   VelocityOutputs(v1, prev_view_pos.xy * rcp(max(prev_view_pos.z, 0.1)), o1, o2);

   // The wind only reaches the motion vectors: the vanilla velocity's readers (motion blur, SSR) never had it
   const uint2 wind = g_WindMotion.Load(int3(v0.xy, 0));
   const float wind_depth = asfloat(wind.y);
   if (wind_depth > 0.0 && abs(wind_depth - view_depth) <= WIND_MOTION_DEPTH_TOLERANCE * view_depth)
   {
      o2 += float2(f16tof32(wind.x), f16tof32(wind.x >> 16)) * g_MBV_VelocityScale.xy;
   }
}
