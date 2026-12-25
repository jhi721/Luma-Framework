// What VariantsTest.cpp's shaders that read Luma's textures and static samplers share
#include "Includes/Core/Common.hlsl"
#include "Includes/Core/Samplers.hlsl"

Texture2D<float4> test_file : register(t114, LUMA_TEXTURE_SPACE); // Its columns are 0 to 3 in red
Texture2D<float4> test_never : register(t115, LUMA_TEXTURE_SPACE); // Nothing makes it: it reads zero
Texture2D<float4> test_sized : register(t118, LUMA_TEXTURE_SPACE); // As wide as the test wants

// In the second column's right half and past the right edge: what a sampler with the filter and the address mode reads
bool Reads(SamplerState source, float inside, float outside)
{
   return abs(test_file.SampleLevel(source, float2(0.45, 0.5), 0).r - inside) < 0.02 && abs(test_file.SampleLevel(source, float2(1.2, 0.5), 0).r - outside) < 0.02;
}

// 2 and 16 times test_sized's width, or 1000 and a bit for each thing that's wrong
uint CheckTextures()
{
   uint wrong = 0;
   wrong |= LumaSettings.GamePaperWhiteNits > 0.0 ? 0 : 1;
   wrong |= test_file.Load(int3(2, 0, 0)).b == 0.375 ? 0 : 2;
   wrong |= any(test_never.Load(int3(0, 0, 0)).rgb != 0.0) ? 4 : 0;
   wrong |= Reads(LumaPointClampSampler, 1.0, 3.0) ? 0 : 8;
   wrong |= Reads(LumaLinearClampSampler, 1.3, 3.0) ? 0 : 16;
   wrong |= Reads(LumaLinearWrapSampler, 1.3, 0.3) ? 0 : 32;
   wrong |= Reads(LumaAnisotropicWrapSampler, 1.3, 0.3) ? 0 : 64;
   wrong |= Reads(LumaPointWrapSampler, 1.0, 0.0) ? 0 : 128;
   uint2 size;
   test_sized.GetDimensions(size.x, size.y);
   return wrong != 0 ? 1000 + wrong : 2 + 16 * size.x;
}
