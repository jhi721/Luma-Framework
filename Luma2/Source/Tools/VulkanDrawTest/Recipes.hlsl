// RecipesTest.cpp's shaders, compiled to SPIR-V by Run.py, which the recipes in Recipes patch
float4 RecipesVS(uint id : SV_VertexID, out float2 uv : TEXCOORD0) : SV_Position
{
   uv = float2(id == 1 ? 2.0 : 0.0, id == 2 ? 2.0 : 0.0);
   return float4(uv * 2.0 - 1.0, 0.5, 1.0);
}

// (0.5, 0.25, 1, 2) at the first texel, whose uv is 0.125
float4 GetColor(float2 uv) { return uv.xyxy + float4(0.375, 0.125, 0.875, 1.875); }

// The clamp of a product
float4 RecipesClampedPS(float2 uv : TEXCOORD0) : SV_Target0 { return saturate(GetColor(uv) * 3.0); }

// The same product without the clamp, which the module's callback adds
float4 RecipesCallbackPS(float2 uv : TEXCOORD0) : SV_Target0 { return GetColor(uv) * 3.0; }

// Where recipes add Luma's resources
float4 RecipesResourcesPS(float2 uv : TEXCOORD0) : SV_Target0 { return GetColor(uv) * 5.0; }

// Where one adds a texture that Luma doesn't have
float4 RecipesUnknownPS(float2 uv : TEXCOORD0) : SV_Target0 { return GetColor(uv) * 7.0; }

// Whose output one writes again at the end, with an output more that has no attachment
float4 RecipesOutputPS(float2 uv : TEXCOORD0) : SV_Target0 { return GetColor(uv) * 9.0; }

// Whose output one writes to after the shader's own write
float4 RecipesStoredPS(float2 uv : TEXCOORD0) : SV_Target0 { return GetColor(uv) * 11.0; }

// Where one gathers from a texture of Luma's
float4 RecipesGatherPS(float2 uv : TEXCOORD0) : SV_Target0 { return GetColor(uv) * 13.0; }

// Where one needs what the device doesn't have enabled
float4 RecipesRefusedPS(float2 uv : TEXCOORD0) : SV_Target0 { return GetColor(uv) * 15.0; }
