#ifndef SRC_INSTANCE_PREVIOUS_HLSL
#define SRC_INSTANCE_PREVIOUS_HLSL

// The engine's instanced path (CMesh::DrawInstanced) streams each instance's current world 3x4 (TEXCOORD4..6) but never its previous
// one. main.cpp captures both from the engine's instance records and uploads them here, only for draws where some instance moved;
// otherwise t32 is unbound, "GetDimensions" returns 0 entries and nothing is loaded. Two entries per instance, one per engine dynamic
// vertex buffer the instance stream may come from: entry SV_InstanceID * 2 + table.
struct LumaInstanceWorlds
{
   float4 current[3];
   float4 previous[3];
};
StructuredBuffer<LumaInstanceWorlds> luma_instance_worlds : register(t32);

// True if the instance moved: an entry's current rows equal "row_*" (the instance's TEXCOORD4..6) bitwise, table 0 first, and its
// previous rows differ. "previous_*" then hold its previous world, else the current one (no object motion).
bool LumaInstancePreviousWorld(uint instance_id, float4 row_0, float4 row_1, float4 row_2, out float4 previous_0, out float4 previous_1, out float4 previous_2)
{
   previous_0 = row_0;
   previous_1 = row_1;
   previous_2 = row_2;
   uint entries, stride;
   luma_instance_worlds.GetDimensions(entries, stride);
   // Table 1 first so that a table 0 match overwrites it. Only the matching entry's previous rows are loaded.
   uint match = 2;
   [branch] if (entries != 0)
   {
      [unroll] for (int table = 1; table >= 0; table--)
      {
         const uint entry = instance_id * 2 + table;
         if (all(asuint(luma_instance_worlds[entry].current[0]) == asuint(row_0)) && all(asuint(luma_instance_worlds[entry].current[1]) == asuint(row_1)) && all(asuint(luma_instance_worlds[entry].current[2]) == asuint(row_2)))
         {
            match = table;
         }
      }
   }
   bool moved = false;
   [branch] if (match != 2)
   {
      const uint entry = instance_id * 2 + match;
      previous_0 = luma_instance_worlds[entry].previous[0];
      previous_1 = luma_instance_worlds[entry].previous[1];
      previous_2 = luma_instance_worlds[entry].previous[2];
      moved = any(asuint(previous_0) != asuint(row_0)) || any(asuint(previous_1) != asuint(row_1)) || any(asuint(previous_2) != asuint(row_2));
   }
   return moved;
}

#endif // SRC_INSTANCE_PREVIOUS_HLSL
