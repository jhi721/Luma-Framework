#ifndef SRC_CAMERA_RELATIVE_HLSL
#define SRC_CAMERA_RELATIVE_HLSL

// The islands' world coordinates reach ~1000 units, where fp32 steps by 6e-5. A world-space projection cancels those down to a clip
// w of ~0.3 for the first-person view model, so its rounding moves the view model by up to a pixel, differently for every jitter
// phase (the jitter is baked into the view-projection rows): the view model wobbles and its motion vectors are noise. Here
// positions are taken relative to the camera before projecting: a translation minus the nearby camera position is exact, and the
// rows' translations drop out (the camera position projects to clip x, y, w = 0, jittered rows included).

// Uploaded by main.cpp ("ViewModelConstants") before the view model draws and the camera motion pass
cbuffer LumaViewModel : register(b11)
{
   // Rigid view models ("ViewModelRigidVS_*"): the previous world of their instance, from the engine's instance records. One entry
   // per engine dynamic vertex buffer the instance record may live in: the VS can't tell which one its instance stream comes from, so
   // it picks by the current rows. Entry e: rows [e * 6 + 0..2] the current world 3x4 (bitwise the instance's TEXCOORD4..6),
   // [e * 6 + 3..5] its previous world.
   float4 luma_rigid_rows[12];
   // xy: entry e written, zw: the engine frame of its write
   uint4 luma_rigid_state;
   // xyz: the previous frame's camera position (the per-view b2's c13), w: 0 if unknown
   float4 luma_previous_eye;
}

// The previous frame's camera position, or the current one (a static camera) if unknown
float3 LumaPreviousEye(float3 eye)
{
   return luma_previous_eye.w != 0.0 ? luma_previous_eye.xyz : eye;
}

// A row of a 3x4 world transform with its translation relative to "origin" (its component on that row)
float4 LumaRelativeRow(float4 row, float origin)
{
   return float4(row.xyz, row.w - origin);
}

// "position" through a 3x4 world transform, relative to "origin"
float3 LumaRelativePosition(float4 position, float4 row_0, float4 row_1, float4 row_2, float3 origin)
{
   return float3(dot(position, LumaRelativeRow(row_0, origin.x)), dot(position, LumaRelativeRow(row_1, origin.y)), dot(position, LumaRelativeRow(row_2, origin.z)));
}

// Clip x, y, w of a position relative to the camera the view-projection rows belong to
float3 LumaClipRelative(float3 relative, float4 row_x, float4 row_y, float4 row_w)
{
   return float3(dot(relative, row_x.xyz), dot(relative, row_y.xyz), dot(relative, row_w.xyz));
}

// UV motion (y down) from clip x, y, w "from" to "to"
float2 LumaClipMotion(float3 to, float3 from)
{
   return (to.xy / to.z - from.xy / from.z) * float2(0.5, -0.5);
}

// The camera motion pass's inputs: its b0 and the per-view b2 (CameraMotionVectors_0x923B088C)
struct LumaCameraMotionInputs
{
   float4 mv_bias_scale;    // xy: the current jitter, removed (UV), zw: the NDC to UV scale (0.5, -0.5)
   float4 prev_view_proj_x; // The previous frame's view-projection rows, unjittered
   float4 prev_view_proj_y;
   float4 prev_view_proj_w;
   float4 view_proj_x; // The current view-projection rows, jittered
   float4 view_proj_y;
   float4 view_proj_w;
   float4 depth_linearize;   // view z = (d * x + z) / -(d * y + w)
   float4 pixel_to_view_ray; // SV_Position.xy * xy + zw
   float4 view_to_world_x;
   float4 view_to_world_y;
   float4 view_to_world_z;
   float3 eye; // The camera position (b2 c13, the view to world rows' w)
};

