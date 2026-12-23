#include "Includes/Color/Color.hlsl"

Texture2D tex : register(t0);
RWTexture2D<float4> uav : register(u0);

float get_karis_weight(float3 color)
{
    const float luma = GetLuminance(color);
    return rcp(1.0 + luma);
}

[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID)
{
    // Cross pattern. TODO: Test other patterns.
    //   a
    // b c d
    //   e
    uint width, height;
    tex.GetDimensions(width, height);
    const int2 last = int2(width, height) - 1;
    const int2 pixel = dtid.xy;
    // A load past the edge reads 0, which would weigh the most
    const float3 a = tex.Load(int3(pixel.x, max(pixel.y - 1, 0), 0)).rgb;
    const float3 b = tex.Load(int3(max(pixel.x - 1, 0), pixel.y, 0)).rgb;
    const float4 c = tex.Load(int3(pixel, 0));
    const float3 d = tex.Load(int3(min(pixel.x + 1, last.x), pixel.y, 0)).rgb;
    const float3 e = tex.Load(int3(pixel.x, min(pixel.y + 1, last.y), 0)).rgb;

    // Do Karis average.
    float4 sum = float4(a, 1.0) * get_karis_weight(a);
    sum += float4(b, 1.0) * get_karis_weight(b);
    sum += float4(c.rgb, 1.0) * get_karis_weight(c.rgb);
    sum += float4(d, 1.0) * get_karis_weight(d);
    sum += float4(e, 1.0) * get_karis_weight(e);
    sum.rgb *= rcp(sum.a);

    uav[dtid.xy] = float4(sum.rgb, c.a);
}