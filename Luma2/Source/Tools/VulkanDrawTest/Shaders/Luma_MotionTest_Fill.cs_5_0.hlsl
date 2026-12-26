// What a game's fill does ahead of the blended draws, here with a vector of its own: 3 texels, or 5 where the scene has a depth
Texture2D<float> depth : register(t0);
RWTexture2D<float2> motion_vectors : register(u0);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   if (motion_vectors[id.xy].x == 65504.0)
      motion_vectors[id.xy] = (depth.Load(int3(id.xy, 0)) == 1.0 ? 3.0 : 5.0) / 64.0;
}
