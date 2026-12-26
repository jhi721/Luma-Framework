// VulkanOverlayShaders.hpp's source, one build per ENCODING:
// glslangValidator -V --target-env vulkan1.0 -DENCODING=<n> -x -o <file> VulkanOverlayShaders.frag, then spirv-opt -O --strip-debug
#version 450 core
layout(location = 0) out vec4 out_color;
// ImGui's bindings and inputs
layout(set = 0, binding = 0) uniform texture2D source;
layout(set = 1, binding = 0) uniform sampler source_sampler;
layout(location = 0) in struct { vec4 color; vec2 uv; } vertex;

// Replaced in the SPIR-V by the overlay's setting (OVERLAY_PAPER_WHITE_WORD)
const float PAPER_WHITE_NITS = 203.0;

vec3 DecodeSrgb(vec3 color)
{
   return mix(pow((max(color, 0.0) + 0.055) / 1.055, vec3(2.4)), color / 12.92, lessThanEqual(color, vec3(0.04045)));
}

vec3 EncodePq(vec3 nits)
{
   const vec3 y = pow(clamp(nits / 10000.0, 0.0, 1.0), vec3(0.1593017578125));
   return pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), vec3(78.84375));
}

void main()
{
   vec4 color = vertex.color * texture(sampler2D(source, source_sampler), vertex.uv);
   color.rgb = DecodeSrgb(color.rgb);
#if ENCODING == 1 // scRGB
   color.rgb = color.rgb * PAPER_WHITE_NITS / 80.0;
#elif ENCODING == 2 // HDR10
   const mat3 BT709_TO_BT2020 = mat3(0.6274039, 0.0690973, 0.0163914, 0.3292830, 0.9195404, 0.0880133, 0.0433131, 0.0113623, 0.8955953);
   color.rgb = EncodePq(BT709_TO_BT2020 * color.rgb * PAPER_WHITE_NITS);
#endif
   out_color = color;
}
