#pragma once

#include "..\..\Core\includes\dxbc.h"

// The game writes motion vectors itself, in the G-buffer pixel shaders, from two clip positions of the vertex shader. Its previous one
// misses the object's motion in many draws: it's the current world position projected by last frame's view projection. The patched vertex
// shaders compute it from last frame's object constants instead. The pixel shaders stay the game's.
namespace MotionVectorPatches
{
   constexpr uint32_t object_slot = 10;          // World matrix (3 rows) or bone palette (3 rows per bone)
   constexpr uint32_t engine_previous_slot = 11; // Read only with "engine_previous_flag": the object's motion, or last frame's palette
   constexpr uint32_t wind_slot = 9;             // Material constants, the wind's ones for hair and grass
   constexpr uint32_t camera_slot = 12;
   constexpr uint32_t camera_view_row = 4;
   constexpr uint32_t camera_view_projection_row = 8;
   constexpr uint32_t camera_previous_row = 24; // Last frame's view projection
   constexpr uint32_t camera_position_row = 30;
   constexpr uint32_t flags_slot = 13;
   constexpr uint32_t engine_previous_flag = 0x10000; // In the first value of "flags_slot"
   constexpr uint32_t grass_instances_slot = 20;      // Grass instances, bent by the wind each frame (CS 0x6698A018)

   // No vertex shader of the game uses these. Luma's settings are in b4.
   constexpr uint32_t previous_object_slot = 3;
   constexpr uint32_t previous_wind_slot = 6;
   constexpr uint32_t previous_grass_instances_slot = 30;

   struct PreviousPositionPatch
   {
      std::vector<uint8_t> code;       // Empty if the shader can't be patched
      uint32_t object_bytes = 0;       // Of "object_slot" read, 0 = none (grass: its instances are in a resource)
      uint32_t wind_bytes = 0;         // Of "wind_slot" read, 0 = the position doesn't depend on it
      bool skinned = false;            // "object_slot" is a palette
      bool engine_previous = false;    // Reads "engine_previous_slot" (with the flag)
      bool previous_instances = false; // Reads last frame's "grass_instances_slot" in "previous_grass_instances_slot"
   };

   // For vertex shaders without a previous clip position
   enum class AddedPreviousPosition : uint8_t
   {
      NONE,               // Refused
      CLIP,               // Two outputs after the others: the current clip position (SV_Position's copy), then the previous one, TEXCOORDs past the highest
      WORLD_IN_TEXCOORD5, // Last frame's world position (w = 1) replaces TEXCOORD5 (fx_effect_diamond: its geometry shader projects it)
   };

   // The output written by the projection with last frame's camera (UINT32_MAX without one); false if it isn't written directly
   inline bool FindPreviousClipOutput(const std::vector<uint32_t>& tokens, const std::vector<DXBC::Instruction>& instructions, size_t first_body, uint32_t* previous_output)
   {
      *previous_output = UINT32_MAX;
      for (size_t i = first_body; i < instructions.size(); i++)
      {
         const DXBC::Instruction& instruction = instructions[i];
         uint32_t output = UINT32_MAX;
         bool projects = false;
         if (instruction.opcode != D3D10_SB_OPCODE_DP4)
            continue;
         DXBC::WalkOperands(tokens, instruction, [&](size_t token_position, size_t index_position)
            {
               const D3D10_SB_OPERAND_TYPE type = DECODE_D3D10_SB_OPERAND_TYPE(tokens[token_position]);
               if (type == D3D10_SB_OPERAND_TYPE_OUTPUT)
               {
                  output = tokens[index_position];
               }
               projects |= type == D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER && tokens[index_position] == camera_slot && tokens[index_position + 1] == camera_previous_row;
               return true; });
         if (!projects)
            continue;
         if (output == UINT32_MAX || (*previous_output != UINT32_MAX && *previous_output != output))
            return false;
         *previous_output = output;
      }
      return true;
   }

