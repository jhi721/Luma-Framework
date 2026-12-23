#include "Effects/MotionVectors/MotionVectorPatch.hpp"

#include <d3d11.h>

#include <algorithm>
#include <bit>

namespace Luma {
namespace Effects {
namespace MotionVectors {
namespace Patch {
using namespace Dxbc;

namespace {
std::vector<uint8_t> Refuse(std::string* error, const char* reason)
{
   *error = reason;
   return {};
}

// A pixel shader's color target: known by name, its system value is left undefined in the signature
bool IsTarget(const SignatureElement& element)
{
   return _stricmp(element.name.c_str(), "SV_Target") == 0;
}

// A pixel shader's container, signatures and program, checked for the pixel shader patches: game targets below the layout's
// `target_slot`, inputs below the added ones, one final ret (`early_returns`: also unconditional rets in the body, never a retc).
// `targets_only` also refuses other outputs (depth writers such as dgVoodoo's depth restores).
struct PixelShader
{
   std::vector<Chunk> chunks;
   Chunk* program = nullptr;
   Chunk* input_signature = nullptr;
   Chunk* output_signature = nullptr;
   std::vector<SignatureElement> inputs, outputs;
   SignatureElement target;
   std::vector<uint32_t> tokens;
   std::vector<Instruction> instructions;
   size_t first_body = 0;
};

bool ReadPixelShader(const uint8_t* code, size_t size, const Layout& layout, PixelShader* shader, std::string* error, bool targets_only, bool early_returns)
{
   if (!ReadChunks(code, size, &shader->chunks))
      return Refuse(error, "container"), false;
   shader->program = FindChunk(&shader->chunks, FourCC("SHEX"), FourCC("SHDR"));
   shader->input_signature = FindChunk(&shader->chunks, FourCC("ISGN"));
   shader->output_signature = FindChunk(&shader->chunks, FourCC("OSGN"));
   if (!shader->program || !shader->input_signature || !shader->output_signature || !ReadSignature(shader->input_signature->data, &shader->inputs) || !ReadSignature(shader->output_signature->data, &shader->outputs))
      return Refuse(error, "chunks"), false;
   const auto target = std::ranges::find_if(shader->outputs, IsTarget);
   if (target == shader->outputs.end() || std::ranges::any_of(shader->outputs, [&](const SignatureElement& element) { return IsTarget(element) ? element.reg >= layout.target_slot : targets_only; }) ||
      std::ranges::any_of(shader->inputs, [&](const SignatureElement& element) { return element.reg >= layout.current_position_register; }))
      return Refuse(error, "signatures"), false;
   shader->target = *target;

   if (!ReadProgram(*shader->program, &shader->tokens, &shader->instructions, &shader->first_body))
      return Refuse(error, "lengths"), false;
   const auto& instructions = shader->instructions;
   if (shader->first_body >= instructions.size() || instructions.back().opcode != D3D10_SB_OPCODE_RET || std::ranges::any_of(instructions.begin() + shader->first_body, instructions.end() - 1, [&](const Instruction& instruction) { return (instruction.opcode == D3D10_SB_OPCODE_RET && !early_returns) || instruction.opcode == D3D10_SB_OPCODE_RETC; }))
      return Refuse(error, "returns"), false;
   return true;
}

// The declaration the position inputs go after, `first_body` (refused) without an output declaration, or one that comes first
size_t FindMotionVectorInputsPosition(const std::vector<Instruction>& instructions, size_t first_body)
{
   const size_t first_output = size_t(std::ranges::find_if(instructions.begin(), instructions.begin() + first_body, [](const Instruction& instruction) { return instruction.opcode == D3D10_SB_OPCODE_DCL_OUTPUT; }) -
      instructions.begin());
   if (first_output == first_body || first_output == 0)
      return first_body;
   const size_t last_input = FindLastDeclaration(instructions, first_body, {D3D10_SB_OPCODE_DCL_INPUT_PS, D3D10_SB_OPCODE_DCL_INPUT_PS_SGV, D3D10_SB_OPCODE_DCL_INPUT_PS_SIV});
   return (last_input != first_body ? last_input : (first_output - 1));
}

void AppendMotionVectorInputDeclarations(std::vector<uint32_t>* tokens, const Layout& layout)
{
   for (const uint32_t reg : {layout.current_position_register, layout.previous_position_register})
      tokens->insert(tokens->end(), {ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_DCL_INPUT_PS) | ENCODE_D3D10_SB_INPUT_INTERPOLATION_MODE(D3D10_SB_INTERPOLATION_LINEAR) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(3), Destination(D3D10_SB_OPERAND_TYPE_INPUT, MASK_XYW), reg});
}

// In UV space, into `target_slot`.xy: (previous.xy / previous.w - current.xy / current.w) * (0.5, -0.5), through two temps
void AppendMotionVector(std::vector<uint32_t>* tokens, const Layout& layout, uint32_t current, uint32_t previous)
{
   constexpr uint32_t DIV = ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_DIV) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(7);
   tokens->insert(tokens->end(), {
                                    DIV,
                                    Destination(D3D10_SB_OPERAND_TYPE_TEMP, MASK_XY),
                                    current,
                                    Source(D3D10_SB_OPERAND_TYPE_INPUT, 0, 1, 0, 0),
                                    layout.current_position_register,
                                    Source(D3D10_SB_OPERAND_TYPE_INPUT, 3, 3, 3, 3),
                                    layout.current_position_register,
                                    DIV,
                                    Destination(D3D10_SB_OPERAND_TYPE_TEMP, MASK_XY),
                                    previous,
                                    Source(D3D10_SB_OPERAND_TYPE_INPUT, 0, 1, 0, 0),
                                    layout.previous_position_register,
                                    Source(D3D10_SB_OPERAND_TYPE_INPUT, 3, 3, 3, 3),
                                    layout.previous_position_register,
                                    ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_ADD) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(8),
                                    Destination(D3D10_SB_OPERAND_TYPE_TEMP, MASK_XY),
                                    current,
                                    Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 1, 0, 0),
                                    previous,
                                    Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 1, 0, 0) | ENCODE_D3D10_SB_OPERAND_EXTENDED(true),
                                    ENCODE_D3D10_SB_EXTENDED_OPERAND_MODIFIER(D3D10_SB_OPERAND_MODIFIER_NEG),
                                    current,
                                    ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_MUL) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(10),
                                    Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, MASK_XY),
                                    layout.target_slot,
                                    Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 1, 0, 0),
                                    current,
                                    ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_IMMEDIATE32),
                                    std::bit_cast<uint32_t>(0.5f),
                                    std::bit_cast<uint32_t>(-0.5f),
                                    0,
                                    0,
                                 });
}

