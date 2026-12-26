#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
// MotionTest.cpp's shader with the object's place in the push constants, next to the address of a buffer without a declared size. Each has a camera, as rows.
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Rows
{
   vec4 rows[];
};

layout(push_constant) uniform Pushes
{
   vec4 camera[4];
   vec2 place;
   float time;
   layout(offset = 80) uint64_t rows;
};

layout(location = 0) in vec3 position;

void main()
{
   const vec4 world = vec4(position + vec3(place, time * 0.001), 1.0);
   const vec4 view = vec4(dot(Rows(rows).rows[0], world), dot(Rows(rows).rows[1], world), dot(Rows(rows).rows[2], world), dot(Rows(rows).rows[3], world));
   gl_Position = vec4(dot(camera[0], view), dot(camera[1], view), dot(camera[2], view), dot(camera[3], view));
}
