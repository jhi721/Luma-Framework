#version 460
#extension GL_EXT_samplerless_texture_functions : require
// A game's pixel shader with inputs and outputs that HLSL doesn't make. It's only read, never run.
layout(location = 1) in Block
{
   vec4 pair[2];
   mat3 turn;
   vec4 last;
};
layout(location = 8) flat in dvec4 wide;
layout(set = 0, binding = 0) buffer Writable { uint value; } writable;
layout(set = 0, binding = 1) readonly buffer ReadOnly { uint value; } read_only;
layout(set = 0, binding = 2) uniform texture2D image;
layout(location = 1) out vec4 targets[2];

void main()
{
   writable.value = 1;
   targets[0] = pair[1] + vec4(turn[2], 0.0) + vec4(wide) + texelFetch(image, ivec2(0), 0);
   targets[1] = last * float(read_only.value);
}