// Signature masks are plain component bits (x = 1), unlike the operand token masks
void AddMotionVectorInputSignature(PixelShader* shader, const Layout& layout)
{
   shader->inputs.push_back({.name = SEMANTIC_NAME, .semantic_index = 0, .system_value = 0, .component_type = 3, .reg = layout.current_position_register, .mask = 0xF, .rw_mask = 0xB});
   shader->inputs.push_back({.name = SEMANTIC_NAME, .semantic_index = 1, .system_value = 0, .component_type = 3, .reg = layout.previous_position_register, .mask = 0xF, .rw_mask = 0xB});
   shader->input_signature->data = WriteSignature(shader->inputs);
}
} // namespace

std::vector<uint8_t> PatchVertexShader(const uint8_t* code, size_t size, const Layout& layout, std::string* error, bool* declares_resources, const PreviousVertices* previous_vertices)
{
   std::vector<Chunk> chunks;
   if (!ReadChunks(code, size, &chunks))
      return Refuse(error, "container");
   Chunk* const program = FindChunk(&chunks, FourCC("SHEX"), FourCC("SHDR"));
   Chunk* const output_signature = FindChunk(&chunks, FourCC("OSGN"));
   std::vector<SignatureElement> outputs;
   if (!program || !output_signature || !ReadSignature(output_signature->data, &outputs))
      return Refuse(error, "chunks");
   const auto position = std::ranges::find_if(outputs, [](const SignatureElement& element) { return element.system_value == 1; }); // D3D_NAME_POSITION
   if (position == outputs.end() || std::ranges::any_of(outputs, [&](const SignatureElement& element) { return element.reg >= layout.current_position_register; }))
      return Refuse(error, "outputs");
   const uint32_t position_register = position->reg;

   std::vector<uint32_t> tokens;
   std::vector<Instruction> instructions;
   size_t first_body;
   if (!ReadProgram(*program, &tokens, &instructions, &first_body))
      return Refuse(error, "lengths");
   if (first_body >= instructions.size() || instructions.back().opcode != D3D10_SB_OPCODE_RET || std::count_if(instructions.begin() + first_body, instructions.end(), [](const Instruction& instruction) { return instruction.opcode == D3D10_SB_OPCODE_RET; }) != 1)
      return Refuse(error, "returns");

   // Added declarations: each per-draw constant buffer again at its previous frame slot (same size and indexing), each resource
   // again at the second run's slots, the jitter buffer, the two outputs, one temp
   const auto is_resource_declaration = [](D3D10_SB_OPCODE_TYPE opcode) { return opcode == D3D10_SB_OPCODE_DCL_RESOURCE || opcode == D3D11_SB_OPCODE_DCL_RESOURCE_RAW || opcode == D3D11_SB_OPCODE_DCL_RESOURCE_STRUCTURED; };
   size_t object_index = first_body;
   for (size_t i = 0; i < first_body; i++)
   {
      const Instruction& instruction = instructions[i];
      // An input index range is read only, the same in both runs (Persona 4 Golden's skinning weights, v7-v12), unless the second
      // run's POSITION is redirected; an output one would index the redirected writes
      const bool input_index_range = instruction.opcode == D3D10_SB_OPCODE_DCL_INDEX_RANGE && !previous_vertices && DECODE_D3D10_SB_OPERAND_TYPE(tokens[instruction.begin + 1]) == D3D10_SB_OPERAND_TYPE_INPUT;
      if ((instruction.opcode == D3D10_SB_OPCODE_DCL_INDEX_RANGE && !input_index_range) || instruction.opcode == D3D11_SB_OPCODE_DCL_FUNCTION_BODY)
         return Refuse(error, "declarations");
      // A 1D immediate register: operand token, then the slot
      if (is_resource_declaration(instruction.opcode) && (instruction.length < 3 || DECODE_D3D10_SB_OPERAND_TYPE(tokens[instruction.begin + 1]) != D3D10_SB_OPERAND_TYPE_RESOURCE || DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(tokens[instruction.begin + 1]) != D3D10_SB_OPERAND_INDEX_1D || tokens[instruction.begin + 2] >= layout.resource_slots))
         return Refuse(error, "resources");
      if (declares_resources && is_resource_declaration(instruction.opcode))
      {
         *declares_resources = true;
      }
      if (instruction.opcode == D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER && instruction.length == 4)
      {
         const uint32_t slot = tokens[instruction.begin + 2];
         if (slot == layout.jitter_slot || std::ranges::any_of(layout.previous_slots, [&](const auto& slots) { return slots.second == slot; }))
            return Refuse(error, "slot taken");
         if (slot == layout.object_slot)
            object_index = i;
      }
   }
   if (object_index == first_body)
      return Refuse(error, "no object constants");
   const size_t last_output = FindLastDeclaration(instructions, first_body, {D3D10_SB_OPCODE_DCL_OUTPUT, D3D10_SB_OPCODE_DCL_OUTPUT_SIV, D3D10_SB_OPCODE_DCL_OUTPUT_SGV});

   // The previous vertices: the POSITION input's register, a free one for SV_VertexID, and where their declarations go (the raw
   // buffer after the last buffer or resource, SV_VertexID after the last input)
   Chunk* input_signature = nullptr;
   std::vector<SignatureElement> inputs;
   uint32_t position_input = 0;
   uint32_t vertex_id_input = 0;
   size_t last_resource = first_body;
   size_t last_input = first_body;
   if (previous_vertices)
   {
      input_signature = FindChunk(&chunks, FourCC("ISGN"));
      if (!input_signature || !ReadSignature(input_signature->data, &inputs))
         return Refuse(error, "previous vertices: input signature");
      const auto position_element = std::ranges::find_if(inputs, [](const SignatureElement& element) { return element.system_value == 0 && element.semantic_index == 0 && _stricmp(element.name.c_str(), "POSITION") == 0; });
      if (position_element == inputs.end())
         return Refuse(error, "previous vertices: no POSITION input");
      position_input = position_element->reg;
      for (const SignatureElement& element : inputs)
      {
         vertex_id_input = (std::max)(vertex_id_input, element.reg + 1);
      }
      last_resource = FindLastDeclaration(instructions, first_body, {D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER, D3D10_SB_OPCODE_DCL_SAMPLER, D3D10_SB_OPCODE_DCL_RESOURCE, D3D11_SB_OPCODE_DCL_RESOURCE_RAW, D3D11_SB_OPCODE_DCL_RESOURCE_STRUCTURED});
      last_input = FindLastDeclaration(instructions, first_body, {D3D10_SB_OPCODE_DCL_INPUT, D3D10_SB_OPCODE_DCL_INPUT_SGV, D3D10_SB_OPCODE_DCL_INPUT_SIV});
      if (vertex_id_input >= D3D11_VS_INPUT_REGISTER_COUNT || last_resource == first_body || last_input == first_body)
         return Refuse(error, "previous vertices: declarations");
   }

   uint32_t scratch;
   std::vector<uint32_t> declarations = CopyDeclarations(tokens, instructions, first_body, (previous_vertices ? 2 : 1), &scratch, [&](size_t i) {
         const Instruction& instruction = instructions[i];
         std::vector<uint32_t> added;
         if (is_resource_declaration(instruction.opcode))
         {
            added.assign(tokens.begin() + instruction.begin, tokens.begin() + instruction.begin + instruction.length);
            added[2] += layout.previous_resources_slot;
         }
         else if (instruction.opcode == D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER && instruction.length == 4 && layout.PreviousSlot(tokens[instruction.begin + 2]) != tokens[instruction.begin + 2])
         {
            added.assign(tokens.begin() + instruction.begin, tokens.begin() + instruction.begin + instruction.length);
            added[2] = layout.PreviousSlot(added[2]);
            if (i == object_index)
            {
               // The jitter: one register, immediate indexing
               added.insert(added.end(), tokens.begin() + instruction.begin, tokens.begin() + instruction.begin + instruction.length);
               added[instruction.length] &= ~D3D10_SB_CONSTANT_BUFFER_ACCESS_PATTERN_MASK;
               added[instruction.length + 2] = layout.jitter_slot;
               added[instruction.length + 3] = 1;
            }
         }
         if (i == last_output)
         {
            for (const uint32_t reg : {layout.current_position_register, layout.previous_position_register})
               added.insert(added.end(), {ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_DCL_OUTPUT) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(3), Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL), reg});
         }
         if (previous_vertices && i == last_resource)
         {
            added.insert(added.end(), {Opcode(D3D11_SB_OPCODE_DCL_RESOURCE_RAW, 3), ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_0_COMPONENT) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_RESOURCE) | ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(D3D10_SB_OPERAND_INDEX_1D) | ENCODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, D3D10_SB_OPERAND_INDEX_IMMEDIATE32), previous_vertices->slot});
         }
         if (previous_vertices && i == last_input)
         {
            added.insert(added.end(), {Opcode(D3D10_SB_OPCODE_DCL_INPUT_SGV, 4), Destination(D3D10_SB_OPERAND_TYPE_INPUT, D3D10_SB_OPERAND_4_COMPONENT_MASK_X), vertex_id_input, D3D10_SB_NAME_VERTEX_ID});
         }
         return added; });
   const uint32_t previous_position = scratch + 1; // The previous vertices' position (their second temp)

   // The two runs. Outputs are only ever destinations in vertex shaders.
   std::vector<uint32_t> body;
   bool projects = layout.view_projection_row == Layout::NO_ROW;
   for (int run = 0; run < 2; run++)
   {
      const bool previous = run == 1;
      if (previous && previous_vertices)
      {
         // The previous position from the copy, through the scratch temp (dead until the run's first output write): its byte
         // address at SV_VertexID * stride + offset, the current position past the copy's end
         constexpr uint32_t IMMEDIATE = ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_1_COMPONENT) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_IMMEDIATE32);
         const uint32_t components = previous_vertices->components;
         body.insert(body.end(), {
                                    Opcode(D3D11_SB_OPCODE_BUFINFO, 5),
                                    Destination(D3D10_SB_OPERAND_TYPE_TEMP, D3D10_SB_OPERAND_4_COMPONENT_MASK_X),
                                    scratch,
                                    Source(D3D10_SB_OPERAND_TYPE_RESOURCE, 0, 0, 0, 0),
                                    previous_vertices->slot,
                                    Opcode(D3D10_SB_OPCODE_IMAD, 9),
                                    Destination(D3D10_SB_OPERAND_TYPE_TEMP, D3D10_SB_OPERAND_4_COMPONENT_MASK_W),
                                    previous_position,
                                    Source(D3D10_SB_OPERAND_TYPE_INPUT, 0, 0, 0, 0),
                                    vertex_id_input,
                                    IMMEDIATE,
                                    previous_vertices->stride,
                                    IMMEDIATE,
                                    previous_vertices->offset,
                                 });
         if (previous_vertices->per_draw_base)
         {
            body.insert(body.end(), {
                                       Opcode(D3D10_SB_OPCODE_IADD, 8),
                                       Destination(D3D10_SB_OPERAND_TYPE_TEMP, D3D10_SB_OPERAND_4_COMPONENT_MASK_W),
                                       previous_position,
                                       Source(D3D10_SB_OPERAND_TYPE_TEMP, 3, 3, 3, 3),
                                       previous_position,
                                       (Source(D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER, 2, 2, 2, 2) & ~D3D10_SB_OPERAND_INDEX_DIMENSION_MASK) | ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(D3D10_SB_OPERAND_INDEX_2D) | ENCODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(1, D3D10_SB_OPERAND_INDEX_IMMEDIATE32),
                                       layout.jitter_slot,
                                       0,
                                    });
         }
         body.insert(body.end(), {
                                    Opcode(D3D10_SB_OPCODE_IADD, 7),
                                    Destination(D3D10_SB_OPERAND_TYPE_TEMP, D3D10_SB_OPERAND_4_COMPONENT_MASK_Y),
                                    scratch,
                                    Source(D3D10_SB_OPERAND_TYPE_TEMP, 3, 3, 3, 3),
                                    previous_position,
                                    IMMEDIATE,
                                    components * 4,
                                    Opcode(D3D10_SB_OPCODE_UGE, 7),
                                    Destination(D3D10_SB_OPERAND_TYPE_TEMP, D3D10_SB_OPERAND_4_COMPONENT_MASK_Y),
                                    scratch,
                                    Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 0, 0, 0),
                                    scratch,
                                    Source(D3D10_SB_OPERAND_TYPE_TEMP, 1, 1, 1, 1),
                                    scratch,
                                    Opcode(D3D11_SB_OPCODE_LD_RAW, 7),
                                    Destination(D3D10_SB_OPERAND_TYPE_TEMP, (components == 4 ? D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL : D3D10_SB_OPERAND_4_COMPONENT_MASK_X | D3D10_SB_OPERAND_4_COMPONENT_MASK_Y | D3D10_SB_OPERAND_4_COMPONENT_MASK_Z)),
                                    previous_position,
                                    Source(D3D10_SB_OPERAND_TYPE_TEMP, 3, 3, 3, 3),
                                    previous_position,
                                    Source(D3D10_SB_OPERAND_TYPE_RESOURCE, 0, 1, 2, 3),
                                    previous_vertices->slot,
                                 });
         if (components != 4)
         {
            body.insert(body.end(), {Opcode(D3D10_SB_OPCODE_MOV, 5), Destination(D3D10_SB_OPERAND_TYPE_TEMP, D3D10_SB_OPERAND_4_COMPONENT_MASK_W), previous_position, IMMEDIATE, std::bit_cast<uint32_t>(1.f)});
         }
         body.insert(body.end(), {
                                    Opcode(D3D10_SB_OPCODE_MOVC, 9),
                                    Destination(D3D10_SB_OPERAND_TYPE_TEMP, D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL),
                                    previous_position,
                                    Source(D3D10_SB_OPERAND_TYPE_TEMP, 1, 1, 1, 1),
                                    scratch,
                                    Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 1, 2, 3),
                                    previous_position,
                                    Source(D3D10_SB_OPERAND_TYPE_INPUT, 0, 1, 2, 3),
                                    position_input,
                                 });
      }
      for (size_t i = first_body; i < instructions.size(); i++)
      {
         const Instruction& instruction = instructions[i];
         if (!previous && i + 1 == instructions.size())
            break; // The first run's ret
         if (instruction.opcode == D3D10_SB_OPCODE_LABEL || instruction.opcode == D3D10_SB_OPCODE_CALL || instruction.opcode == D3D10_SB_OPCODE_CALLC || instruction.opcode == D3D11_SB_OPCODE_INTERFACE_CALL || instruction.opcode == D3D10_SB_OPCODE_RETC || instruction.opcode == D3D10_SB_OPCODE_CUSTOMDATA)
            return Refuse(error, "control flow");
         const size_t offset = body.size();
         body.insert(body.end(), tokens.begin() + instruction.begin, tokens.begin() + instruction.begin + instruction.length);
         bool supported = true;
         const bool walked = WalkOperands(tokens, instruction, [&](size_t token_position, size_t index_position) {
               uint32_t& token = body[offset + token_position - instruction.begin];
               const D3D10_SB_OPERAND_TYPE type = DECODE_D3D10_SB_OPERAND_TYPE(token);
               if (type == D3D10_SB_OPERAND_TYPE_OUTPUT)
               {
                  if (index_position == NO_INDEX || DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, token) != D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
                     return supported = false;
                  uint32_t& index = body[offset + index_position - instruction.begin];
                  // SV_Position goes to the scratch temp in the first run (copied to its output and ours after), to ours in
                  // the second. The second run's other outputs go to the scratch temp, dead.
                  if (previous && index == position_register)
                  {
                     index = layout.previous_position_register;
                  }
                  else if (!previous && index != position_register)
                  {
                     return true;
                  }
                  else
                  {
                     token = (token & ~D3D10_SB_OPERAND_TYPE_MASK) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_TEMP);
                     index = scratch;
                  }
               }
               else if (previous && previous_vertices && type == D3D10_SB_OPERAND_TYPE_INPUT)
               {
                  if (index_position == NO_INDEX || DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, token) != D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
                     return supported = false;
                  // The second run's position input is the previous one (same swizzle)
                  if (uint32_t& index = body[offset + index_position - instruction.begin]; index == position_input)
                  {
                     token = (token & ~D3D10_SB_OPERAND_TYPE_MASK) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_TEMP);
                     index = previous_position;
                  }
               }
               else if (previous && type == D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER && index_position != NO_INDEX)
               {
                  uint32_t& index = body[offset + index_position - instruction.begin];
                  index = layout.PreviousSlot(index);
               }
               else if (type == D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER && index_position != NO_INDEX && tokens[index_position] == layout.object_slot && DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(1, token) == D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
               {
                  const uint32_t row = tokens[index_position + 1];
                  projects |= row >= layout.view_projection_row && row < layout.view_projection_row + 4;
               }
               else if (previous && type == D3D10_SB_OPERAND_TYPE_RESOURCE)
               {
                  if (index_position == NO_INDEX || DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, token) != D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
                     return supported = false;
                  body[offset + index_position - instruction.begin] += layout.previous_resources_slot;
               }
               return true; });
         if (!walked || !supported)
            return Refuse(error, "operands");
      }
      if (!previous)
      {
         // Our unjittered current position output, then SV_Position with xy += jitter * w
         constexpr uint32_t MOV = ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_MOV) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(5);
         constexpr uint32_t JITTER_OPERAND = ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) | ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE) | ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE(0, 1, 0, 0) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER) | ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(D3D10_SB_OPERAND_INDEX_2D) | ENCODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, D3D10_SB_OPERAND_INDEX_IMMEDIATE32) | ENCODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(1, D3D10_SB_OPERAND_INDEX_IMMEDIATE32);
         body.insert(body.end(), {
                                    MOV,
                                    Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL),
                                    layout.current_position_register,
                                    Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 1, 2, 3),
                                    scratch,
                                    ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_MAD) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(10),
                                    Destination(D3D10_SB_OPERAND_TYPE_TEMP, MASK_XY),
                                    scratch,
                                    JITTER_OPERAND,
                                    layout.jitter_slot,
                                    0,
                                    Source(D3D10_SB_OPERAND_TYPE_TEMP, 3, 3, 3, 3),
                                    scratch,
                                    Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 1, 0, 0),
                                    scratch,
                                    MOV,
                                    Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL),
                                    position_register,
                                    Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 1, 2, 3),
                                    scratch,
                                 });
      }
   }

   if (!projects)
      return Refuse(error, "screen space (view projection unused)");
   declarations.insert(declarations.end(), body.begin(), body.end());
   // The raw buffer load is SM5: an SM4 shader (dgVoodoo 2.81.3's vs_4_0) becomes vs_5_0, its instructions a subset of SM5's. Feature
   // level 11_0 links it to the game's SM4 pixel shaders.
   if (previous_vertices && DECODE_D3D10_SB_TOKENIZED_PROGRAM_MAJOR_VERSION(declarations[0]) < 5)
   {
      declarations[0] = ENCODE_D3D10_SB_TOKENIZED_PROGRAM_VERSION_TOKEN(DECODE_D3D10_SB_TOKENIZED_PROGRAM_TYPE(declarations[0]), 5, 0);
      program->fourcc = FourCC("SHEX");
   }
   WriteProgram(&declarations, program);

   SignatureElement element = {SEMANTIC_NAME, 0, 0, 3 /* float */, layout.current_position_register, 0xF, 0};
   outputs.push_back(element);
   element.semantic_index = 1;
   element.reg = layout.previous_position_register;
   outputs.push_back(element);
   output_signature->data = WriteSignature(outputs);
   if (previous_vertices)
   {
      inputs.push_back({"SV_VertexID", 0, D3D_NAME_VERTEX_ID, D3D_REGISTER_COMPONENT_UINT32, vertex_id_input, 0x1, 0x1});
      input_signature->data = WriteSignature(inputs);
   }
   return WriteChunks(chunks);
}

