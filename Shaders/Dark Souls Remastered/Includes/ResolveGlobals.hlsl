// The $Globals rows (PS cb0) the game's TAA resolve 0xBC8A0BAF reprojects with (the FXAA and Off modes' motion blur builder 0x8B1862D5
// has the same): the depth position (NDC, y up, device depth) times the inverse view-clip, divided, plus the camera delta, times the
// previous view-clip. For the resolve's bypass and the motion vector fill, which runs with the same buffer at CS b0.
#ifndef LUMA_DSR_RESOLVE_GLOBALS
#define LUMA_DSR_RESOLVE_GLOBALS

// This frame's jitter in NDC (y up), the game's, measured from the resolve's $Globals (main.cpp "DrawTAAResolve"), 0 without one: in the
// depth and the jittered view-clip (c63..c66), not in these rows nor in the object motion vectors
#define JitterRT float2(LumaData.CustomData3, LumaData.CustomData4)

cbuffer _Globals : register(b0)
{
   float4 depth_linearize : packoffset(c8);                 // view z = w / (device depth * z + y)
   float4 screen_size : packoffset(c12);                    // W, H, 1 / W, 1 / H
   float4 blur_scale : packoffset(c57);                     // xy the motion blur's scale, z its maximum length
   row_major float4x4 inverse_view_clip : packoffset(c58);  // c58..c61
   row_major float4x4 previous_view_clip : packoffset(c74); // c74, c75, c77 (c76, the previous clip z, is unused)
   float4 camera_delta : packoffset(c78);
}

#endif // LUMA_DSR_RESOLVE_GLOBALS
