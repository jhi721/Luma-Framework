// Core/Luma_SMAA.hlsl supplies the metrics from the target size and selects the pass inputs.
// The game file sets up SMAA (metrics, preset, predication, "SMAAGather" if needed), then includes this instead of
// "SMAA.hlsl". Define "SMAA_NEIGHBORHOOD_OUTPUT(color, position)" to change the blended color before it's written,
// e.g. to go back to gamma space. With "SMAA_REPROJECTION" (T2x) it runs on the resolve's output instead, and
// "SMAA_VELOCITY_PIXELS_TO_PREVIOUS" 1 takes motion vectors in pixels, from the current to the previous frame,
// "SMAA_VELOCITY_UV_TO_PREVIOUS" 1 the same in UV space.

#ifndef SMAA_CUSTOM_SL
#define SMAA_CUSTOM_SL
#ifdef LUMA_SMAA_TABLE
SamplerState LinearSampler : register(LUMA_LINEAR_CLAMP_SAMPLER_INDEX);
SamplerState PointSampler : register(LUMA_POINT_CLAMP_SAMPLER_INDEX);
#else
SamplerState LinearSampler : register(s0);
SamplerState PointSampler : register(s1);
#endif
#define SMAATexture2D(tex)                            Texture2D tex
#define SMAATexturePass2D(tex)                        tex
#define SMAASampleLevelZero(tex, coord)               tex.SampleLevel(LinearSampler, coord, 0)
#define SMAASampleLevelZeroPoint(tex, coord)          tex.SampleLevel(PointSampler, coord, 0)
#define SMAASampleLevelZeroOffset(tex, coord, offset) tex.SampleLevel(LinearSampler, coord, 0, offset)
// No gradients: none of the inputs has mips, and they are read in branches
#define SMAASample(tex, coord)                        tex.SampleLevel(LinearSampler, coord, 0)
#define SMAASamplePoint(tex, coord)                   tex.SampleLevel(PointSampler, coord, 0)
#define SMAASampleOffset(tex, coord, offset)          tex.SampleLevel(LinearSampler, coord, 0, offset)
#define SMAA_FLATTEN                                  [flatten]
#define SMAA_BRANCH                                   [branch]
#define SMAATexture2DMS2(tex)                         Texture2DMS<float4, 2> tex
#define SMAALoad(tex, pos, sample)                    tex.Load(pos, sample)
#endif

#if SMAA_MORPHOLOGICAL_EDGE_SUPPRESSION
// Filmic SMAA's morphological edge suppression (Jimenez, "Filmic SMAA", SIGGRAPH 2016 Advances, slides 26-31), which SMAA.hlsl's
// color edge detection runs in place of the local contrast adaptation: an edge survives when the strongest line pattern through
// it scores above twice the threshold, and no pattern that bypasses it beats that by the edge's own contrast. A pattern scores
// its edges' contrasts minus those of the edges that would break it; U and L patterns weigh 1 (the talk gives no weights).
float SMAAColorDelta(float3 a, float3 b)
{
   const float3 t = abs(a - b);
   return max(max(t.r, t.g), t.b);
}

