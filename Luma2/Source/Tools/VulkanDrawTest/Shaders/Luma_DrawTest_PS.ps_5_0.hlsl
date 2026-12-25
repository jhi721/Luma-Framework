#include "Includes/Core/Common.hlsl"

Texture2D<float4> source : register(t0); // Zero without one

cbuffer Constants : register(b0) { float4 color; }

void main(float4 position : SV_Position, out float4 first : SV_Target0, out float4 second : SV_Target1)
{
   first = color + LumaData.CustomData3 + source.Load(int3(position.xy, 0));
   second = first * 2.0;
}
