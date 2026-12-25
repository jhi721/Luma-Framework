// What a 32 bit Vulkan game shows where the upscaler of its 64 bit helper writes nothing: the color of the frame, scaled
cbuffer SeedConstants : register(b0)
{
   uint2 OutputSize;
   float2 UVScale; // Of the render area in the color
   float2 MaxUV; // Its last texels' centers
};

Texture2D<float4> sourceColor : register(t0);
SamplerState linearSampler : register(s0);
RWTexture2D<float4> outputColor : register(u0);

[numthreads(8, 8, 1)] void main(uint3 vDispatchThreadId : SV_DispatchThreadID) {
   if (any(vDispatchThreadId.xy >= OutputSize))
      return;
   float2 uv = (vDispatchThreadId.xy + 0.5) / OutputSize * UVScale;
   outputColor[vDispatchThreadId.xy] = sourceColor.SampleLevel(linearSampler, min(uv, MaxUV), 0);
}