// v.y: the edge; v.x and v.z: the edges continuing it before and after. h.xy: the crossing edges at its start, on the outer
// and inner side; h.zw: the same at its end. outer and inner: the parallel edges one pixel out and in.
bool SMAAMorphologicalEdgeSurvives(float3 v, float4 h, float outer, float inner, float threshold)
{
   float through = v.x + v.y + v.z - (h.x + h.y + h.z + h.w); // Line
   through = max(through, h.x + v.y + h.z - (v.x + h.y + v.z + h.w)); // U, outer side
   through = max(through, h.y + v.y + h.w - (v.x + h.x + v.z + h.z)); // U, inner side
   through = max(through, h.x + v.y + h.w - (v.x + h.y + h.z + v.z + inner + outer)); // Z
   through = max(through, h.z + v.y + h.y - (h.x + v.x + v.z + h.w + inner + outer)); // Z
   through = max(through, h.x + v.y + v.z - (v.x + h.y + h.z + h.w + outer)); // L
   through = max(through, h.y + v.y + v.z - (h.x + v.x + h.z + h.w + inner)); // L
   through = max(through, h.z + v.y + v.x - (h.x + h.y + v.z + h.w + outer)); // L
   through = max(through, h.w + v.y + v.x - (h.x + h.y + v.z + h.z + inner)); // L
   float bypass = max(0.0, h.x + h.y - (v.x + v.y)); // Crossing line at the start
   bypass = max(bypass, h.z + h.w - (v.y + v.z)); // Crossing line at the end
   bypass = max(bypass, h.x + v.x - (h.y + v.y)); // L turning off it
   bypass = max(bypass, h.y + v.x - (h.x + v.y));
   bypass = max(bypass, h.z + v.z - (h.w + v.y));
   bypass = max(bypass, h.w + v.z - (h.z + v.y));
   return 2.0 * threshold < through && bypass - through < v.y;
}

// Which of the left (x) and top (y) edges survive, from the colors the color edge detection fetched, its left and top deltas, and
// three more diagonal neighbors. The left edge's outer side is the left pixel, the top edge's the top one.
float2 SMAAMorphologicalEdgeSuppression(float2 texcoord, SMAATexture2D(colorTex), float3 c, float3 left, float3 top, float3 right, float3 bottom,
   float3 left_left, float3 top_top, float2 delta, float2 threshold)
{
   const float3 top_left = SMAASamplePoint(colorTex, texcoord - SMAA_RT_METRICS.xy).rgb;
   const float3 bottom_left = SMAASamplePoint(colorTex, texcoord + SMAA_RT_METRICS.xy * float2(-1.0, 1.0)).rgb;
   const float3 top_right = SMAASamplePoint(colorTex, texcoord + SMAA_RT_METRICS.xy * float2(1.0, -1.0)).rgb;
   const float d_bottom = SMAAColorDelta(c, bottom);
   const float d_right = SMAAColorDelta(c, right);
   // Left edge: along it the edges above and below; crossing it the top and bottom edges of the left pixel (outer) and of this one
   const bool left_survives = SMAAMorphologicalEdgeSurvives(float3(SMAAColorDelta(top, top_left), delta.x, SMAAColorDelta(bottom, bottom_left)),
      float4(SMAAColorDelta(left, top_left), delta.y, SMAAColorDelta(left, bottom_left), d_bottom),
      SMAAColorDelta(left, left_left), d_right, threshold.x);
   // Top edge: the same, transposed
   const bool top_survives = SMAAMorphologicalEdgeSurvives(float3(SMAAColorDelta(left, top_left), delta.y, SMAAColorDelta(right, top_right)),
      float4(SMAAColorDelta(top, top_left), delta.x, SMAAColorDelta(top, top_right), d_right),
      SMAAColorDelta(top, top_top), d_bottom, threshold.y);
   return float2(left_survives, top_survives);
}
#endif

#if SMAA_VELOCITY_PIXELS_TO_PREVIOUS
#define SMAA_DECODE_VELOCITY(sample) (-(sample).rg * SMAA_RT_METRICS.xy)
#elif SMAA_VELOCITY_UV_TO_PREVIOUS
#define SMAA_DECODE_VELOCITY(sample) (-(sample).rg)
#endif

#include "Includes/Effects/SMAA.hlsl"

#ifndef SMAA_NEIGHBORHOOD_OUTPUT
#define SMAA_NEIGHBORHOOD_OUTPUT(color, position)
#endif

#ifdef LUMA_SMAA_TABLE
Texture2D tex0 : register(t112, LUMA_TEXTURE_SPACE);
Texture2D tex1 : register(t113, LUMA_TEXTURE_SPACE);
Texture2D tex2 : register(t114, LUMA_TEXTURE_SPACE);
#else
Texture2D tex0 : register(t0);
Texture2D tex1 : register(t1);
Texture2D tex2 : register(t2);
#endif