std::vector<uint8_t> PatchPixelShader(const uint8_t* code, size_t size, const Layout& layout, std::string* error, bool targets_only)
{
   PixelShader shader;
   if (!ReadPixelShader(code, size, layout, &shader, error, targets_only, false))
      return {};
   const auto& tokens = shader.tokens;
   const auto& instructions = shader.instructions;
   const size_t first_body = shader.first_body;

   // The two inputs after the last input (or before the outputs), the target after the last output
   const size_t last_input = FindMotionVectorInputsPosition(instructions, first_body);
   if (last_input == first_body)
      return Refuse(error, "no outputs");
   const size_t last_output = FindLastTargetDeclaration(tokens, instructions, first_body);
   uint32_t temp;
   std::vector<uint32_t> declarations = CopyDeclarations(tokens, instructions, first_body, 2, &temp, [&](size_t i) {
         std::vector<uint32_t> added;
         if (i == last_input)
         {
            AppendMotionVectorInputDeclarations(&added, layout);
         }
         if (i == last_output)
         {
            added.insert(added.end(), {ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_DCL_OUTPUT) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(3), Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, MASK_XY), layout.target_slot});
         }
         return added; });

   // Before the final ret
   const size_t last = instructions.back().begin;
   declarations.insert(declarations.end(), tokens.begin() + instructions[first_body].begin, tokens.begin() + last);
   AppendMotionVector(&declarations, layout, temp, temp + 1);
   declarations.insert(declarations.end(), tokens.begin() + last, tokens.end());
   WriteProgram(&declarations, shader.program);

   AddMotionVectorInputSignature(&shader, layout);
   SignatureElement output = shader.target;
   output.semantic_index = layout.target_slot;
   output.reg = layout.target_slot;
   output.component_type = D3D_REGISTER_COMPONENT_FLOAT32; // Whatever the game's target holds
   output.mask = 0x3;
   output.rw_mask = 0;
   shader.outputs.insert(std::ranges::find_if(shader.outputs.rbegin(), shader.outputs.rend(), IsTarget).base(), output);
   shader.output_signature->data = WriteSignature(shader.outputs);
   return WriteChunks(shader.chunks);
}

