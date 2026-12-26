#pragma once

#include <concepts>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Shaders/ShaderCompiler.hpp"

// SPIR-V for 32 bit games: there's no 32 bit DXC that writes it, so the x64 helper (Luma-Upscaler.exe) runs Compiler::Preprocess and Compile for
// them. It runs as "Luma-Upscaler.exe compile-shaders <VERSION> <process id> <ready event> <pipe>", the event being a handle of the game's
// process, and sets the event once the pipe takes requests. A connection is one request and its reply, each a uint32 size and that many bytes.
namespace Luma::Shaders::Compiler::Bridge {
inline constexpr const wchar_t* HELPER_NAME = L"Luma-Upscaler.exe";
inline constexpr const wchar_t* HELPER_ARGUMENT = L"compile-shaders";
// Bump when the protocol, or what the compiler makes of a request, changes
inline constexpr uint32_t VERSION = 1;
// The helper's exit code when it is started with another VERSION. A Luma-Upscaler.exe from before this protocol returns 1.
inline constexpr uint32_t EXIT_OTHER_VERSION = 1306; // ERROR_REVISION_MISMATCH
inline constexpr uint32_t EXIT_UNKNOWN_ARGUMENTS = 1;
inline constexpr uint32_t MAX_MESSAGE_SIZE = 256u << 20;

enum class Operation : uint8_t
{
   Preprocess,
   Compile,
};

struct Request
{
   Operation operation = Operation::Preprocess;
   std::vector<std::filesystem::path> roots;
   std::string file;
   std::vector<Define> defines;
   std::string target;
   // Compile's
   std::string entry;
   std::vector<SourceFile> sources;
};

struct Reply
{
   std::string messages;
   bool failed = false;
   std::vector<SourceFile> sources; // Compile's: only the ones the request didn't have
   // Preprocess'
   uint64_t source_hash = 0;
   std::vector<std::string> lookups;
   // Compile's
   Bytecode bytecode;
};

// Reads and writes the same fields: `Archive` is a Writer or a Reader
struct Writer
{
   std::string data;

   void Bytes(const void* bytes, size_t size)
   {
      const uint32_t stored = uint32_t(size);
      data.append(reinterpret_cast<const char*>(&stored), sizeof(stored));
      data.append(static_cast<const char*>(bytes), size);
   }

   template <typename T>
      requires(std::integral<T> || std::is_enum_v<T>)
   void Field(const T& value)
   {
      data.append(reinterpret_cast<const char*>(&value), sizeof(value));
   }

   void Field(const std::string& text) { Bytes(text.data(), text.size()); }

   void Field(const Bytecode& bytes) { Bytes(bytes.data(), bytes.size()); }

   void Field(const std::filesystem::path& path) { Bytes(path.native().data(), path.native().size() * sizeof(wchar_t)); }

   template <typename T, typename Function>
   void List(const std::vector<T>& list, Function&& function)
   {
      Field(uint32_t(list.size()));
      for (const T& item : list)
         function(item);
   }
};

// `ok` is false once the data was cut short or broken
struct Reader
{
   std::string_view data;
   bool ok = true;

   std::string_view Take(size_t size)
   {
      ok = ok && size <= data.size();
      const std::string_view taken = data.substr(0, ok ? size : 0);
      data.remove_prefix(taken.size());
      return taken;
   }

   std::string_view Bytes()
   {
      uint32_t size = 0;
      Field(size);
      return Take(size);
   }

   template <typename T>
      requires(std::integral<T> || std::is_enum_v<T>)
   void Field(T& value)
   {
      if (const std::string_view bytes = Take(sizeof(value)); ok)
         std::memcpy(&value, bytes.data(), sizeof(value));
   }

   void Field(std::string& text) { text = Bytes(); }

   void Field(Bytecode& bytes)
   {
      const std::string_view taken = Bytes();
      bytes.assign(taken.begin(), taken.end());
   }

   void Field(std::filesystem::path& path)
   {
      const std::string_view taken = Bytes();
      std::wstring text(taken.size() / sizeof(wchar_t), L'\0');
      std::memcpy(text.data(), taken.data(), text.size() * sizeof(wchar_t));
      path = std::move(text);
   }

   template <typename T, typename Function>
   void List(std::vector<T>& list, Function&& function)
   {
      uint32_t count = 0;
      Field(count);
      // Grows with the data that is there, whatever the count says
      for (uint32_t i = 0; ok && i < count; i++)
         function(list.emplace_back());
   }
};

template <typename Archive, typename Sources>
void SerializeSources(Archive& archive, Sources& sources)
{
   archive.List(sources, [&](auto& source) {
      archive.Field(source.path);
      archive.Field(source.text);
      // The clock's ticks are 100 ns since 1601 in both processes
      int64_t time = source.write_time.time_since_epoch().count();
      archive.Field(time);
      if constexpr (std::is_same_v<Archive, Reader>)
         source.write_time = std::filesystem::file_time_type(std::filesystem::file_time_type::duration(time));
   });
}

template <typename Archive, typename T>
   requires(std::is_same_v<std::remove_const_t<T>, Request>)
void Serialize(Archive& archive, T& request)
{
   archive.Field(request.operation);
   archive.List(request.roots, [&](auto& root) { archive.Field(root); });
   archive.Field(request.file);
   archive.List(request.defines, [&](auto& define) {
      archive.Field(define.name);
      archive.Field(define.value);
   });
   archive.Field(request.target);
   archive.Field(request.entry);
   SerializeSources(archive, request.sources);
}

template <typename Archive, typename T>
   requires(std::is_same_v<std::remove_const_t<T>, Reply>)
void Serialize(Archive& archive, T& reply)
{
   archive.Field(reply.messages);
   archive.Field(reply.failed);
   SerializeSources(archive, reply.sources);
   archive.Field(reply.source_hash);
   archive.List(reply.lookups, [&](auto& lookup) { archive.Field(lookup); });
   archive.Field(reply.bytecode);
}

template <typename T>
std::string ToMessage(const T& value)
{
   Writer writer;
   Serialize(writer, value);
   return std::move(writer.data);
}

template <typename T>
std::optional<T> FromMessage(std::string_view message)
{
   Reader reader{.data = message};
   T value;
   Serialize(reader, value);
   return reader.ok && reader.data.empty() ? std::optional(std::move(value)) : std::nullopt;
}
} // namespace Luma::Shaders::Compiler::Bridge