// The camera motion (UV, current minus previous, y down, unjittered) of the static world point at device depth "depth" under the pixel
// "pixel" (SV_Position.xy). Relative to the camera with the previous camera position main.cpp uploads, else the stock world-space math.
float2 LumaCameraMotion(LumaCameraMotionInputs inputs, float2 pixel, float depth)
{
   const float2 zw = depth * inputs.depth_linearize.xy + inputs.depth_linearize.zw;
   const float view_z = zw.x / -zw.y;
   const float2 ray = pixel * inputs.pixel_to_view_ray.xy + inputs.pixel_to_view_ray.zw;
   const float4 view_pos = float4(ray * abs(view_z), -abs(view_z), 1);
   float2 ndc;
   float2 prev_ndc;
   if (luma_previous_eye.w != 0.0)
   {
      // The world position minus the camera position
      const float3 relative = float3(dot(view_pos.xyz, inputs.view_to_world_x.xyz), dot(view_pos.xyz, inputs.view_to_world_y.xyz), dot(view_pos.xyz, inputs.view_to_world_z.xyz));
      const float3 clip = LumaClipRelative(relative, inputs.view_proj_x, inputs.view_proj_y, inputs.view_proj_w);
      const float3 prev_clip = LumaClipRelative(relative + (inputs.eye - luma_previous_eye.xyz), inputs.prev_view_proj_x, inputs.prev_view_proj_y, inputs.prev_view_proj_w);
      ndc = clip.xy / clip.z;
      prev_ndc = prev_clip.xy / prev_clip.z;
   }
   else
   {
      const float4 world_pos = float4(dot(view_pos, inputs.view_to_world_x), dot(view_pos, inputs.view_to_world_y), dot(view_pos, inputs.view_to_world_z), 1);
      ndc = float2(dot(world_pos, inputs.view_proj_x), dot(world_pos, inputs.view_proj_y)) / dot(world_pos, inputs.view_proj_w);
      prev_ndc = float2(dot(world_pos, inputs.prev_view_proj_x), dot(world_pos, inputs.prev_view_proj_y)) / dot(world_pos, inputs.prev_view_proj_w);
   }
   return (ndc - prev_ndc) * inputs.mv_bias_scale.zw + inputs.mv_bias_scale.xy;
}

// GPU copies of the camera motion pass's b2 and b0, made by main.cpp right before that pass, for the draws after it that write their
// camera motion at their own depth (the CAMERA_MOTION_PS splice template, Luma_DI_MotionTemplates.hlsl)
cbuffer LumaCameraView : register(b9)
{
   float4 luma_camera_view[14];
}
cbuffer LumaCameraMotionConstants : register(b10)
{
   float4 luma_camera_motion[5];
}

LumaCameraMotionInputs LumaCopiedCameraMotionInputs()
{
   LumaCameraMotionInputs inputs;
   inputs.mv_bias_scale = luma_camera_motion[0];
   inputs.prev_view_proj_x = luma_camera_motion[1];
   inputs.prev_view_proj_y = luma_camera_motion[2];
   inputs.prev_view_proj_w = luma_camera_motion[4];
   inputs.view_proj_x = luma_camera_view[0];
   inputs.view_proj_y = luma_camera_view[1];
   inputs.view_proj_w = luma_camera_view[3];
   inputs.depth_linearize = luma_camera_view[8];
   inputs.pixel_to_view_ray = luma_camera_view[9];
   inputs.view_to_world_x = luma_camera_view[10];
   inputs.view_to_world_y = luma_camera_view[11];
   inputs.view_to_world_z = luma_camera_view[12];
   inputs.eye = luma_camera_view[13].xyz;
   return inputs;
}

// The previous world of the rigid instance whose current world rows are "world_row_*", or the current world if no entry holds them:
// the motion of a world-static item. The same VS draw highlighted items lying in the world, outside the hooked path, which need
// exactly that. With both entries holding them, the later write wins.
float3x4 LumaRigidPreviousWorld(float4 world_row_0, float4 world_row_1, float4 world_row_2)
{
   float3x4 previous_world = float3x4(world_row_0, world_row_1, world_row_2);
   bool found = false;
   uint found_frame = 0;
   [unroll] for (uint entry = 0; entry < 2; entry++)
   {
      const uint base = entry * 6;
      const bool same_current = all(asuint(luma_rigid_rows[base + 0]) == asuint(world_row_0)) && all(asuint(luma_rigid_rows[base + 1]) == asuint(world_row_1)) && all(asuint(luma_rigid_rows[base + 2]) == asuint(world_row_2));
      const uint frame = luma_rigid_state[entry + 2];
      if (luma_rigid_state[entry] != 0 && same_current && (!found || int(frame - found_frame) > 0))
      {
         previous_world = float3x4(luma_rigid_rows[base + 3], luma_rigid_rows[base + 4], luma_rigid_rows[base + 5]);
         found = true;
         found_frame = frame;
      }
   }
   return previous_world;
}

#endif // SRC_CAMERA_RELATIVE_HLSL
