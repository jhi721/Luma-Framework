// The scene of Scene.hlsl and Scene9.hlsl, whose motion is known for every pixel, in linear light up to 12

static const float2 BACKGROUND_VELOCITY = float2(0.0021, 0.0012), BOX_VELOCITY = float2(-0.0026, 0.0009); // Of the image's size, per frame

struct Surface
{
   float3 color;
   float2 velocity;
   float depth; // 1 is near
};

Surface GetSurface(float2 uv, float time, float cut)
{
   Surface surface;
   const float2 box = uv - float2(0.55, 0.4) - BOX_VELOCITY * time;
   if (all(abs(box) < float2(0.12, 0.2)))
   {
      surface.color = frac(box.x * 40.0) < 0.5 ? float3(0.9, 0.2, 0.1) : float3(0.1, 0.3, 0.7);
      surface.velocity = BOX_VELOCITY;
      surface.depth = 0.6;
      return surface;
   }
   const float2 place = (uv - BACKGROUND_VELOCITY * time + cut) * float2(16.0, 9.0);
   const float2 cell = frac(place) - 0.5;
   surface.color = 0.15 + 0.1 * sin(place.x * 2.0) * sin(place.y * 3.0) + float3(0.0, 0.05, 0.1);
   if (frac((floor(place.x * 2.0) + floor(place.y * 2.0)) * 0.5) > 0.25)
      surface.color += 0.3;
   if (frac(place.x * 2.0 + place.y * 0.7) < 0.12)
      surface.color = float3(1.5, 1.2, 0.8);
   if (dot(cell, cell) < 0.03)
      surface.color = float3(12.0, 8.0, 6.0);
   surface.velocity = BACKGROUND_VELOCITY;
   surface.depth = 0.2;
   return surface;
}
