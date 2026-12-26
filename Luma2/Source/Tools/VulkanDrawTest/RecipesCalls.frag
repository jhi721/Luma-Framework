#version 450
// The clamp in a function, as glslang leaves it: for RecipesTest.cpp
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

vec4 Tonemap(vec4 value)
{
   return clamp(value * 3.0, 0.0, 1.0);
}

void main()
{
   color = Tonemap(uv.xyxy + vec4(0.375, 0.125, 0.875, 1.875));
}
