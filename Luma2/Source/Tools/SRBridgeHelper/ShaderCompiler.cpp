#include "ShaderCompiler.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <wrl/wrappers/corewrappers.h>

#include "Shaders/ShaderCache.hpp"
#include "Shaders/ShaderCompiler.hpp"
#include "Shaders/ShaderCompilerProtocol.hpp"

namespace {
namespace Compiler = Luma::Shaders::Compiler;
using namespace Compiler::Bridge;
using Pipe = Microsoft::WRL::Wrappers::FileHandle;

bool ReadAll(HANDLE pipe, void* data, size_t size)
{
   for (DWORD read = 0; size != 0; size -= read, data = static_cast<char*>(data) + read)
   {
      if (!ReadFile(pipe, data, DWORD(size), &read, nullptr) || read == 0)
         return false;
   }
   return true;
}

bool WriteAll(HANDLE pipe, const void* data, size_t size)
{
   for (DWORD written = 0; size != 0; size -= written, data = static_cast<const char*>(data) + written)
   {
      if (!WriteFile(pipe, data, DWORD(size), &written, nullptr))
         return false;
   }
   return true;
}

Reply Handle(Request request)
{
   if (!Compiler::IsSpirvTarget(request.target))
      return {.messages = "not a SPIR-V target", .failed = true};
   if (request.operation == Operation::Compile)
   {
      const size_t known = request.sources.size();
      Compiler::Compiled compiled = Compiler::Compile(request.roots, request.file, request.defines, request.target, request.entry, request.sources);
      request.sources.erase(request.sources.begin(), request.sources.begin() + known);
      return {.messages = std::move(compiled.messages), .failed = compiled.failed, .sources = std::move(request.sources), .bytecode = std::move(compiled.bytecode)};
   }
   Compiler::Preprocessed preprocessed = Compiler::Preprocess(request.roots, request.file, request.defines, request.target);
   return {
      .messages = std::move(preprocessed.messages),
      .failed = preprocessed.failed,
      .sources = std::move(preprocessed.sources),
      .source_hash = Luma::Shaders::Cache::GetSourceHash(preprocessed.text),
      .lookups = std::move(preprocessed.lookups),
   };
}

void Serve(HANDLE pipe, DWORD parent_id)
{
   ULONG client = 0;
   uint32_t size = 0;
   if (!GetNamedPipeClientProcessId(pipe, &client) || client != parent_id || !ReadAll(pipe, &size, sizeof(size)) || size > MAX_MESSAGE_SIZE)
      return;
   std::string message(size, '\0');
   if (!ReadAll(pipe, message.data(), message.size()))
      return;
   std::optional<Request> request = FromMessage<Request>(message);
   if (!request)
      return;
   const std::string reply = ToMessage(Handle(std::move(*request)));
   const uint32_t reply_size = uint32_t(reply.size());
   if (WriteAll(pipe, &reply_size, sizeof(reply_size)) && WriteAll(pipe, reply.data(), reply.size()))
      FlushFileBuffers(pipe); // Disconnecting drops what the game hasn't read yet
}
} // namespace

int RunShaderCompiler(HANDLE parent, DWORD parent_id, HANDLE ready, const wchar_t* pipe_name)
{
   constexpr DWORD BUFFER_SIZE = 64 << 10;
   const uint32_t count = std::clamp(std::thread::hardware_concurrency(), 2u, 32u);
   std::vector<Pipe> pipes;
   for (uint32_t i = 0; i < count; i++)
   {
      pipes.emplace_back(CreateNamedPipeW(pipe_name, PIPE_ACCESS_DUPLEX | (i == 0 ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0), PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
         count, BUFFER_SIZE, BUFFER_SIZE, 0, nullptr));
      if (!pipes.back().IsValid())
         return int(GetLastError());
   }
   for (Pipe& pipe : pipes)
   {
      std::thread([handle = pipe.Get(), parent_id] {
         while (true)
         {
            if (ConnectNamedPipe(handle, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED)
               Serve(handle, parent_id);
            DisconnectNamedPipe(handle);
         }
      }).detach();
   }
   SetEvent(ready);
   WaitForSingleObject(parent, INFINITE);
   ExitProcess(0); // Not after the pipes' threads: they never end
}
