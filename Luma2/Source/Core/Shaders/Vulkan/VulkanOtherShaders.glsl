// VulkanOtherShaders.hpp's source, one build per stage (vert, tesc, tese, geom, frag, task, mesh), the last two with --target-env vulkan1.3:
// glslang -S <stage> -DSTAGE_<stage> --target-env vulkan1.0 -o <file> VulkanOtherShaders.glsl, then spirv-opt -O --strip-debug
#version 460 core
#if defined(STAGE_task) || defined(STAGE_mesh)
#extension GL_EXT_mesh_shader : require
#endif

// "LUMA": what they write is in no game's shader, so that a driver can't take one for the other. They never run.
const uint WORD = 0x4C554D41u;
const vec4 VALUE = vec4(uintBitsToFloat(WORD));

#ifdef STAGE_vert
out gl_PerVertex { vec4 gl_Position; };
void main() { gl_Position = VALUE; }
#elif defined(STAGE_tesc)
layout(vertices = 1) out;
out gl_PerVertex { vec4 gl_Position; } gl_out[];
void main()
{
   gl_out[gl_InvocationID].gl_Position = VALUE;
   gl_TessLevelOuter = float[4](VALUE.x, VALUE.x, VALUE.x, VALUE.x);
   gl_TessLevelInner = float[2](VALUE.x, VALUE.x);
}
#elif defined(STAGE_tese)
layout(triangles, equal_spacing, ccw) in;
out gl_PerVertex { vec4 gl_Position; };
void main() { gl_Position = VALUE; }
#elif defined(STAGE_geom)
layout(triangles) in;
layout(triangle_strip, max_vertices = 1) out;
out gl_PerVertex { vec4 gl_Position; };
void main()
{
   gl_Position = VALUE;
   EmitVertex();
}
#elif defined(STAGE_frag)
layout(location = 0) out vec4 color;
void main() { color = VALUE; }
#elif defined(STAGE_task)
layout(local_size_x = 1) in;
struct Payload { uint word; };
taskPayloadSharedEXT Payload payload;
void main()
{
   payload.word = WORD;
   EmitMeshTasksEXT(1, 1, 1);
}
#elif defined(STAGE_mesh)
layout(local_size_x = 1) in;
layout(triangles, max_vertices = 3, max_primitives = 1) out;
out gl_MeshPerVertexEXT { vec4 gl_Position; } gl_MeshVerticesEXT[];
void main()
{
   SetMeshOutputsEXT(3, 1);
   for (int i = 0; i < 3; i++)
      gl_MeshVerticesEXT[i].gl_Position = VALUE;
   gl_PrimitiveTriangleIndicesEXT[0] = uvec3(0, 1, 2);
}
#endif