std::vector<uint8_t> PatchPixelShaderReactive(const uint8_t* code, size_t size, const Layout& layout, uint32_t reactive_slot, ReactiveMode mode, std::string* error, bool targets_only)
{
   PixelShader shader;
   if (!ReadPixelShader(code, size, layout, &shader, error, targets_only, true))
      return {};
   auto& [chunks, program, input_signature, output_signature, inputs, outputs, target, tokens, instructions, first_body] = shader;
   const bool additive_one = mode == ReactiveMode::AdditiveOne;
   const bool additive = mode == ReactiveMode::Additive || additive_one;
   const bool premultiplied = mode == ReactiveMode::Premultiplied;
   const bool motion_vectors = mode == ReactiveMode::AlphaMotionVectors;
   const bool mask = reactive_slot != UINT32_MAX;
   // The game's other targets are written as they were (UE3's translucents also write o1.x, Mass Effect Legendary Edition); the
   // blended color, and its alpha, must then be RT0's
   if ((outputs.size() > 1 && target.reg != 0) || (!mask && !motion_vectors))
      return Refuse(error, "targets");
   // The color is copied whole and its alpha read: a float4 target only (not e.g. dgVoodoo's own R32_UINT .x outputs, where the
   // NVIDIA driver's compiler crashed on the result and removed the device)
   if (target.component_type != D3D_REGISTER_COMPONENT_FLOAT32 || target.mask != 0xF)
      return Refuse(error, "target type");
   const size_t last_output = FindLastTargetDeclaration(tokens, instructions, first_body);
   if (last_output == first_body)
      return Refuse(error, "no outputs");
   const size_t last_input = FindMotionVectorInputsPosition(instructions, first_body);
   if (motion_vectors && last_input == first_body)
      return Refuse(error, "no input position");
   uint32_t temp;
   // The motion vectors take a third temp: Mass Effect 2007's and Borderlands 2's masks stay as they were
   std::vector<uint32_t> declarations = CopyDeclarations(tokens, instructions, first_body, motion_vectors ? 3 : 2, &temp, [&](size_t i) {
         std::vector<uint32_t> added;
         if (motion_vectors && i == last_input)
         {
            AppendMotionVectorInputDeclarations(&added, layout);
         }
         if (i == last_output)
         {
            if (motion_vectors)
            {
               added.insert(added.end(), {ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_DCL_OUTPUT) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(3), Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL), layout.target_slot});
            }
            if (mask)
            {
               added.insert(added.end(), {ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_DCL_OUTPUT) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(3), Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, MASK_XY), reactive_slot});
            }
         }
         return added; });

   const uint32_t color = temp;
   const uint32_t scratch = temp + 1;
   const uint32_t previous_position_temp = temp + 2; // The motion vector's second temp (`AppendMotionVector`)

   constexpr uint32_t MASK_X = D3D10_SB_OPERAND_4_COMPONENT_MASK_X;
   constexpr uint32_t MOV = ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_MOV) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(5);
   constexpr uint32_t MAX = ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_MAX) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(7);
   constexpr uint32_t IMMEDIATE = ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_IMMEDIATE32);
   constexpr uint32_t ONE = std::bit_cast<uint32_t>(1.f);
   std::vector<uint32_t> reactive = {MOV, Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL), target.reg, Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 1, 2, 3), color};
   if (additive || premultiplied)
   {
      if (additive)
      {
         // reactive.y = 0
         reactive.insert(reactive.end(), {Opcode(D3D10_SB_OPCODE_MOV, 8), Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, D3D10_SB_OPERAND_4_COMPONENT_MASK_Y), reactive_slot, IMMEDIATE, 0, 0, 0, 0});
      }
      // scratch.x = max(r, g, b, 0), scratch.y = scratch.x + 1, scratch.x /= scratch.y
      reactive.insert(reactive.end(), {
                                         MAX,
                                         Destination(D3D10_SB_OPERAND_TYPE_TEMP, MASK_X),
                                         scratch,
                                         Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 0, 0, 0),
                                         color,
                                         Source(D3D10_SB_OPERAND_TYPE_TEMP, 1, 1, 1, 1),
                                         color,
                                         MAX,
                                         Destination(D3D10_SB_OPERAND_TYPE_TEMP, MASK_X),
                                         scratch,
                                         Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 0, 0, 0),
                                         scratch,
                                         Source(D3D10_SB_OPERAND_TYPE_TEMP, 2, 2, 2, 2),
                                         color,
                                         ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_MAX) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(10),
                                         Destination(D3D10_SB_OPERAND_TYPE_TEMP, MASK_X),
                                         scratch,
                                         Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 0, 0, 0),
                                         scratch,
                                         IMMEDIATE,
                                         0,
                                         0,
                                         0,
                                         0,
                                         ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_ADD) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(10),
                                         Destination(D3D10_SB_OPERAND_TYPE_TEMP, D3D10_SB_OPERAND_4_COMPONENT_MASK_Y),
                                         scratch,
                                         Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 0, 0, 0),
                                         scratch,
                                         IMMEDIATE,
                                         ONE,
                                         ONE,
                                         ONE,
                                         ONE,
                                         ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_DIV) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(7),
                                         Destination(D3D10_SB_OPERAND_TYPE_TEMP, MASK_X),
                                         scratch,
                                         Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 0, 0, 0),
                                         scratch,
                                         Source(D3D10_SB_OPERAND_TYPE_TEMP, 1, 1, 1, 1),
                                         scratch,
                                      });
      // Additive: reactive.x = saturate(scratch.x * a); ONE / ONE: reactive.x = saturate(scratch.x); premultiplied:
      // reactive.x = saturate(max(scratch.x, a)) (y = a below)
      if (additive_one)
      {
         reactive.insert(reactive.end(), {Opcode(D3D10_SB_OPCODE_MOV, 5, true), Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, MASK_X), reactive_slot, Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 0, 0, 0), scratch});
      }
      else
      {
         reactive.insert(reactive.end(), {
                                            Opcode((additive ? D3D10_SB_OPCODE_MUL : D3D10_SB_OPCODE_MAX), 7, true),
                                            Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, MASK_X),
                                            reactive_slot,
                                            Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 0, 0, 0),
                                            scratch,
                                            Source(D3D10_SB_OPERAND_TYPE_TEMP, 3, 3, 3, 3),
                                            color,
                                         });
      }
   }
   else if (motion_vectors)
   {
      // The motion vector (as `PatchPixelShader`), then w = saturate(a * 5 - 2) for the target's blend (z = 0: an unwritten
      // component is undefined)
      AppendMotionVector(&reactive, layout, scratch, previous_position_temp);
      constexpr uint32_t WEIGHT_SCALE = std::bit_cast<uint32_t>(5.f); // saturate(a * 5 - 2): 0 up to 0.4, 1 from 0.6
      constexpr uint32_t WEIGHT_OFFSET = std::bit_cast<uint32_t>(-2.f);
      reactive.insert(reactive.end(), {
                                         ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_MOV) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(8),
                                         Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, D3D10_SB_OPERAND_4_COMPONENT_MASK_Z),
                                         layout.target_slot,
                                         IMMEDIATE,
                                         0,
                                         0,
                                         0,
                                         0,
                                         Opcode(D3D10_SB_OPCODE_MAD, 15, true),
                                         Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, D3D10_SB_OPERAND_4_COMPONENT_MASK_W),
                                         layout.target_slot,
                                         Source(D3D10_SB_OPERAND_TYPE_TEMP, 3, 3, 3, 3),
                                         color,
                                         IMMEDIATE,
                                         WEIGHT_SCALE,
                                         WEIGHT_SCALE,
                                         WEIGHT_SCALE,
                                         WEIGHT_SCALE,
                                         IMMEDIATE,
                                         WEIGHT_OFFSET,
                                         WEIGHT_OFFSET,
                                         WEIGHT_OFFSET,
                                         WEIGHT_OFFSET,
                                      });
   }
   if (mask && !additive)
   {
      reactive.insert(reactive.end(), {MOV | ENCODE_D3D10_SB_INSTRUCTION_SATURATE(true), Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, (premultiplied ? D3D10_SB_OPERAND_4_COMPONENT_MASK_Y : MASK_XY)), reactive_slot, Source(D3D10_SB_OPERAND_TYPE_TEMP, 3, 3, 3, 3), color});
   }
   // The body with the target retyped to the color temp (outputs are only ever destinations), the epilogue before each ret
   for (size_t i = first_body; i + 1 < instructions.size(); i++)
   {
      const Instruction& instruction = instructions[i];
      if (instruction.opcode == D3D10_SB_OPCODE_RET)
      {
         declarations.insert(declarations.end(), reactive.begin(), reactive.end());
      }
      const size_t offset = declarations.size();
      declarations.insert(declarations.end(), tokens.begin() + instruction.begin, tokens.begin() + instruction.begin + instruction.length);
      bool supported = true;
      const bool walked = WalkOperands(tokens, instruction, [&](size_t token_position, size_t index_position) {
            uint32_t& token = declarations[offset + token_position - instruction.begin];
            if (DECODE_D3D10_SB_OPERAND_TYPE(token) != D3D10_SB_OPERAND_TYPE_OUTPUT)
               return true;
            if (index_position == NO_INDEX || DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, token) != D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
               return supported = false;
            if (tokens[index_position] != target.reg)
               return true;
            token = (token & ~D3D10_SB_OPERAND_TYPE_MASK) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_TEMP);
            declarations[offset + index_position - instruction.begin] = color;
            return true; });
      if (!walked || !supported)
         return Refuse(error, "operands");
   }
   declarations.insert(declarations.end(), reactive.begin(), reactive.end());
   declarations.insert(declarations.end(), tokens.begin() + instructions.back().begin, tokens.end());
   WriteProgram(&declarations, program);

   // Targets like the game's (signature masks are plain component bits, x = 1, unlike operand token masks), after the last target
   SignatureElement output = target;
   output.rw_mask = 0;
   if (motion_vectors)
   {
      AddMotionVectorInputSignature(&shader, layout);
      output.semantic_index = layout.target_slot;
      output.reg = layout.target_slot;
      output.mask = 0xF;
      outputs.insert(std::ranges::find_if(outputs.rbegin(), outputs.rend(), IsTarget).base(), output);
   }
   if (mask)
   {
      output.semantic_index = reactive_slot;
      output.reg = reactive_slot;
      output.mask = 0x3;
      outputs.insert(std::ranges::find_if(outputs.rbegin(), outputs.rend(), IsTarget).base(), output);
   }
   output_signature->data = WriteSignature(outputs);
   return WriteChunks(chunks);
}
} // namespace Patch
} // namespace MotionVectors
} // namespace Effects
} // namespace Luma