   // Runs the shader's body twice. The first run is the game's, but its previous clip position is dropped; the second only keeps that one,
   // and reads last frame's constants in "previous_object_slot" and "previous_wind_slot" (and grass instances in
   // "previous_grass_instances_slot"). The second run also takes the branch without "engine_previous_slot" (last frame's constants already
   // hold the motion). With "added", a shader without a previous clip position gets one: the second run stops at the world position's
   // first use (by the view or the camera position), which last frame's view projection then projects.
   inline PreviousPositionPatch PatchPreviousPosition(const uint8_t* code, size_t size, std::string* error, AddedPreviousPosition added = AddedPreviousPosition::NONE)
   {
      PreviousPositionPatch patch;
      const auto refuse = [&](const char* reason)
      {
         *error = reason;
         return PreviousPositionPatch{};
      };
      std::vector<DXBC::Chunk> chunks;
      if (!DXBC::ReadChunks(code, size, &chunks))
         return refuse("unreadable container");
      DXBC::Chunk* const program = DXBC::FindChunk(&chunks, DXBC::FourCC("SHEX"), DXBC::FourCC("SHDR"));
      std::vector<uint32_t> tokens;
      std::vector<DXBC::Instruction> instructions;
      size_t first_body;
      if (!program || !DXBC::ReadProgram(*program, &tokens, &instructions, &first_body))
         return refuse("unreadable program");

      size_t object_declaration = first_body;
      size_t wind_declaration = first_body;
      size_t instances_declaration = first_body;
      for (size_t i = 0; i < first_body; i++)
      {
         const DXBC::Instruction& instruction = instructions[i];
         if (instruction.opcode == D3D10_SB_OPCODE_DCL_RESOURCE || instruction.opcode == D3D11_SB_OPCODE_DCL_RESOURCE_RAW || instruction.opcode == D3D11_SB_OPCODE_DCL_RESOURCE_STRUCTURED)
         {
            if (tokens[instruction.begin + 2] == previous_grass_instances_slot)
               return refuse("previous slot in use");
            if (tokens[instruction.begin + 2] == grass_instances_slot)
            {
               instances_declaration = i;
            }
            continue;
         }
         if (instruction.opcode != D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER || instruction.length != 4)
            continue;
         switch (tokens[instruction.begin + 2])
         {
         case object_slot:
            object_declaration = i;
            patch.skinned = DECODE_D3D10_SB_CONSTANT_BUFFER_ACCESS_PATTERN(tokens[instruction.begin]) == D3D10_SB_CONSTANT_BUFFER_DYNAMIC_INDEXED;
            break;
         case wind_slot:
            wind_declaration = i;
            break;
         case engine_previous_slot:
            patch.engine_previous = true;
            break;
         case previous_object_slot:
         case previous_wind_slot:
            return refuse("previous slot in use");
         default:
            break;
         }
      }

      uint32_t previous_output;
      if (!FindPreviousClipOutput(tokens, instructions, first_body, &previous_output))
         return refuse("previous clip position isn't written directly");
      if (previous_output == UINT32_MAX && added == AddedPreviousPosition::NONE)
         return refuse("no previous clip position");
      if (previous_output != UINT32_MAX && added != AddedPreviousPosition::NONE)
         return refuse("previous clip position already written");
      if (!DXBC::EndsInOnlyReturn(instructions, first_body))
         return refuse("another return");

      // The trees index last frame's wind in the same buffer themselves ("untracked")
      DXBC::PositionConstantDependencies wind;
      const bool has_wind = wind_declaration != first_body && DXBC::GetPositionConstantDependencies(code, size, wind_slot, &wind) && !wind.untracked && wind.rows.any();
      if (object_declaration == first_body && !has_wind)
         return refuse("no object constants");
      patch.object_bytes = DXBC::ConstantBufferBytes(code, size, object_slot);
      patch.wind_bytes = (has_wind ? DXBC::ConstantBufferBytes(code, size, wind_slot) : 0);
      patch.previous_instances = instances_declaration != first_body;

      // Added: the world position, the temp source of the first read of the view or the camera position, and the first instruction the second
      // run skips (the body's ret without "added")
      size_t world_end = instructions.size() - 1;
      uint32_t world = UINT32_MAX;
      for (size_t i = first_body; added != AddedPreviousPosition::NONE && world == UINT32_MAX && i < world_end; i++)
      {
         const DXBC::Instruction& instruction = instructions[i];
         if (instruction.opcode == D3D10_SB_OPCODE_IF || instruction.opcode == D3D10_SB_OPCODE_LOOP || instruction.opcode == D3D10_SB_OPCODE_SWITCH || instruction.opcode == D3D10_SB_OPCODE_CALL || instruction.opcode == D3D10_SB_OPCODE_CALLC)
            return refuse("world position after flow control");
         bool reads_camera = false;
         uint32_t source = UINT32_MAX;
         size_t operand = 0;
         DXBC::WalkOperands(tokens, instruction, [&](size_t token_position, size_t index_position)
            {
               const uint32_t token = tokens[token_position];
               const D3D10_SB_OPERAND_TYPE type = DECODE_D3D10_SB_OPERAND_TYPE(token);
               if (type == D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER && index_position != DXBC::no_index && tokens[index_position] == camera_slot)
               {
                  const uint32_t row = tokens[index_position + 1];
                  reads_camera |= row == camera_view_row || row == camera_view_projection_row || row == camera_position_row;
               }
               const bool xyz = DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(token) == D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE && !DECODE_IS_D3D10_SB_OPERAND_EXTENDED(token) &&
                                DECODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_SOURCE(token, 0) == 0 && DECODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_SOURCE(token, 1) == 1 &&
                                DECODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_SOURCE(token, 2) == 2;
               if (operand++ != 0 && type == D3D10_SB_OPERAND_TYPE_TEMP && index_position != DXBC::no_index && xyz)
               {
                  source = tokens[index_position];
               }
               return true; });
         if (!reads_camera)
            continue;
         if (source == UINT32_MAX)
            return refuse("world position not in a temp");
         world = source;
         world_end = i;
      }
      if (added != AddedPreviousPosition::NONE && world == UINT32_MAX)
         return refuse("no world position");

      DXBC::Chunk* const output_signature = DXBC::FindChunk(&chunks, DXBC::FourCC("OSGN"));
      std::vector<DXBC::SignatureElement> outputs;
      uint32_t position_output = UINT32_MAX;
      uint32_t texcoord5_output = UINT32_MAX;
      uint32_t added_output = 0; // CLIP: the current one, the previous one after it
      if (added != AddedPreviousPosition::NONE)
      {
         if (!output_signature || !DXBC::ReadSignature(output_signature->data, &outputs))
            return refuse("unreadable signature");
         uint32_t last_texcoord = 0;
         for (const DXBC::SignatureElement& output : outputs)
         {
            position_output = (output.system_value == D3D_NAME_POSITION ? output.reg : position_output);
            texcoord5_output = (output.name == "TEXCOORD" && output.semantic_index == 5 ? output.reg : texcoord5_output);
            last_texcoord = (output.name == "TEXCOORD" ? (std::max)(last_texcoord, output.semantic_index) : last_texcoord);
            added_output = (std::max)(added_output, output.reg + 1);
         }
         if (added == AddedPreviousPosition::CLIP && position_output == UINT32_MAX)
            return refuse("no SV_Position");
         if (added == AddedPreviousPosition::WORLD_IN_TEXCOORD5 && texcoord5_output == UINT32_MAX)
            return refuse("no TEXCOORD5");
         if (added == AddedPreviousPosition::CLIP)
         {
            for (uint32_t i = 0; i < 2; i++)
            {
               outputs.push_back({.name = "TEXCOORD", .semantic_index = last_texcoord + 1 + i, .system_value = 0, .component_type = D3D_REGISTER_COMPONENT_FLOAT32, .reg = added_output + i, .mask = 0xF, .rw_mask = 0});
            }
         }
      }

      const size_t last_output = DXBC::FindLastDeclaration(instructions, first_body, {D3D10_SB_OPCODE_DCL_OUTPUT, D3D10_SB_OPCODE_DCL_OUTPUT_SGV, D3D10_SB_OPCODE_DCL_OUTPUT_SIV});
      uint32_t unused_output;
      std::vector<uint32_t> patched = DXBC::CopyDeclarations(tokens, instructions, first_body, (added == AddedPreviousPosition::NONE ? 1 : 3), &unused_output, [&](size_t i)
         {
            std::vector<uint32_t> declaration;
            const bool wind_copy = has_wind && i == wind_declaration;
            if (i == object_declaration || wind_copy || i == instances_declaration)
            {
               declaration.assign(tokens.begin() + instructions[i].begin, tokens.begin() + instructions[i].begin + instructions[i].length);
               declaration[2] = (wind_copy ? previous_wind_slot : (i == object_declaration ? previous_object_slot : previous_grass_instances_slot));
            }
            if (i == last_output && added == AddedPreviousPosition::CLIP)
            {
               for (uint32_t reg : {added_output, added_output + 1})
               {
                  declaration.insert(declaration.end(), {DXBC::Opcode(D3D10_SB_OPCODE_DCL_OUTPUT, 3), DXBC::Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL), reg});
               }
            }
            return declaration; });
      const uint32_t position_copy = unused_output + 1;
      const uint32_t world_copy = unused_output + 2;
      constexpr uint32_t all = DXBC::Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 1, 2, 3);

      // The first run's output the second one replaces (CLIP: SV_Position, kept in a temp for its copy)
      const uint32_t replaced_output = (added == AddedPreviousPosition::CLIP ? position_output : (added == AddedPreviousPosition::WORLD_IN_TEXCOORD5 ? texcoord5_output : previous_output));
      const uint32_t replaced_temp = (added == AddedPreviousPosition::CLIP ? position_copy : unused_output);
      if (!DXBC::CopyBodyWithOutputsInTemps(tokens, instructions, first_body, [&](uint32_t reg)
             { return (reg == replaced_output ? replaced_temp : UINT32_MAX); }, &patched))
         return refuse("unreadable operands");
      if (added == AddedPreviousPosition::CLIP)
      {
         for (uint32_t reg : {position_output, added_output})
         {
            patched.insert(patched.end(), {DXBC::Opcode(D3D10_SB_OPCODE_MOV, 5), DXBC::Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL), reg, all, position_copy});
         }
      }

      for (size_t i = first_body; i < instructions.size(); i++)
      {
         bool reads_flags = false;
         DXBC::WalkOperands(tokens, instructions[i], [&](size_t token_position, size_t index_position)
            {
               const D3D10_SB_OPERAND_TYPE type = DECODE_D3D10_SB_OPERAND_TYPE(tokens[token_position]);
               if (type == D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER)
               {
                  uint32_t& slot = tokens[index_position];
                  reads_flags |= slot == flags_slot;
                  if (slot == object_slot)
                  {
                     slot = previous_object_slot;
                  }
                  else if (slot == wind_slot && has_wind)
                  {
                     slot = previous_wind_slot;
                  }
               }
               else if (type == D3D10_SB_OPERAND_TYPE_RESOURCE && tokens[index_position] == grass_instances_slot)
               {
                  tokens[index_position] = previous_grass_instances_slot;
               }
               return true; });
         if (!reads_flags || instructions[i].opcode != D3D10_SB_OPCODE_AND)
            continue;
         // The flag's mask, an immediate of the "and", becomes 0 ("WalkOperands" doesn't visit immediates)
         for (size_t token = instructions[i].begin + 1; token < instructions[i].begin + instructions[i].length; token++)
         {
            if (tokens[token] == engine_previous_flag)
            {
               tokens[token] = 0;
            }
         }
      }
      // "CopyBodyWithOutputsInTemps" copies all but the last instruction
      const std::vector<DXBC::Instruction> second_run(instructions.begin(), instructions.begin() + world_end + 1);
      if (!DXBC::CopyBodyWithOutputsInTemps(tokens, second_run, first_body, [&](uint32_t reg)
             { return (reg != previous_output ? unused_output : UINT32_MAX); }, &patched))
         return refuse("unreadable operands");
      if (added != AddedPreviousPosition::NONE)
      {
         constexpr uint32_t one = ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_1_COMPONENT) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_IMMEDIATE32);
         patched.insert(patched.end(), {DXBC::Opcode(D3D10_SB_OPCODE_MOV, 5), DXBC::Destination(D3D10_SB_OPERAND_TYPE_TEMP, D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL & ~D3D10_SB_OPERAND_4_COMPONENT_MASK_W), world_copy, DXBC::Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 1, 2, 0), world,
                                          DXBC::Opcode(D3D10_SB_OPCODE_MOV, 5), DXBC::Destination(D3D10_SB_OPERAND_TYPE_TEMP, D3D10_SB_OPERAND_4_COMPONENT_MASK_W), world_copy, one, std::bit_cast<uint32_t>(1.f)});
      }
      if (added == AddedPreviousPosition::CLIP)
      {
         constexpr uint32_t row = (DXBC::Source(D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER, 0, 1, 2, 3) & ~D3D10_SB_OPERAND_INDEX_DIMENSION_MASK) | ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(D3D10_SB_OPERAND_INDEX_2D);
         for (uint32_t component = 0; component < 4; component++)
         {
            patched.insert(patched.end(), {DXBC::Opcode(D3D10_SB_OPCODE_DP4, 8), DXBC::Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, D3D10_SB_OPERAND_4_COMPONENT_MASK_X << component), added_output + 1, row, camera_slot, camera_previous_row + component, all, world_copy});
         }
      }
      else if (added == AddedPreviousPosition::WORLD_IN_TEXCOORD5)
      {
         patched.insert(patched.end(), {DXBC::Opcode(D3D10_SB_OPCODE_MOV, 5), DXBC::Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL), texcoord5_output, all, world_copy});
      }
      patched.insert(patched.end(), tokens.begin() + instructions.back().begin, tokens.end());

      if (added == AddedPreviousPosition::CLIP)
      {
         output_signature->data = DXBC::WriteSignature(outputs);
      }
      DXBC::WriteProgram(&patched, program);
      patch.code = DXBC::WriteChunks(chunks);
      return patch;
   }

   // The geometry shaders write their previous clip position (TEXCOORD5) from the same inputs as the current one (TEXCOORD4): fur strands
   // (0x084E049E) interpolate SV_Position into both, diamonds (0xB20A0427) project TEXCOORD2 (the world position) with the current view
   // projection. The patched shader computes every temp a second time, in added temps, from input TEXCOORD5 instead of "source" (the fur
   // vertex shaders' previous clip position, the diamond's last frame's world position from "PatchPreviousPosition") and with last frame's
   // view projection, and writes TEXCOORD5 from these. Other outputs are untouched.
   inline std::vector<uint8_t> PatchGeometryPreviousPosition(const uint8_t* code, size_t size, std::string_view source_semantic, uint32_t source_index, std::string* error)
   {
      const auto refuse = [&](const char* reason)
      {
         *error = reason;
         return std::vector<uint8_t>();
      };
      std::vector<DXBC::Chunk> chunks;
      if (!DXBC::ReadChunks(code, size, &chunks))
         return refuse("unreadable container");
      DXBC::Chunk* const program = DXBC::FindChunk(&chunks, DXBC::FourCC("SHEX"), DXBC::FourCC("SHDR"));
      DXBC::Chunk* const input_signature = DXBC::FindChunk(&chunks, DXBC::FourCC("ISGN"));
      // SM5 geometry shaders have a stream index before each output element (28 bytes)
      const DXBC::Chunk* const output_signature = DXBC::FindChunk(&chunks, DXBC::FourCC("OSG5"));
      std::vector<uint32_t> tokens;
      std::vector<DXBC::Instruction> instructions;
      size_t first_body;
      std::vector<DXBC::SignatureElement> inputs;
      if (!program || !input_signature || !output_signature || output_signature->data.size() < 8 || !DXBC::ReadProgram(*program, &tokens, &instructions, &first_body) ||
          !DXBC::ReadSignature(input_signature->data, &inputs))
         return refuse("unreadable shader");
      if (DECODE_D3D10_SB_TOKENIZED_PROGRAM_TYPE(tokens[0]) != D3D10_SB_GEOMETRY_SHADER)
         return refuse("not a geometry shader");
      const auto input = std::ranges::find_if(inputs, [&](const DXBC::SignatureElement& element)
         { return element.name == source_semantic && element.semantic_index == source_index; });
      const auto previous_input = std::ranges::find_if(inputs, [&](const DXBC::SignatureElement& element)
         { return element.name == "TEXCOORD" && element.semantic_index == 5; });
      uint32_t previous_output = UINT32_MAX;
      const std::vector<uint8_t>& outputs = output_signature->data;
      for (size_t element = 8; element + 28 <= outputs.size(); element += 28)
      {
         uint32_t values[7]; // Stream, name offset, semantic index, system value, component type, register, masks
         std::memcpy(values, outputs.data() + element, sizeof(values));
         if (values[0] != 0 || values[2] != 5 || values[1] >= outputs.size())
            continue;
         const char* const name = reinterpret_cast<const char*>(outputs.data() + values[1]);
         if (std::string_view(name, strnlen(name, outputs.size() - values[1])) == "TEXCOORD")
         {
            previous_output = values[5];
         }
      }
      if (input == inputs.end() || previous_input == inputs.end() || previous_output == UINT32_MAX)
         return refuse("no source or TEXCOORD5");
      const uint32_t source = input->reg;
      const uint32_t previous = previous_input->reg;

      uint32_t temps = 0;
      bool previous_declared = false;
      for (size_t i = 0; i < first_body; i++)
      {
         const DXBC::Instruction& instruction = instructions[i];
         if (instruction.opcode == D3D10_SB_OPCODE_DCL_INDEXABLE_TEMP)
            return refuse("indexable temps");
         if (instruction.opcode == D3D10_SB_OPCODE_DCL_TEMPS)
         {
            temps = tokens[instruction.begin + 1];
         }
         // "dcl_input v[vertices][reg]"
         previous_declared |= instruction.opcode == D3D10_SB_OPCODE_DCL_INPUT && instruction.length == 4 && tokens[instruction.begin + 3] == previous;
      }
      if (!previous_declared)
         return refuse("TEXCOORD5 input not declared");

      uint32_t shadow;
      std::vector<uint32_t> patched = DXBC::CopyDeclarations(tokens, instructions, first_body, temps, &shadow, [](size_t)
         { return std::vector<uint32_t>(); });
      for (size_t i = first_body; i < instructions.size(); i++)
      {
         const DXBC::Instruction& instruction = instructions[i];
         D3D10_SB_OPERAND_TYPE destination = D3D10_SB_OPERAND_TYPE_NULL;
         uint32_t destination_reg = UINT32_MAX;
         bool first = true;
         if (!DXBC::WalkOperands(tokens, instruction, [&](size_t token_position, size_t index_position)
                {
                   if (first)
                   {
                      destination = DECODE_D3D10_SB_OPERAND_TYPE(tokens[token_position]);
                      destination_reg = (index_position != DXBC::no_index ? tokens[index_position] : UINT32_MAX);
                      first = false;
                   }
                   return true; }))
            return refuse("unreadable operands");
         // Flow control reading a temp keeps the game's
         const bool flow_control = instruction.opcode == D3D10_SB_OPCODE_IF || instruction.opcode == D3D10_SB_OPCODE_BREAKC || instruction.opcode == D3D10_SB_OPCODE_CONTINUEC ||
                                   instruction.opcode == D3D10_SB_OPCODE_RETC || instruction.opcode == D3D10_SB_OPCODE_SWITCH || instruction.opcode == D3D10_SB_OPCODE_CALLC ||
                                   instruction.opcode == D3D10_SB_OPCODE_DISCARD;
         const bool writes_temp = destination == D3D10_SB_OPERAND_TYPE_TEMP && !flow_control;
         const bool writes_previous = destination == D3D10_SB_OPERAND_TYPE_OUTPUT && destination_reg == previous_output;
         if (!writes_previous)
         {
            patched.insert(patched.end(), tokens.begin() + instruction.begin, tokens.begin() + instruction.begin + instruction.length);
         }
         if (!writes_temp && !writes_previous)
            continue;
         const size_t offset = patched.size();
         patched.insert(patched.end(), tokens.begin() + instruction.begin, tokens.begin() + instruction.begin + instruction.length);
         bool supported = true;
         DXBC::WalkOperands(tokens, instruction, [&](size_t token_position, size_t index_position)
            {
               const uint32_t token = tokens[token_position];
               const D3D10_SB_OPERAND_TYPE type = DECODE_D3D10_SB_OPERAND_TYPE(token);
               if (index_position == DXBC::no_index)
               {
                  supported &= type != D3D10_SB_OPERAND_TYPE_TEMP && type != D3D10_SB_OPERAND_TYPE_INPUT;
                  return true;
               }
               uint32_t* const index = &patched[offset + index_position - instruction.begin];
               switch (type)
               {
               case D3D10_SB_OPERAND_TYPE_TEMP:
                  *index += shadow;
                  break;
               case D3D10_SB_OPERAND_TYPE_INPUT:
                  // v[vertex][reg]
                  supported &= DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(token) == D3D10_SB_OPERAND_INDEX_2D && DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(1, token) == D3D10_SB_OPERAND_INDEX_IMMEDIATE32;
                  if (supported && index[1] == source)
                  {
                     index[1] = previous;
                  }
                  break;
               case D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER:
                  if (index[0] == camera_slot && index[1] >= camera_view_projection_row && index[1] < camera_view_projection_row + 4)
                  {
                     index[1] += camera_previous_row - camera_view_projection_row;
                  }
                  break;
               default:
                  break;
               }
               return true; });
         if (!supported)
            return refuse("indexed temp or input");
      }

      DXBC::WriteProgram(&patched, program);
      return DXBC::WriteChunks(chunks);
   }

   // The G-buffer pixel shaders write SV_Target0-4; 5 is free
   constexpr uint32_t float_motion_vector_target = 5;
   // Both channels where the motion is unknown: R16G16_FLOAT's max (the decode's "MOTION_VECTOR_MARKER")
   constexpr float float_motion_vector_not_written = 65504.f;

   // Operand tokens: a 4 component immediate, and the extended token that negates a source
   constexpr uint32_t immediate = ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_IMMEDIATE32);
   constexpr uint32_t negate = ENCODE_D3D10_SB_EXTENDED_OPERAND_TYPE(D3D10_SB_EXTENDED_OPERAND_MODIFIER) | ENCODE_D3D10_SB_EXTENDED_OPERAND_MODIFIER(D3D10_SB_OPERAND_MODIFIER_NEG);

   // Adds an output copied from "target" (SV_Target), kept sorted by register as fxc does
   inline void InsertTargetOutput(std::vector<DXBC::SignatureElement>* outputs, const DXBC::SignatureElement& target, uint32_t reg, uint8_t mask, uint8_t rw_mask)
   {
      DXBC::SignatureElement added = target;
      added.semantic_index = reg;
      added.reg = reg;
      added.mask = mask;
      added.rw_mask = rw_mask;
      outputs->insert(std::ranges::find_if(*outputs, [&](const DXBC::SignatureElement& output)
                         { return output.reg > reg; }),
         added);
   }

   // Appends "target".xy = (previous.xy / previous.w - current.xy / current.w) * (0.5, -0.5), the game's motion vector (previous UV - current UV)
   // from two clip position inputs, "not_written" in both channels where it isn't finite (a w of 0 gives an infinite or NaN quotient). Uses
   // temps "motion" and "motion" + 1, and leaves "motion" + 1 .x all ones where it isn't finite, else 0.
   inline void AppendMotionVector(std::vector<uint32_t>* patched, uint32_t previous, uint32_t current, uint32_t motion, uint32_t target, float not_written_value)
   {
      const uint32_t other = motion + 1;
      constexpr uint32_t temp_xy = DXBC::Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 1, 0, 0);
      constexpr uint32_t input_xy = DXBC::Source(D3D10_SB_OPERAND_TYPE_INPUT, 0, 1, 0, 0);
      constexpr uint32_t input_w = DXBC::Source(D3D10_SB_OPERAND_TYPE_INPUT, 3, 3, 3, 3);
      constexpr uint32_t temp_xy_destination = DXBC::Destination(D3D10_SB_OPERAND_TYPE_TEMP, DXBC::mask_xy);
      constexpr uint32_t exponent = 0x7F800000;
      const uint32_t not_written = std::bit_cast<uint32_t>(not_written_value);
      const auto append = [&](std::initializer_list<uint32_t> instruction)
      { patched->insert(patched->end(), instruction); };
      append({DXBC::Opcode(D3D10_SB_OPCODE_DIV, 7), temp_xy_destination, motion, input_xy, previous, input_w, previous});
      append({DXBC::Opcode(D3D10_SB_OPCODE_DIV, 7), temp_xy_destination, other, input_xy, current, input_w, current});
      append({DXBC::Opcode(D3D10_SB_OPCODE_ADD, 8), temp_xy_destination, motion, temp_xy, motion, temp_xy | ENCODE_D3D10_SB_OPERAND_EXTENDED(1), negate, other});
      append({DXBC::Opcode(D3D10_SB_OPCODE_MUL, 10), temp_xy_destination, motion, temp_xy, motion, immediate, std::bit_cast<uint32_t>(0.5f), std::bit_cast<uint32_t>(-0.5f), 0, 0});
      append({DXBC::Opcode(D3D10_SB_OPCODE_AND, 10), temp_xy_destination, other, temp_xy, motion, immediate, exponent, exponent, 0, 0});
      append({DXBC::Opcode(D3D10_SB_OPCODE_IEQ, 10), temp_xy_destination, other, temp_xy, other, immediate, exponent, exponent, 0, 0});
      append({DXBC::Opcode(D3D10_SB_OPCODE_OR, 7), DXBC::Destination(D3D10_SB_OPERAND_TYPE_TEMP, D3D10_SB_OPERAND_4_COMPONENT_MASK_X), other, DXBC::Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 0, 0, 0), other, DXBC::Source(D3D10_SB_OPERAND_TYPE_TEMP, 1, 1, 1, 1), other});
      append({DXBC::Opcode(D3D10_SB_OPCODE_MOVC, 12), DXBC::Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, DXBC::mask_xy), target, DXBC::Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 0, 0, 0), other, immediate, not_written, not_written, 0, 0, temp_xy, motion});
   }

   // The G-buffer pixel shaders compute the motion vector in float, (previous.xy / previous.w - current.xy / current.w) * (0.5, -0.5)
   // (previous UV - current UV, from the two clip positions of the vertex shader), then pack it to 9 bits per axis in SV_Target4
   // (g_buffer4's R11G11B10 bits). The patched shader recomputes it the same way before its ret, in its own temps, and also writes it
   // unpacked to an added "float_motion_vector_target" (float2), "float_motion_vector_not_written" where it isn't finite (a w of 0
   // gives an infinite or NaN quotient). The game's outputs are untouched. Empty, with the reason, for shaders without that
   // computation followed by the packing (found by its instructions, not by hash).
   inline std::vector<uint8_t> PatchFloatMotionVectors(const uint8_t* code, size_t size, std::string* error)
   {
      const auto refuse = [&](const char* reason)
      {
         *error = reason;
         return std::vector<uint8_t>();
      };
      std::vector<DXBC::Chunk> chunks;
      if (!DXBC::ReadChunks(code, size, &chunks))
         return refuse("unreadable container");
      DXBC::Chunk* const program = DXBC::FindChunk(&chunks, DXBC::FourCC("SHEX"), DXBC::FourCC("SHDR"));
      DXBC::Chunk* const output_signature = DXBC::FindChunk(&chunks, DXBC::FourCC("OSGN"));
      std::vector<uint32_t> tokens;
      std::vector<DXBC::Instruction> instructions;
      size_t first_body;
      std::vector<DXBC::SignatureElement> outputs;
      if (!program || !output_signature || !DXBC::ReadProgram(*program, &tokens, &instructions, &first_body) || !DXBC::ReadSignature(output_signature->data, &outputs))
         return refuse("unreadable shader");
      if (DECODE_D3D10_SB_TOKENIZED_PROGRAM_TYPE(tokens[0]) != D3D10_SB_PIXEL_SHADER)
         return refuse("not a pixel shader");
      if (!DXBC::EndsInOnlyReturn(instructions, first_body))
         return refuse("another return");
      if (std::ranges::any_of(outputs, [](const DXBC::SignatureElement& output)
             { return output.reg == float_motion_vector_target; }))
         return refuse("target already written");
      const auto target = std::ranges::find(outputs, std::string("SV_Target"), &DXBC::SignatureElement::name);
      if (target == outputs.end())
         return refuse("no target");

      // The game's instructions, fxc's encoding: "div rP.xyz, vP.xywx, vP.wwww", the same for the current position (rC, vC),
      // "add rM.xyz, rP.xyzx, -rC.xyzx", "mul rM.xyz, rM.xyzx, l(0.5, -0.5, 0.5, 0)"
      constexpr uint32_t mask_xyz = DXBC::mask_xy | D3D10_SB_OPERAND_4_COMPONENT_MASK_Z;
      constexpr uint32_t temp_xyzx = DXBC::Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 1, 2, 0);
      const auto matches = [&](const DXBC::Instruction& instruction, std::initializer_list<uint32_t> expected, std::initializer_list<size_t> free_positions)
      {
         if (instruction.length != expected.size())
            return false;
         for (size_t i = 0; i < expected.size(); i++)
         {
            if (std::ranges::find(free_positions, i) == free_positions.end() && tokens[instruction.begin + i] != expected.begin()[i])
               return false;
         }
         return true;
      };
      const auto divided_input = [&](const DXBC::Instruction& instruction, uint32_t temp)
      {
         const bool divides = matches(instruction, {DXBC::Opcode(D3D10_SB_OPCODE_DIV, 7), DXBC::Destination(D3D10_SB_OPERAND_TYPE_TEMP, mask_xyz), temp, DXBC::Source(D3D10_SB_OPERAND_TYPE_INPUT, 0, 1, 3, 0), 0, DXBC::Source(D3D10_SB_OPERAND_TYPE_INPUT, 3, 3, 3, 3), 0}, {4, 6});
         const uint32_t input = tokens[instruction.begin + 4];
         return (divides && input == tokens[instruction.begin + 6] ? input : UINT32_MAX);
      };
      uint32_t previous = UINT32_MAX;
      uint32_t current = UINT32_MAX;
      size_t packing_search_begin = 0;
      for (size_t i = first_body + 2; i + 1 < instructions.size(); i++)
      {
         const DXBC::Instruction& subtraction = instructions[i];
         if (!matches(subtraction, {DXBC::Opcode(D3D10_SB_OPCODE_ADD, 8), DXBC::Destination(D3D10_SB_OPERAND_TYPE_TEMP, mask_xyz), 0, temp_xyzx, 0, temp_xyzx | ENCODE_D3D10_SB_OPERAND_EXTENDED(1), negate, 0}, {2, 4, 7}))
            continue;
         const uint32_t motion = tokens[subtraction.begin + 2];
         if (!matches(instructions[i + 1], {DXBC::Opcode(D3D10_SB_OPCODE_MUL, 10), DXBC::Destination(D3D10_SB_OPERAND_TYPE_TEMP, mask_xyz), motion, temp_xyzx, motion, immediate, std::bit_cast<uint32_t>(0.5f), std::bit_cast<uint32_t>(-0.5f), std::bit_cast<uint32_t>(0.5f), 0}, {}))
            continue;
         // The two divisions just before it, in either order
         const uint32_t previous_temp = tokens[subtraction.begin + 4];
         const uint32_t current_temp = tokens[subtraction.begin + 7];
         const bool previous_first = divided_input(instructions[i - 2], previous_temp) != UINT32_MAX;
         const uint32_t found_previous = divided_input(instructions[previous_first ? i - 2 : i - 1], previous_temp);
         const uint32_t found_current = divided_input(instructions[previous_first ? i - 1 : i - 2], current_temp);
         if (found_previous == UINT32_MAX || found_current == UINT32_MAX || found_previous == found_current || previous_temp == current_temp)
            continue;
         if (previous != UINT32_MAX)
            return refuse("several motion vectors");
         previous = found_previous;
         current = found_current;
         packing_search_begin = instructions[i + 1].begin + instructions[i + 1].length;
      }
      if (previous == UINT32_MAX)
         return refuse("no motion vector computation");
      // Its x scale in the packing ("mul r.zw, r.zzzw, l(0, 0, 12288, 7168)")
      if (std::find(tokens.begin() + packing_search_begin, tokens.end(), std::bit_cast<uint32_t>(12288.f)) == tokens.end())
         return refuse("motion vector isn't packed");

      const size_t last_target = DXBC::FindLastTargetDeclaration(tokens, instructions, first_body);
      uint32_t motion = 0;
      std::vector<uint32_t> patched = DXBC::CopyDeclarations(tokens, instructions, first_body, 2, &motion, [&](size_t i)
         {
            if (i != last_target)
               return std::vector<uint32_t>();
            return std::vector<uint32_t>{DXBC::Opcode(D3D10_SB_OPCODE_DCL_OUTPUT, 3), DXBC::Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, DXBC::mask_xy), float_motion_vector_target}; });
      if (!DXBC::CopyBodyWithOutputsInTemps(tokens, instructions, first_body, [](uint32_t)
             { return UINT32_MAX; }, &patched))
         return refuse("unreadable operands");
      // The game's z lane (w / w - w / w) is 0 when the result is finite, so it's left out
      AppendMotionVector(&patched, previous, current, motion, float_motion_vector_target, float_motion_vector_not_written);
      patched.insert(patched.end(), tokens.begin() + instructions.back().begin, tokens.end());

      constexpr uint8_t written_mask = DXBC::mask_xy >> D3D10_SB_OPERAND_4_COMPONENT_MASK_SHIFT;
      // rw_mask: the never written components, as fxc sets them
      InsertTargetOutput(&outputs, *target, float_motion_vector_target, written_mask, uint8_t(0xF & ~written_mask));
      output_signature->data = DXBC::WriteSignature(outputs);
      DXBC::WriteProgram(&patched, program);
      return DXBC::WriteChunks(chunks);
   }

   // Blended and unlit draws have no motion vector target: a sixth one is added
   constexpr uint32_t blended_motion_vector_target = 6;
   // The blended draws still without motion vectors (particles, glows) write FSR's, Luma TAA's and XeSS's masks here (Core's
   // "PatchPixelShaderReactive", R8G8 max blended: x reactivity, y transparency & composition)
   constexpr uint32_t reactive_target = 7;

   // Pixel shaders without motion vectors (glass, wires, sky billboards, unlit, eyes, sea) write an added "blended_motion_vector_target"
   // (float4): (motion, 0, alpha), the motion as "PatchFloatMotionVectors" computes it, from the clip positions "vertex_shader" outputs (the
   // previous one, projected with last frame's view projection, and the current one, the TEXCOORD before it). They're added to the inputs if
   // the pixel shader doesn't have them, in the vertex shader's registers. Without a vertex shader, or where the motion isn't finite:
   // (0, 0, 1, alpha), z requests the camera's motion at the pixel's depth. Alpha is SV_Target0's (1 if it isn't written), so slot 6's blend
   // weighs the draw like the scene's: its w ends up as the opaque motion's remaining weight (see "OnCreateBlendState"). SV_Target0 goes
   // through a temp, its value is untouched. Empty, with the reason, if it can't be patched.
   inline std::vector<uint8_t> PatchBlendedMotionVectors(const uint8_t* code, size_t size, const uint8_t* vertex_shader, size_t vertex_shader_size, std::string* error)
   {
      const auto refuse = [&](const char* reason)
      {
         *error = reason;
         return std::vector<uint8_t>();
      };
      std::vector<DXBC::Chunk> chunks;
      if (!DXBC::ReadChunks(code, size, &chunks))
         return refuse("unreadable container");
      DXBC::Chunk* const program = DXBC::FindChunk(&chunks, DXBC::FourCC("SHEX"), DXBC::FourCC("SHDR"));
      DXBC::Chunk* const input_signature = DXBC::FindChunk(&chunks, DXBC::FourCC("ISGN"));
      DXBC::Chunk* const output_signature = DXBC::FindChunk(&chunks, DXBC::FourCC("OSGN"));
      std::vector<uint32_t> tokens;
      std::vector<DXBC::Instruction> instructions;
      size_t first_body;
      std::vector<DXBC::SignatureElement> inputs, outputs;
      if (!program || !input_signature || !output_signature || !DXBC::ReadProgram(*program, &tokens, &instructions, &first_body) || !DXBC::ReadSignature(input_signature->data, &inputs) ||
          !DXBC::ReadSignature(output_signature->data, &outputs))
         return refuse("unreadable shader");
      if (DECODE_D3D10_SB_TOKENIZED_PROGRAM_TYPE(tokens[0]) != D3D10_SB_PIXEL_SHADER)
         return refuse("not a pixel shader");
      if (!DXBC::EndsInOnlyReturn(instructions, first_body))
         return refuse("another return");
      if (std::ranges::any_of(outputs, [](const DXBC::SignatureElement& output)
             { return output.reg == blended_motion_vector_target; }))
         return refuse("target already written");
      const auto target = std::ranges::find(outputs, std::string("SV_Target"), &DXBC::SignatureElement::name);
      if (target == outputs.end())
         return refuse("no target");

      // The clip position inputs (previous, current), and the registers without a declaration
      uint32_t positions[2] = {UINT32_MAX, UINT32_MAX};
      std::vector<uint32_t> undeclared;
      if (vertex_shader)
      {
         std::vector<DXBC::Chunk> vertex_chunks;
         std::vector<uint32_t> vertex_tokens;
         std::vector<DXBC::Instruction> vertex_instructions;
         size_t vertex_first_body;
         std::vector<DXBC::SignatureElement> vertex_outputs;
         uint32_t previous_output = UINT32_MAX;
         if (!DXBC::ReadChunks(vertex_shader, vertex_shader_size, &vertex_chunks))
            return refuse("unreadable vertex shader");
         const DXBC::Chunk* const vertex_program = DXBC::FindChunk(&vertex_chunks, DXBC::FourCC("SHEX"), DXBC::FourCC("SHDR"));
         const DXBC::Chunk* const vertex_output_signature = DXBC::FindChunk(&vertex_chunks, DXBC::FourCC("OSGN"));
         if (!vertex_program || !vertex_output_signature || !DXBC::ReadProgram(*vertex_program, &vertex_tokens, &vertex_instructions, &vertex_first_body) ||
             !DXBC::ReadSignature(vertex_output_signature->data, &vertex_outputs) || !FindPreviousClipOutput(vertex_tokens, vertex_instructions, vertex_first_body, &previous_output))
            return refuse("unreadable vertex shader");
         const auto previous = std::ranges::find_if(vertex_outputs, [&](const DXBC::SignatureElement& output)
            { return output.reg == previous_output && output.name == "TEXCOORD"; });
         if (previous == vertex_outputs.end())
            return refuse("no previous clip position in the vertex shader");
         const auto current = std::ranges::find_if(vertex_outputs, [&](const DXBC::SignatureElement& output)
            { return output.name == "TEXCOORD" && output.semantic_index + 1 == previous->semantic_index; });
         constexpr uint8_t xyw = 0xB;
         if (current == vertex_outputs.end() || (previous->mask & xyw) != xyw || (current->mask & xyw) != xyw)
            return refuse("no current clip position in the vertex shader");

         for (const DXBC::SignatureElement& position : {*previous, *current})
         {
            const auto input = std::ranges::find_if(inputs, [&](const DXBC::SignatureElement& input)
               { return input.name == position.name && input.semantic_index == position.semantic_index; });
            if (input != inputs.end() && input->reg != position.reg)
               return refuse("clip position input in another register");
            if (input != inputs.end())
            {
               input->rw_mask |= xyw;
            }
            else
            {
               if (std::ranges::any_of(inputs, [&](const DXBC::SignatureElement& input)
                      { return input.reg == position.reg; }))
                  return refuse("clip position register in use");
               DXBC::SignatureElement added = position;
               added.rw_mask = xyw;
               inputs.insert(std::ranges::find_if(inputs, [&](const DXBC::SignatureElement& input)
                                { return input.reg > position.reg; }),
                  added);
            }
            // A declaration of the register gets x, y and w, else one is added
            const auto declaration = std::find_if(instructions.begin(), instructions.begin() + first_body, [&](const DXBC::Instruction& instruction)
               { return instruction.opcode == D3D10_SB_OPCODE_DCL_INPUT_PS && tokens[instruction.begin + 2] == position.reg; });
            if (declaration != instructions.begin() + first_body)
            {
               tokens[declaration->begin + 1] |= DXBC::mask_xyw;
            }
            else
            {
               undeclared.push_back(position.reg);
            }
         }
         positions[0] = previous->reg;
         positions[1] = current->reg;
      }

      // Added input declarations keep them sorted by register, as fxc does: each goes after the last one with a lower register, or before
      // the first one
      std::ranges::sort(undeclared);
      std::vector<size_t> undeclared_after(undeclared.size(), first_body);
      for (size_t i = 0; i < first_body; i++)
      {
         const D3D10_SB_OPCODE_TYPE opcode = instructions[i].opcode;
         if (opcode != D3D10_SB_OPCODE_DCL_INPUT_PS && opcode != D3D10_SB_OPCODE_DCL_INPUT_PS_SGV && opcode != D3D10_SB_OPCODE_DCL_INPUT_PS_SIV)
            continue;
         for (size_t j = 0; j < undeclared.size(); j++)
         {
            if (undeclared_after[j] == first_body && i > 0)
            {
               undeclared_after[j] = i - 1;
            }
            if (tokens[instructions[i].begin + 2] < undeclared[j])
            {
               undeclared_after[j] = i;
            }
         }
      }
      if (std::ranges::find(undeclared_after, first_body) != undeclared_after.end())
         return refuse("no input declaration");
      const size_t last_target = DXBC::FindLastTargetDeclaration(tokens, instructions, first_body);
      const uint32_t color_output = target->reg;
      const uint32_t color_mask = target->mask;
      uint32_t motion = 0;
      std::vector<uint32_t> patched = DXBC::CopyDeclarations(tokens, instructions, first_body, 3, &motion, [&](size_t i)
         {
            std::vector<uint32_t> declarations;
            for (size_t j = 0; j < undeclared.size(); j++)
            {
               if (undeclared_after[j] == i)
               {
                  declarations.insert(declarations.end(), {DXBC::Opcode(D3D10_SB_OPCODE_DCL_INPUT_PS, 3) | ENCODE_D3D10_SB_INPUT_INTERPOLATION_MODE(D3D10_SB_INTERPOLATION_LINEAR), DXBC::Destination(D3D10_SB_OPERAND_TYPE_INPUT, DXBC::mask_xyw), undeclared[j]});
               }
            }
            if (i == last_target)
            {
               declarations.insert(declarations.end(), {DXBC::Opcode(D3D10_SB_OPCODE_DCL_OUTPUT, 3), DXBC::Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL), blended_motion_vector_target});
            }
            return declarations; });
      const uint32_t color = motion + 2;
      if (!DXBC::CopyBodyWithOutputsInTemps(tokens, instructions, first_body, [&](uint32_t reg)
             { return (reg == color_output ? color : UINT32_MAX); }, &patched))
         return refuse("unreadable operands");
      constexpr uint32_t one = std::bit_cast<uint32_t>(1.f);
      // Signature masks are plain component bits (x = 1), the operand token masks the same shifted
      patched.insert(patched.end(), {DXBC::Opcode(D3D10_SB_OPCODE_MOV, 5), DXBC::Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, color_mask << D3D10_SB_OPERAND_4_COMPONENT_MASK_SHIFT), color_output, DXBC::Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 1, 2, 3), color});
      if (vertex_shader)
      {
         AppendMotionVector(&patched, positions[0], positions[1], motion, blended_motion_vector_target, 0.f);
         // z: 1.0's bits where the motion isn't finite
         patched.insert(patched.end(), {DXBC::Opcode(D3D10_SB_OPCODE_AND, 10), DXBC::Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, D3D10_SB_OPERAND_4_COMPONENT_MASK_Z), blended_motion_vector_target, DXBC::Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 0, 0, 0), motion + 1, immediate, 0, 0, one, 0});
      }
      else
      {
         patched.insert(patched.end(), {DXBC::Opcode(D3D10_SB_OPCODE_MOV, 8), DXBC::Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, DXBC::mask_xy | D3D10_SB_OPERAND_4_COMPONENT_MASK_Z), blended_motion_vector_target, immediate, 0, 0, one, 0});
      }
      constexpr uint32_t w_destination = DXBC::Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, D3D10_SB_OPERAND_4_COMPONENT_MASK_W);
      if ((color_mask & 0x8) != 0)
      {
         patched.insert(patched.end(), {DXBC::Opcode(D3D10_SB_OPCODE_MOV, 5), w_destination, blended_motion_vector_target, DXBC::Source(D3D10_SB_OPERAND_TYPE_TEMP, 3, 3, 3, 3), color});
      }
      else
      {
         patched.insert(patched.end(), {DXBC::Opcode(D3D10_SB_OPCODE_MOV, 8), w_destination, blended_motion_vector_target, immediate, 0, 0, 0, one});
      }
      patched.insert(patched.end(), tokens.begin() + instructions.back().begin, tokens.end());

      InsertTargetOutput(&outputs, *target, blended_motion_vector_target, 0xF, 0);
      input_signature->data = DXBC::WriteSignature(inputs);
      output_signature->data = DXBC::WriteSignature(outputs);
      DXBC::WriteProgram(&patched, program);
      return DXBC::WriteChunks(chunks);
   }
} // namespace MotionVectorPatches
