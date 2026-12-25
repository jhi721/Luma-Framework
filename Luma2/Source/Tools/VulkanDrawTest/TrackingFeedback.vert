#version 450
// TrackingTest.cpp's shader for transform feedback, which HLSL can't declare
layout(xfb_buffer = 0, xfb_offset = 0, xfb_stride = 16, location = 0) out vec4 captured;

void main()
{
   captured = vec4(1.0);
   gl_Position = vec4(gl_VertexIndex == 1 ? 3.0 : -1.0, gl_VertexIndex == 2 ? 3.0 : -1.0, 0.5, 1.0);
}