#ifdef SMAA_GAMMA
float3 DecodeNeighbor(Texture2D tex, int2 pixel)
{
   const float3 color = tex.Load(int3(clamp(pixel, 0, int2(SMAA_RT_METRICS.zw) - 1), 0)).rgb;
   return SMAA_GAMMA ? sign(color) * pow(abs(color), 2.2) : color;
}

// SMAANeighborhoodBlendingPS for a gamma encoded color, which has to be blended in linear light. That one mixes the pixel with its two
// neighbors on one axis by two bilinear reads. Here the three texels are read and decoded once each, for the same weights. "is_blended" false:
// no edge, the color is as it was in "colorTex", still encoded.
float4 BlendGammaNeighborhood(float2 position, Texture2D colorTex, Texture2D blendTex, out bool is_blended, out float4 blending_offset, out float2 blending_weight)
{
   const int2 pixel = int2(position), last = int2(SMAA_RT_METRICS.zw) - 1;
   float4 a;
   a.x = blendTex.Load(int3(min(pixel.x + 1, last.x), pixel.y, 0)).a; // Right
   a.y = blendTex.Load(int3(pixel.x, min(pixel.y + 1, last.y), 0)).g; // Top
   a.wz = blendTex.Load(int3(pixel, 0)).xz; // Bottom / Left
   float4 color = colorTex.Load(int3(pixel, 0));
   blending_offset = 0.0;
   blending_weight = 0.0;
   is_blended = dot(a, 1.0) >= 1e-5;
   [branch] if (is_blended)
   {
      const bool is_horizontal = max(a.x, a.z) > max(a.y, a.w);
      const float2 amount = is_horizontal ? a.xz : a.yw; // Of the next and the previous neighbor in its own read
      const int2 axis = is_horizontal ? int2(1, 0) : int2(0, 1);
      blending_offset = is_horizontal ? float4(a.x, 0.0, a.z, 0.0) : float4(0.0, a.y, 0.0, a.w);
      blending_weight = amount / (amount.x + amount.y);
      const float2 neighbors = blending_weight * amount;
      color.rgb = SMAA_GAMMA ? sign(color.rgb) * pow(abs(color.rgb), 2.2) : color.rgb;
      color.rgb = color.rgb * (1.0 - neighbors.x - neighbors.y) + DecodeNeighbor(colorTex, pixel + axis) * neighbors.x + DecodeNeighbor(colorTex, pixel - axis) * neighbors.y;
   }
   return color;
}
#endif

