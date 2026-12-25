// Clamps what a SPIR-V module's pixel shader writes to its first target, for ClampCheck.py. No Vulkan call.
// Usage: ClampTest.exe <in.spv> <out.spv> <OutputClamp's number> <components>. Exit code: 0 clamped, 2 nothing to clamp, 1 a file's error.
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <vector>

#include "Shaders/ShaderOutputClampSpirv.cpp"

int main(int argc, char** argv)
{
   if (argc != 5)
      return 1;
   std::ifstream file(argv[1], std::ios::binary);
   const std::vector<char> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
   const std::span words(reinterpret_cast<const uint32_t*>(bytes.data()), bytes.size() / sizeof(uint32_t));
   const auto clamped = Luma::Shaders::Patching::ClampSpirvOutput0(words, Luma::Shaders::Patching::OutputClamp(atoi(argv[3])), uint32_t(atoi(argv[4])));
   if (!clamped)
      return 2;
   std::ofstream out(argv[2], std::ios::binary | std::ios::trunc);
   out.write(reinterpret_cast<const char*>(clamped->data()), std::streamsize(clamped->size() * sizeof(uint32_t)));
   return out ? 0 : 1;
}
