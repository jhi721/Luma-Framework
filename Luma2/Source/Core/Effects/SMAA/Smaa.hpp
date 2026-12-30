#pragma once
#include <cstdint>

namespace Luma {
namespace Effects {
namespace SMAA {
enum class AreaTexture : uint8_t
{
   Standard,
   // U-shape smoothing off (AreaTex.py patterns 3 and 12 keep their triangle areas).
   // Sharper on text and grills with less blur of fine texture, for slightly softer sub-pixel moire.
   SharpU,
};
enum class EdgeDetection : uint8_t
{
   Color,
   Luma,
};

struct Options
{
   AreaTexture area_texture = AreaTexture::Standard;
   EdgeDetection edge_detection = EdgeDetection::Color;
   // Decode gamma 2.2 before filtering and re-encode afterwards. Leave off for linear or hardware sRGB views.
   bool gamma_encoded = false;
   // Features::depth_predication: the deviation from the local plane that counts as a full edge, as a fraction of view depth
   float predication_tolerance = 0.02f;
};

// Fixed for the process, compiled into Core's shaders
struct Features
{
   // Filmic SMAA's morphological edge suppression in place of the local contrast adaptation. EdgeDetection::Color only.
   bool morphological_edges = false;
   // `predication` already is the edge-ness of the pixel's left and top edges (0.5 = an edge), from "Includes/Effects/DepthEdges.hlsl",
   // rather than a value to compare with the neighbors'
   bool edgeness_predication = false;
   // `predication` is the scene's device depth, and the edge pass takes the edge-ness from it only where the colors differ: cheaper than
   // a pass making it for `edgeness_predication`, which this implies
   bool depth_predication = false;
   bool reversed_depth = false; // Near at 1
   // The shaders of DrawT2x (D3D11 and Vulkan)
   bool t2x = false;
   // Its velocity is in UV space (the delta from the current to the previous position), not in pixels
   bool t2x_uv_velocity = false;
};

// Init only, with Game::Options::smaa
void SetFeatures(const Features& features);
} // namespace SMAA
} // namespace Effects
} // namespace Luma
