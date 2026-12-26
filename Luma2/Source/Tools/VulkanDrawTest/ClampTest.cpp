// Clamps what a SPIR-V module's pixel shader writes to its first target, or replaces it, for ClampCheck.py. No Vulkan call.
// Usage: ClampTest.exe <in.spv> <out.spv> <OutputClamp's number> <components>, or "mask" <ReactiveMask's number>, or "motion" <the positions' location>. Exit code: 0 done, 2 nothing to clamp or replace, 1 a file's error.
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string_view>
#include <vector>

#include "Shaders/ShaderOutputClampSpirv.cpp"

int main(int argc, char** argv)
{
   if (argc != 5)
      return 1;
   std::ifstream file(argv[1], std::ios::binary);
   const std::vector<char> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
   const std::span words(reinterpret_cast<const uint32_t*>(bytes.data()), bytes.size() / sizeof(uint32_t));
   using namespace Luma::Shaders::Patching;
   const std::string_view what = argv[3];
   const uint32_t number = uint32_t(atoi(argv[4]));
   const auto clamped = what == "mask" ? WriteSpirvReactiveMask(words, ReactiveMask(number)) : what == "motion" ? WriteSpirvBlendedMotionVector(words, number)
                                                                                                                : ClampSpirvOutput0(words, OutputClamp(atoi(argv[3])), number);
   if (!clamped)
      return 2;
   std::ofstream out(argv[2], std::ios::binary | std::ios::trunc);
   out.write(reinterpret_cast<const char*>(clamped->data()), std::streamsize(clamped->size() * sizeof(uint32_t)));
   return out ? 0 : 1;
}
