#ifndef SRC_RIGID_VIEW_MODEL_HLSL
#define SRC_RIGID_VIEW_MODEL_HLSL

// The previous world of a first-person rigid instanced item ("ViewModelRigidVS_*"), uploaded by main.cpp ("RigidViewModelConstants")
// right before the draw from the engine's instance records. One entry per engine dynamic vertex buffer the
// instance record may live in: the VS can't tell which one its instance stream comes from, so it picks by the current rows.
cbuffer LumaRigidViewModel : register(b11)
{
   // Entry e: rows [e * 6 + 0..2] the current world 3x4 (bitwise the instance's TEXCOORD4..6), [e * 6 + 3..5] its previous world
   float4 luma_rigid_rows[12];
   // xy: entry e written, zw: the engine frame of its write
   uint4 luma_rigid_state;
}

// The previous world of the instance whose current world rows are "world_row_*", or the current world if no entry holds them: the
// motion of a world-static item. The same VS draw highlighted items lying in the world, outside the hooked path, which need exactly
// that. With both entries holding them, the later write wins.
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

#endif // SRC_RIGID_VIEW_MODEL_HLSL
