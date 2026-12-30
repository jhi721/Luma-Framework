// Clamps what a SPIR-V module's pixel shader writes to its first target, or replaces it, for ClampCheck.py. No Vulkan call.
// Usage: ClampTest.exe <in.spv> <out.spv> <OutputClamp's number> <components> [<locations>], or "mask" <ReactiveMask's number>, "motion" <the positions' location>, or "storage" <the SpvImageFormats to remove, with commas> [0: without the format's range]. Exit code: 0 done, 2 nothing to clamp or replace, 1 a file's error.
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "Shaders/ShaderOutputClampSpirv.cpp"
#include "Shaders/ShaderSpirv.cpp"

int main(int argc, char** argv)
{
   if (argc != 5 && argc != 6)
      return 1;
   std::ifstream file(argv[1], std::ios::binary);
   const std::vector<char> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
   const std::span words(reinterpret_cast<const uint32_t*>(bytes.data()), bytes.size() / sizeof(uint32_t));
   using namespace Luma::Shaders::Patching;
   const std::string_view what = argv[3];
   const uint32_t number = uint32_t(atoi(argv[4])), last = argc == 6 ? uint32_t(atoi(argv[5])) : 1;
   if (what == "storage")
   {
      std::vector<uint32_t> formats;
      std::istringstream list(argv[4]);
      for (std::string format; std::getline(list, format, ',');)
         formats.push_back(uint32_t(atoi(format.c_str())));
      const auto patched = Luma::Shaders::Spirv::RemoveStorageFormats(words, formats, last != 0);
      if (!patched)
         return 1;
      if (patched->empty())
         return 2;
      std::ofstream(argv[2], std::ios::binary | std::ios::trunc).write(reinterpret_cast<const char*>(patched->data()), std::streamsize(patched->size() * sizeof(uint32_t)));
      return 0;
   }
   const auto clamped = what == "mask" ? WriteSpirvReactiveMask(words, ReactiveMask(number)) : what == "motion" ? WriteSpirvBlendedMotionVector(words, number)
                                                                                                                : ClampSpirvOutput0(words, OutputClamp(atoi(argv[3])), number, last);
   if (!clamped)
      return 2;
   std::ofstream out(argv[2], std::ios::binary | std::ios::trunc);
   out.write(reinterpret_cast<const char*>(clamped->data()), std::streamsize(clamped->size() * sizeof(uint32_t)));
   return out ? 0 : 1;
}
