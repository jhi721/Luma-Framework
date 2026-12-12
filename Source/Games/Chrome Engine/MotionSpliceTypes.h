#pragma once

// The types of the generated motion splice tables (DeadIsland/ and DyingLight/MotionSpliceTable.h); regenerate instead of editing.

#include <array>
#include <cstdint>

#include "../../Core/includes/dxbc.h"

enum class MotionSpliceFamily : uint8_t
{
   SKINNED_VS,
   MORPH_VS,
   VIEW_MODEL_SKINNED_VS,
   VIEW_MODEL_RIGID_VS,
   RIGID_WORLD_VS,
   CAMERA_MOTION_PS,
};
// The MCP shader tag of each family
constexpr std::array<const char*, 6> MOTION_SPLICE_FAMILY_TAGS = {"skinned_vs", "morph_vs", "viewmodel_vs", "viewmodel_rigid_vs", "rigid_world_vs", "camera_motion_ps"};

// A shader whose motion vectors main.cpp rewrites by splicing a template before its return, with the "DXBC::SpliceBeforeReturn"
// arguments. World skinned and morph VS: output 0 is the motion vector pair; when masked, output read 0 is that pair and 1 is
// SV_Position. View model VS: the outputs are SV_Position, oA, oB and the motion pair, the output reads SV_Position and oB (one
// packs the motion in oB's free lanes instead: outputs SV_Position, oA and oB, output read SV_Position). Rigid world VS: output 0
// and output read 0 are the motion pair. Camera motion PS: output 0 is the added SV_Target6, output read 0 is SV_Target0 (its alpha).
struct MotionSpliceShader
{
   uint32_t hash;
   MotionSpliceFamily family;
   uint8_t template_index;    // MOTION_SPLICE_TEMPLATES
   uint8_t output_count;      // Of "outputs"
   uint8_t output_read_count; // Of "output_reads"
   std::array<DXBC::SpliceRegister, 4> outputs;
   std::array<DXBC::SpliceRegister, 2> output_reads;
   uint8_t added_output_count; // The first outputs, which the stock lacks: added to its signature
   uint8_t morph_count_row;    // The morph loop's cb0 rows (in the template's defines too; the WARP gate fills them); 0 without one
   uint8_t morph_base_row;
   bool masked; // The world skinned or morph VS's hiding mask (the template's "MASKED"): it reads the stock pair and SV_Position
};
