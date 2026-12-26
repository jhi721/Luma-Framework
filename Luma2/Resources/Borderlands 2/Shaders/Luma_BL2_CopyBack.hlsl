// The upscaler's output into the scene and into the game's copy of it. The pass writes no alpha: the view depth, which the post passes read, stays.
Texture2D<float4> source : register(t0);

void main(float4 pos : SV_Position, out float4 scene : SV_Target0, out float4 scene_copy : SV_Target1)
{
   scene = source.Load(int3(pos.xy, 0));
   scene_copy = scene;
}
