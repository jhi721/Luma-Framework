#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
// MotionTest.cpp's shader with its constants as DXVK 3 has D3D9's on AMD: at an address in the push constants. They are Unreal Engine 3's: the camera's rows, the
// translation of the world (c5), the object's rows, then the bones', named by the vertex.
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Registers
{
   vec4 c[64];
};

layout(push_constant) uniform Pushes
{
   layout(offset = 16) uint64_t registers;
};

// DXVK keeps no address in a variable
#define REGISTERS Registers(registers)

layout(location = 0) in vec3 position;
layout(location = 1) in uint bone;

void main()
{
   const uint first = 10 + bone * 3;
   const vec4 vertex = vec4(position, 1.0);
   const vec3 local = vec3(dot(REGISTERS.c[first], vertex), dot(REGISTERS.c[first + 1], vertex), dot(REGISTERS.c[first + 2], vertex));
   const vec4 world = local.x * REGISTERS.c[6] + local.y * REGISTERS.c[7] + local.z * REGISTERS.c[8] + REGISTERS.c[9];
   gl_Position = world.x * REGISTERS.c[0] + world.y * REGISTERS.c[1] + world.z * REGISTERS.c[2] + world.w * REGISTERS.c[3];
}
