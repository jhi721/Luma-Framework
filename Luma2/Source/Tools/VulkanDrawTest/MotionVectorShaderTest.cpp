// Patches SPIR-V vertex shaders to run twice, for MotionVectorShaderCheck.py. No Vulkan call.
// Usage: MotionVectorShaderTest.exe <folder for the results> <in.spv>... Per file and way it prints "<name> <way> ok <what the patch tells>" or "refused <why>" and
// writes <name>.<way>.spv, <way> being "same", "vertices" (the second run reads other vertex attributes), "kept" (the game's outputs stay, the positions come after them)
// or "invariant".
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

#include "Shaders/ShaderMotionVectorsSpirv.cpp"

using namespace Luma::Shaders;

namespace {
void Write(const std::filesystem::path& path, const std::vector<uint32_t>& words)
{
   std::ofstream(path, std::ios::binary | std::ios::trunc).write(reinterpret_cast<const char*>(words.data()), std::streamsize(words.size() * sizeof(uint32_t)));
}

// Of the vertex shader
std::string GetEntryPoint(std::span<const uint32_t> words)
{
   for (size_t at = Spirv::HEADER_WORDS; at < words.size();)
   {
      const auto instruction = Spirv::ReadInstruction(words, at);
      if (!instruction)
         break;
      if (instruction->op == Spirv::OP_ENTRY_POINT && instruction->operands[0] == 0)
         return reinterpret_cast<const char*>(instruction->operands.data() + 2);
      at = instruction->GetEnd();
   }
   return "main";
}
} // namespace

int main(int argc, char** argv)
{
   if (argc < 3)
      return 1;
   const std::filesystem::path folder = argv[1];
   Write(folder / "pixel.spv", Patching::MakeSpirvMotionVectorPixelShader());
   for (int i = 2; i < argc; i++)
   {
      std::ifstream file(argv[i], std::ios::binary);
      const std::vector<char> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
      const std::vector<uint32_t> words(reinterpret_cast<const uint32_t*>(bytes.data()), reinterpret_cast<const uint32_t*>(bytes.data()) + bytes.size() / sizeof(uint32_t));
      const std::string name = std::filesystem::path(argv[i]).filename().string(), entry_point = GetEntryPoint(words);
      for (const bool vertices : {false, true})
      {
         const char* const way = vertices ? "vertices" : "same";
         const auto patched = Patching::AddSpirvMotionVectors(words, {.entry_point = entry_point, .set = 3, .previous_vertices = vertices, .max_locations = 32});
         if (!patched)
         {
            printf("%s %s refused %s\n", name.c_str(), way, patched.error().c_str());
            continue;
         }
         printf("%s %s ok locations=%llx+%u push=%d texel=%d index=%d buffers=", name.c_str(), way, static_cast<unsigned long long>(patched->locations), patched->previous_location,
            patched->push_constants, patched->texel_buffers, patched->vertex_index);
         for (const auto& buffer : patched->buffers)
            printf("%u.%u%s>%u,", buffer.set, buffer.binding, buffer.storage ? "s" : "u", buffer.previous_binding);
         for (const auto& address : patched->addresses)
            printf(" address=%u:%u", address.push_offset, address.size);
         for (const auto& floats : patched->pushed_floats)
            printf(" floats=%u:%u", floats.offset, floats.size);
         printf("\n");
         Write(folder / (name + "." + way + ".spv"), patched->code);
      }
      const auto kept = Patching::AddSpirvMotionVectors(words, {.entry_point = entry_point, .set = 3, .max_locations = 32, .keep_outputs = true, .max_output_locations = 6});
      if (kept)
      {
         printf("%s kept ok %u\n", name.c_str(), kept->position_location);
         Write(folder / (name + ".kept.spv"), kept->code);
      }
      else
         printf("%s kept refused %s\n", name.c_str(), kept.error().c_str());
      const auto invariant = Patching::MakeSpirvPositionInvariant(words);
      printf("%s invariant %s\n", name.c_str(), invariant ? "ok" : "refused nothing to change");
      if (invariant)
         Write(folder / (name + ".invariant.spv"), *invariant);
   }
   return 0;
}