void fullscreen_triangle(uint id, out float4 position, out float2 texcoord)
{
#if SMAA_FULLSCREEN_STRIP
   texcoord = float2(id & 1, id >> 1);
#else
   texcoord = float2((id << 1) & 2, id & 2);
#endif
   position = float4(texcoord * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

// SMAAEdgeDetection
// The coordinates come from the position here and in the blend. The weights are faster with interpolated ones.
void smaa_edge_detection_vs(uint id : SV_VertexID, out float4 position : SV_Position)
{
   float2 texcoord;
   fullscreen_triangle(id, position, texcoord);
}

float2 smaa_edge_detection_ps(float4 position : SV_Position) : SV_Target
{
   const float2 texcoord = position.xy * SMAA_RT_METRICS.xy;
   float4 offset[3];
   SMAAEdgeDetectionVS(texcoord, offset);
   // tex0 = colorTexGamma, tex1 = predicationTex
#ifdef SMAA_USE_LUMA
   if (SMAA_USE_LUMA)
      return SMAALumaEdgeDetectionPS(texcoord, offset, tex0, tex1);
#endif
   return SMAAColorEdgeDetectionPS(texcoord, offset, tex0
#if SMAA_PREDICATION
                                   ,
                                   tex1
#endif
   );
}

// SMAABlendingWeightCalculation
void smaa_blending_weight_calculation_vs(uint id : SV_VertexID, out float4 position : SV_Position, out float2 texcoord : TEXCOORD0, out float2 pixcoord : TEXCOORD1, out float4 offset[3] : TEXCOORD2)
{
   fullscreen_triangle(id, position, texcoord);
   SMAABlendingWeightCalculationVS(texcoord, pixcoord, offset);
}

float4 smaa_blending_weight_calculation_ps(float4 position : SV_Position, float2 texcoord : TEXCOORD0, float2 pixcoord : TEXCOORD1, float4 offset[3] : TEXCOORD2) : SV_Target
{
   // tex0 = edgesTex, tex1 = areaTex, tex2 = searchTex
#ifndef SMAA_SUBSAMPLE_INDICES
#define SMAA_SUBSAMPLE_INDICES 0
#endif
   return SMAABlendingWeightCalculationPS(texcoord, pixcoord, offset, tex0, tex1, tex2, SMAA_SUBSAMPLE_INDICES);
}

// SMAANeighborhoodBlending
void smaa_neighborhood_blending_vs(uint id : SV_VertexID, out float4 position : SV_Position)
{
   float2 texcoord;
   fullscreen_triangle(id, position, texcoord);
}

float4 smaa_neighborhood_blending_ps(float4 position : SV_Position) : SV_Target
{
   // tex0 = colorTex, tex1 = blendTex, tex2 = velocityTex
   const float2 texcoord = position.xy * SMAA_RT_METRICS.xy;
#ifdef SMAA_GAMMA
   bool is_blended;
   float4 blending_offset;
   float2 blending_weight;
   float4 color = BlendGammaNeighborhood(position.xy, tex0, tex1, is_blended, blending_offset, blending_weight);
#if SMAA_REPROJECTION
   float2 velocity;
   [branch] if (is_blended)
   {
      const float4 coord = blending_offset * float4(SMAA_RT_METRICS.xy, -SMAA_RT_METRICS.xy) + texcoord.xyxy;
      velocity = blending_weight.x * SMAA_DECODE_VELOCITY(SMAASampleLevelZero(tex2, coord.xy)) + blending_weight.y * SMAA_DECODE_VELOCITY(SMAASampleLevelZero(tex2, coord.zw));
   }
   else
   {
      color.rgb = SMAA_GAMMA ? sign(color.rgb) * pow(abs(color.rgb), 2.2) : color.rgb;
      velocity = SMAA_DECODE_VELOCITY(SMAASampleLevelZero(tex2, texcoord));
   }
   color.a = sqrt(5.0 * length(velocity)); // For the resolve, which wants linear color
#else
   [branch] if (is_blended)
   {
      SMAA_NEIGHBORHOOD_OUTPUT(color, position)
   }
#endif
   return color;
#else
   float4 offset;
   SMAANeighborhoodBlendingVS(texcoord, offset);
#if SMAA_REPROJECTION
   return SMAANeighborhoodBlendingPS(texcoord, offset, tex0, tex1, tex2);
#else
   float4 color = SMAANeighborhoodBlendingPS(texcoord, offset, tex0, tex1);
   SMAA_NEIGHBORHOOD_OUTPUT(color, position)
   return color;
#endif
#endif
}

#if SMAA_REPROJECTION
// SMAAResolve (T2x): this frame's antialiased color blended with the previous frame's, reprojected and weighted by the velocity
// difference in alpha. tex0 = currentColorTex, tex1 = previousColorTex, tex2 = velocityTex. It reads only the position, so any
// fullscreen VS works.
float4 smaa_resolve_ps(float4 position : SV_Position) : SV_Target
{
   float4 color = SMAAResolvePS(position.xy * SMAA_RT_METRICS.xy, tex0, tex1, tex2);
   color.a = 1.0; // It was the velocity's length
   SMAA_NEIGHBORHOOD_OUTPUT(color, position)
   return color;
}
#endif
