// Run.py's copy has the hash of the game's MotionReplacedVS in its name
float4 main(uint vertex : SV_VertexID) : SV_Position
{
   const float2 corner = float2(vertex == 1 || vertex == 2 || vertex == 4, vertex == 2 || vertex == 4 || vertex == 5);
   return float4(corner * 0.5 - 0.25, 0.25, 1.0);
}
