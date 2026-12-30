// The app's shaders. VARIANT makes a second one of each, with another hash.
cbuffer Object : register(b0)
{
   float4 color;
   row_major float3x4 world; // c1
   row_major float4x4 view_projection; // c4
};

Texture2D textures[4] : register(t0);
SamplerState linear_sampler : register(s0);

float4 Scene_VS(float3 position : POSITION, out float2 uv : TEXCOORD) : SV_Position
{
   uv = position.xy * (VARIANT + 1);
   return mul(view_projection, float4(mul(world, float4(position, 1.0)), 1.0));
}

float4 Scene_PS(float4 position : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
   float4 result = VARIANT;
   [unroll] for (uint i = 0; i < 4; i++)
      result += textures[i].Sample(linear_sampler, uv);
   return result;
}
