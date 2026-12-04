// A KEX texture readback of a render target we upgraded to fp16 (main.cpp "TextureReadback"): the target as the vanilla
// R8G8B8A8_UNORM rows, at the start of each row of an R16G16B16A16 texture (two pixels per texel), the bytes the game copies out of
// its staging texture. Saturated as the vanilla UNORM target stored them.

Texture2D<float4> source : register(t0);
RWTexture2D<uint4> packed : register(u0);

uint PackUnorm8(float4 color)
{
   const uint4 c = uint4(round(saturate(color) * 255.0));
   return c.r | (c.g << 8) | (c.b << 16) | (c.a << 24);
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   uint width, height;
   source.GetDimensions(width, height);
   const uint x = id.x * 2;
   if (x >= width || id.y >= height)
      return;
   const uint first = PackUnorm8(source.Load(int3(x, id.y, 0)));
   const uint second = (x + 1 < width ? PackUnorm8(source.Load(int3(x + 1, id.y, 0))) : 0);
   // Little endian: R16 holds the first pixel's R and G bytes, G16 its B and A, then the second pixel
   packed[id.xy] = uint4(first & 0xFFFF, first >> 16, second & 0xFFFF, second >> 16);
}
