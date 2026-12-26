// Run.cmd's copy has the hash of the game's ReplacedPS in its name
#include "Includes/Core/Common.hlsl"
#include "Includes/Core/Samplers.hlsl"

Texture2D<float4> test_rt : register(t112, LUMA_TEXTURE_SPACE);
Texture2D<float4> test_uav : register(t113, LUMA_TEXTURE_SPACE);
Texture2D<float4> test_file : register(t114, LUMA_TEXTURE_SPACE);
Texture2D<float4> test_never : register(t115, LUMA_TEXTURE_SPACE); // Nothing makes it: it reads zero
Texture2D<float4> test_copy : register(t116, LUMA_TEXTURE_SPACE);
Texture2D<float4> test_reference : register(t117, LUMA_TEXTURE_SPACE);
Texture2D<float4> test_sized : register(t118, LUMA_TEXTURE_SPACE);

void main(float4 position : SV_Position, out float4 first : SV_Target0, out float4 second : SV_Target1)
{
   const int3 pixel = int3(position.xy, 0);
   uint2 size;
   test_sized.GetDimensions(size.x, size.y);
   first.r = test_rt.Load(pixel).r;
   first.g = test_uav.Load(pixel).g;
   first.b = test_file.SampleLevel(LumaLinearClampSampler, 0.5, 0).b + test_never.Load(int3(0, 0, 0)).r;
   first.a = size.x + test_sized.Load(int3(0, 0, 0)).a;
   second.rgb = test_copy.Load(pixel).rgb;
   second.a = test_reference.Load(pixel).r;
}
