#pragma once

#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Shaders/ShaderCompiler.hpp"

// The game's side of ShaderCompilerProtocol.hpp, in 32 bit builds only. Worker threads: a request waits for the helper.
namespace Luma::Shaders::Compiler::Bridge {
// While one lives, the helper started for the first request serves the next ones too. It ends with the last one: the game keeps no process that
// has nothing to do. Failures to start it are remembered as long.
class Batch
{
public:
   Batch();
   ~Batch();
   Batch(const Batch&) = delete;
   Batch& operator=(const Batch&) = delete;
};

// Any thread, without the helper: Preprocess' result if the cache has it for these files. A file added, removed or changed since misses.
std::optional<Preprocessed> FindPreprocessed(std::span<const std::filesystem::path> roots, std::string_view file, std::span<const Define> defines, std::string_view target);

// As Compiler::Preprocess, without the text: `source_hash` stands for it
Preprocessed Preprocess(std::span<const std::filesystem::path> roots, std::string_view file, std::span<const Define> defines, std::string_view target);
Compiled Compile(std::span<const std::filesystem::path> roots, std::string_view file, std::span<const Define> defines, std::string_view target, std::string_view entry,
   std::vector<SourceFile>& sources);
} // namespace Luma::Shaders::Compiler::Bridge
