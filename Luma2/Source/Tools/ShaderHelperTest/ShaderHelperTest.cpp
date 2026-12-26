// Shaders for 32 bit Vulkan games between two real processes, without a GPU: this client (Win32, as the games) with Core's compiler, cache and
// ShaderCompilerBridge.cpp, and the x64 Luma-Upscaler.exe next to it. The same source built for x64 compiles in process: both must write the
// same cache. Also DXVK's shader keys and the names of replacement files. "Run.cmd" builds and runs it. The exit code is the failure count.
//    ShaderHelperTest.exe [folder of DXVK .spv dumps ...]

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <Windows.h>
#include <tlhelp32.h>

#include "Log/Log.hpp"
#include "Notifications/NotificationsModule.hpp"
#include "Shaders/ShaderCache.hpp"
#include "Shaders/ShaderDxvkKey.hpp"
#include "Shaders/ShaderFiles.hpp"
#include "Shaders/ShaderSpirv.hpp"
#ifndef _WIN64
// Its timeouts and state are in its source
#include "Shaders/ShaderCompilerBridge.cpp"
#endif

namespace Compiler = Luma::Shaders::Compiler;
namespace Cache = Luma::Shaders::Cache;
namespace Files = Luma::Shaders::Files;
namespace DxvkKey = Luma::Shaders::DxvkKey;
using Defines = std::vector<Compiler::Define>;

// ---- Core's services ----

namespace {
int failures = 0;
std::atomic<int> notifications = 0;
std::mutex logged_mutex;
std::string logged;
std::filesystem::path root;
std::vector<std::filesystem::path> shader_roots;

#define CHECK(condition) Check(bool(condition), #condition, __LINE__)

void Check(bool condition, const char* text, int line)
{
   std::printf("%s %s (line %d)\n", condition ? "  ok  " : "FAILED", text, line);
   failures += condition ? 0 : 1;
}

std::filesystem::path GetExecutable()
{
   wchar_t path[MAX_PATH];
   GetModuleFileNameW(nullptr, path, MAX_PATH);
   return path;
}
} // namespace

void Luma::Log::Write(Level level, std::string_view message)
{
   std::printf("log %d: %.*s\n", int(level), int(message.size()), message.data());
   std::scoped_lock lock(logged_mutex);
   logged.append(message) += '\n';
}

namespace Luma::Notifications {
void Post(Kind, std::string message, Duration)
{
   std::printf("toast: %s\n", message.c_str());
   notifications++;
}

void Assert(std::string_view, std::string_view, const char*, int) {}
} // namespace Luma::Notifications

namespace Luma::System::Modules {
std::filesystem::path GetSelfDirectory() { return GetExecutable().parent_path(); }

std::filesystem::path GetSystemPath(std::wstring_view name)
{
   wchar_t path[MAX_PATH];
   GetSystemDirectoryW(path, MAX_PATH);
   return std::filesystem::path(path) / name;
}

HMODULE FindSystemModule(std::wstring_view) { return nullptr; }
} // namespace Luma::System::Modules

namespace Luma::System::Paths {
const std::filesystem::path& GetRoot() { return root; }

std::filesystem::path GetCache() { return root / "Cache"; }

std::filesystem::path GetShaderCache() { return root / "Shaders" / "Cache"; }

std::span<const std::filesystem::path> GetShaderRoots() { return shader_roots; }

std::filesystem::path Find(std::span<const std::filesystem::path> roots, const std::filesystem::path& relative)
{
   for (const std::filesystem::path& search_root : roots)
   {
      std::error_code error;
      std::filesystem::path path = search_root / relative;
      if (std::filesystem::exists(path, error))
         return path;
   }
   return {};
}
} // namespace Luma::System::Paths

// ---- Shaders ----

namespace {
struct Shader
{
   std::string file;
   std::string target;
   std::string entry = "main";
   Defines defines;
};

struct Result
{
   uint64_t key = 0;
   Luma::Shaders::Bytecode bytecode;
   std::string messages;
   bool failed = false;
   bool cached = false;
};

// Shaders.cpp's Compile
Result Build(const Shader& shader)
{
   Compiler::Preprocessed preprocessed = Compiler::Preprocess(shader_roots, shader.file, shader.defines, shader.target);
   if (preprocessed.failed)
      return {.messages = preprocessed.messages, .failed = true};
   Result result = {.key = Cache::GetKey(preprocessed.source_hash ? *preprocessed.source_hash : Cache::GetSourceHash(preprocessed.text), shader.target, shader.entry)};
   if (auto cached = Cache::ReadShader(result.key))
   {
      result.bytecode = std::move(*cached);
      result.cached = true;
      return result;
   }
   Compiler::Compiled compiled = Compiler::Compile(shader_roots, shader.file, shader.defines, shader.target, shader.entry, preprocessed.sources);
   result.bytecode = std::move(compiled.bytecode);
   result.messages = std::move(compiled.messages);
   result.failed = compiled.failed;
   if (!result.failed)
      Cache::WriteShader(result.key, result.bytecode);
   return result;
}

void WriteText(const std::filesystem::path& path, std::string_view text)
{
   std::filesystem::create_directories(path.parent_path());
   std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

std::vector<Shader> GetShaders()
{
   return {
      {.file = "Test_PS.hlsl", .target = "ps_6_0_spirv"},
      {.file = "Test_PS.hlsl", .target = "ps_6_0_spirv", .defines = {{"SCALE", "3.0"}}},
      {.file = "Test_PS.hlsl", .target = "ps_6_0_own_spirv", .entry = "other"},
      // Global's own, with their real includes
      {.file = "Core/Luma_Copy_PS.hlsl", .target = "ps_6_0_own_spirv", .defines = {{"_VULKAN", "1"}}},
      {.file = "Core/Luma_DrawColor_CS.hlsl", .target = "cs_6_0_own_spirv", .defines = {{"_VULKAN", "1"}, {"COLOR", "float4(1.0,0.0,1.0,1.0)"}}},
   };
}

constexpr std::string_view TEST_PS = "#include \"Shared/Test.hlsl\"\n"
                                     "float4 main(float4 position : SV_Position) : SV_Target { return GetColor(position); }\n"
                                     "float4 other(float4 position : SV_Position) : SV_Target { return GetColor(position).bgra; }\n";
constexpr std::string_view TEST_INCLUDE = "#ifndef SCALE\n#define SCALE 2.0\n#endif\n"
                                          "Texture2D<float4> source : register(t0);\n"
                                          "float4 GetColor(float4 position) { return source.Load(int3(position.xy, 0)) * SCALE; }\n";

void WriteShaders()
{
   std::filesystem::remove_all(root / "Shaders");
   std::filesystem::remove_all(root / "Game");
   std::filesystem::create_directories(root / "Game");
   WriteText(root / "Shaders" / "Test_PS.hlsl", TEST_PS);
   WriteText(root / "Shaders" / "Shared" / "Test.hlsl", TEST_INCLUDE);
}

// name -> contents
std::map<std::wstring, std::string> ReadCache()
{
   std::map<std::wstring, std::string> files;
   std::error_code error;
   for (const auto& entry : std::filesystem::directory_iterator(Luma::System::Paths::GetShaderCache(), error))
   {
      if (!entry.is_regular_file())
         continue;
      std::ifstream stream(entry.path(), std::ios::binary);
      files.emplace(entry.path().filename().wstring(), std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()));
   }
   return files;
}
} // namespace

#ifndef _WIN64
namespace {
std::vector<DWORD> FindHelpersOf(DWORD parent)
{
   const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
   PROCESSENTRY32W entry = {.dwSize = sizeof(entry)};
   std::vector<DWORD> found;
   for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry))
   {
      if (entry.th32ParentProcessID == parent && _wcsicmp(entry.szExeFile, L"Luma-Upscaler.exe") == 0)
         found.push_back(entry.th32ProcessID);
   }
   CloseHandle(snapshot);
   return found;
}

// For what comes at some point, however busy the PC is
constexpr DWORD PATIENCE = 60000;

template <typename Condition>
bool WaitFor(Condition condition)
{
   const ULONGLONG start = GetTickCount64();
   while (!condition())
   {
      if (GetTickCount64() - start > PATIENCE)
         return false;
      Sleep(5);
   }
   return true;
}

const std::filesystem::path HELPER = GetExecutable().parent_path() / L"Luma-Upscaler.exe";
const std::filesystem::path AWAY = GetExecutable().parent_path() / L"Luma-Upscaler.away.exe";

// The real helper is out of the way while one lives
struct Without
{
   Without() { std::filesystem::rename(HELPER, AWAY); }

   ~Without()
   {
      std::error_code error;
      for (int i = 0; i < 200 && std::filesystem::exists(HELPER) && !std::filesystem::remove(HELPER, error); i++)
         Sleep(10); // The fake's process may still be going away
      std::filesystem::rename(AWAY, HELPER);
   }
};

struct Fake : Without
{
   explicit Fake(const wchar_t* mode)
   {
      SetEnvironmentVariableW(L"LUMA_FAKE_HELPER", mode);
      std::filesystem::copy_file(GetExecutable().parent_path() / L"FakeHelper.exe", HELPER);
   }
};

HANDLE StartGame(const wchar_t* argument, DWORD& id)
{
   std::wstring arguments = std::format(L"\"{}\" {}", GetExecutable().native(), argument);
   STARTUPINFOW startup = {.cb = sizeof(startup)};
   PROCESS_INFORMATION game = {};
   if (!CreateProcessW(nullptr, arguments.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &game))
      return nullptr;
   CloseHandle(game.hThread);
   id = game.dwProcessId;
   return game.hProcess;
}

// Takes DXC some seconds
Shader GetSlowShader(int variant)
{
   return {.file = "Slow_CS.hlsl", .target = "cs_6_0_spirv", .defines = {{"VARIANT", std::to_string(variant)}}};
}

void TestCompile()
{
   std::printf("Compile\n");
   ULONGLONG start = GetTickCount64();
   const Compiler::Bridge::Batch batch;
   std::set<uint64_t> keys;
   for (const Shader& shader : GetShaders())
   {
      const Result result = Build(shader);
      std::printf("       %s, %llu ms since the start\n", shader.file.c_str(), GetTickCount64() - start);
      if (result.failed)
         std::printf("       %s: %s\n", shader.file.c_str(), result.messages.c_str());
      const auto module = Luma::Shaders::Spirv::Reflect(result.bytecode);
      CHECK(!result.failed && !result.cached && module && module->entry_point == shader.entry);
      keys.insert(result.key);
   }
   CHECK(keys.size() == GetShaders().size());
   CHECK(Compiler::Bridge::state.starts == 1); // One for the batch
   for (const Shader& shader : GetShaders())
      CHECK(Build(shader).cached);

   std::printf("Errors\n");
   WriteText(root / "Shaders" / "Broken_PS.hlsl", "#include \"Shared/Test.hlsl\"\nfloat4 main() : SV_Target { return missing; }\n");
   const Result broken = Build({.file = "Broken_PS.hlsl", .target = "ps_6_0_spirv"});
   CHECK(broken.failed && broken.messages.contains("Broken_PS.hlsl:2:") && broken.messages.contains("missing"));
   WriteText(root / "Shaders" / "NoInclude_PS.hlsl", "#include \"Shared/None.hlsl\"\nfloat4 main() : SV_Target { return 0; }\n");
   const Result no_include = Build({.file = "NoInclude_PS.hlsl", .target = "ps_6_0_spirv"});
   CHECK(no_include.failed && no_include.messages.contains("Shared/None.hlsl"));
   CHECK(Build({.file = "None_PS.hlsl", .target = "ps_6_0_spirv"}).failed);
   CHECK(!Build(GetShaders()[0]).failed); // The helper is fine
}

void TestCache()
{
   std::printf("Warm cache, no helper\n");
   const Shader shader = GetShaders()[0];
   const std::filesystem::path include = root / "Shaders" / "Shared" / "Test.hlsl";
   const uint64_t key = Build(shader).key;
   CHECK(WaitFor([] { return FindHelpersOf(GetCurrentProcessId()).empty(); })); // Gone with its batch
   {
      const Without without;
      notifications = 0;
      for (const Shader& cached : GetShaders())
         CHECK(Build(cached).cached);
      const auto found = Compiler::Bridge::FindPreprocessed(shader_roots, shader.file, shader.defines, shader.target);
      CHECK(found && found->sources.size() == 2 && found->sources[1].text == TEST_INCLUDE);
      CHECK(notifications == 0);

      std::printf("Missing helper\n");
      const Compiler::Bridge::Batch batch;
      int messages = 0;
      for (int i = 0; i < 20; i++)
         messages += Build({.file = "Test_PS.hlsl", .target = "ps_6_0_spirv", .defines = {{"SCALE", std::to_string(i)}}}).messages.contains("is missing");
      CHECK(messages == 20);
      CHECK(notifications == 1);
      CHECK(Compiler::Bridge::state.starts == 1);
   }

   std::printf("Changed include\n");
   WriteText(include, std::string(TEST_INCLUDE) + "// The same code\nstatic const float unused = 1.0;\n");
   CHECK(!Compiler::Bridge::FindPreprocessed(shader_roots, shader.file, shader.defines, shader.target));
   const Result changed = Build(shader);
   CHECK(!changed.failed && !changed.cached && changed.key != key);
   WriteText(include, TEST_INCLUDE);
   const Result restored = Build(shader);
   CHECK(restored.cached && restored.key == key);
   // A file of the game's folder replaces Global's
   CHECK(Compiler::Bridge::FindPreprocessed(shader_roots, shader.file, shader.defines, shader.target));
   WriteText(root / "Game" / "Shared" / "Test.hlsl", "float4 GetColor(float4 position) { return position; }\n");
   const Result overridden = Build(shader);
   CHECK(!overridden.failed && !overridden.cached && overridden.key != key);
   std::filesystem::remove(root / "Game" / "Shared" / "Test.hlsl");
   CHECK(Build(shader).key == key);
   std::filesystem::rename(include, include.native() + L".away");
   CHECK(Build(shader).failed);
   std::filesystem::rename(include.native() + L".away", include);
   CHECK(Build(shader).key == key);
}

void TestBadHelpers()
{
   const auto build = [](int seed) { return Build({.file = "Test_PS.hlsl", .target = "ps_6_0_spirv", .defines = {{"SCALE", std::format("{}.5", seed)}}}); };
   using Compiler::Bridge::request_timeout, Compiler::Bridge::start_timeout, Compiler::Bridge::MAX_STARTS;
   // `starts`: how many the batch asked for before it gave up. `given_up`: how many of its helpers it closed after a request's timeout.
   const auto expect = [&](const wchar_t* mode, const char* text, uint32_t starts, size_t given_up, int line) {
      std::printf("Helper: %ls\n", mode);
      const Fake fake(mode);
      const Compiler::Bridge::Batch batch;
      notifications = 0;
      logged.clear();
      Result last;
      for (int i = 0; i < 4; i++)
         last = build(i);
      Check(last.failed && last.messages.contains(text), text, line);
      Check(notifications == 1, "one notification", line);
      Check(Compiler::Bridge::state.starts == starts, "the counted starts", line);
      size_t closed = 0;
      for (size_t at = 0; (at = logged.find("doesn't answer for", at)) != std::string::npos; at++)
         closed++;
      Check(closed == given_up, "the counted timeouts", line);
   };
   expect(L"old", "of another Luma version", 1, 0, __LINE__);
   expect(L"broken", "stopped at once (exit code 0x7)", 1, 0, __LINE__);
   expect(L"crash", "stopped while it compiled shaders", MAX_STARTS + 1, 0, __LINE__);
   expect(L"garbage", "stopped while it compiled shaders", MAX_STARTS + 1, 0, __LINE__);
   // Those two end by themselves after 20 s, which reads differently from being given up
   const DWORD timeouts[] = {std::exchange(start_timeout, 300), std::exchange(request_timeout, 300)};
   expect(L"silent", "didn't answer", 1, 0, __LINE__);
   start_timeout = timeouts[0];
   expect(L"hang", "stopped while it compiled shaders", MAX_STARTS + 1, MAX_STARTS, __LINE__);
   request_timeout = timeouts[1];

   std::printf("Helper: another version\n");
   DWORD code = 0;
   std::wstring arguments = std::format(L"\"{}\" {} {} {} 0 pipe", HELPER.native(), Compiler::Bridge::HELPER_ARGUMENT, Compiler::Bridge::VERSION + 1, GetCurrentProcessId());
   STARTUPINFOW startup = {.cb = sizeof(startup)};
   PROCESS_INFORMATION info = {};
   if (CreateProcessW(HELPER.c_str(), arguments.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &info))
   {
      WaitForSingleObject(info.hProcess, PATIENCE);
      GetExitCodeProcess(info.hProcess, &code);
      CloseHandle(info.hThread);
      CloseHandle(info.hProcess);
   }
   CHECK(code == Compiler::Bridge::EXIT_OTHER_VERSION);
   CHECK(Compiler::Bridge::DescribeExit(code).contains("of another Luma version"));
   CHECK(!build(100).failed); // A new batch starts over
}

void TestLostHelper()
{
   std::printf("Helper killed during a compile\n");
   std::string slow = "RWTexture2D<float4> target : register(u0);\n[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)\n{\n   float4 value = id.xyxy + VARIANT;\n";
   for (int i = 0; i < 2000; i++)
      slow += std::format("   value = sin(value.yzwx * {}.25) + value * value.wzyx;\n", i);
   WriteText(root / "Shaders" / "Slow_CS.hlsl", slow + "   target[id.xy] = value;\n}\n");
   const Compiler::Bridge::Batch batch;
   notifications = 0;
   std::vector<Result> results(4);
   std::atomic<int> done = 0;
   std::vector<std::jthread> threads;
   for (size_t i = 0; i < results.size(); i++)
      threads.emplace_back([&, i] {
         results[i] = Build(GetSlowShader(int(i)));
         done++;
      });
   const auto first = Compiler::Bridge::GetHelper(); // Past the start: it takes requests
   CHECK(first);
   if (!first)
      return;
   const HANDLE process = (*first)->process.Get();
   const auto get_cpu_time = [&] {
      FILETIME created, exited;
      ULARGE_INTEGER kernel, user;
      GetProcessTimes(process, &created, &exited, reinterpret_cast<FILETIME*>(&kernel), reinterpret_cast<FILETIME*>(&user));
      return kernel.QuadPart + user.QuadPart;
   };
   const ULONGLONG idle_time = get_cpu_time();
   CHECK(WaitFor([&] { return get_cpu_time() - idle_time > 1'500'000; })); // 150 ms of work: it compiles
   CHECK(done == 0); // Otherwise the shader is too fast to test anything
   CHECK(TerminateProcess(process, 5));
   threads.clear();
   CHECK(std::ranges::none_of(results, &Result::failed));
   CHECK(notifications == 0);
   const auto second = Compiler::Bridge::GetHelper();
   CHECK(second && *second != *first && Compiler::Bridge::state.starts == 2);
}

void TestManyThreads()
{
   std::printf("More threads than pipes\n");
   const Compiler::Bridge::Batch batch;
   std::atomic<int> failed = 0;
   {
      std::vector<std::jthread> threads;
      for (int i = 0; i < 64; i++)
         threads.emplace_back([&, i] { failed += Build({.file = "Test_PS.hlsl", .target = "ps_6_0_spirv", .defines = {{"SCALE", std::format("{}.75", i)}}}).failed; });
   }
   CHECK(failed == 0);
}

void TestGames()
{
   std::printf("Two games at once\n");
   DWORD ids[2] = {};
   const HANDLE games[] = {StartGame(L"game", ids[0]), StartGame(L"game", ids[1])};
   for (const HANDLE game : games)
   {
      DWORD code = 1;
      CHECK(game && WaitForSingleObject(game, 60000) == WAIT_OBJECT_0 && GetExitCodeProcess(game, &code) && code == 0);
   }

   std::printf("Dead game\n");
   DWORD id = 0;
   const HANDLE game = StartGame(L"dead", id);
   DWORD helper = 0;
   WaitFor([&] {
      const std::vector<DWORD> helpers = FindHelpersOf(id);
      helper = helpers.empty() ? 0 : helpers.front();
      return helper != 0;
   });
   const HANDLE process = helper ? OpenProcess(SYNCHRONIZE, FALSE, helper) : nullptr;
   TerminateProcess(game, 1);
   CHECK(process && WaitForSingleObject(process, PATIENCE) == WAIT_OBJECT_0);
}

int RunGame()
{
   const Compiler::Bridge::Batch batch;
   int failed = 0;
   for (int i = 0; i < 20; i++)
      failed += Build({.file = "Test_PS.hlsl", .target = "ps_6_0_spirv", .defines = {{"SCALE", std::format("{}.125", i)}}}).failed;
   return failed;
}

void TestProtocol()
{
   std::printf("Protocol\n");
   using namespace Compiler::Bridge;
   const Request request = {.operation = Operation::Compile, .roots = {L"C:\\\u0416"}, .file = "a.hlsl", .defines = {{"A", "1"}, {"B", ""}}, .target = "ps_6_0_spirv", .entry = "main", .sources = {{L"C:\\\u0416\\a.hlsl", std::string("a\0b", 3)}}};
   const std::string message = ToMessage(request);
   const auto read = FromMessage<Request>(message);
   CHECK(read && read->operation == request.operation && read->roots == request.roots && read->defines == request.defines && read->entry == "main" && read->sources[0].text == request.sources[0].text &&
      read->sources[0].path == request.sources[0].path);
   int accepted = 0;
   for (size_t size = 0; size < message.size(); size++)
      accepted += FromMessage<Request>(std::string_view(message).substr(0, size)).has_value();
   CHECK(accepted == 0);
   CHECK(!FromMessage<Request>(message + "x"));
   CHECK(!FromMessage<Reply>(std::string(64, '\xFF')));
}
} // namespace
#endif

// ---- DXVK ----

namespace {
using Words = std::vector<uint32_t>;

void AddText(Words& words, uint32_t op, std::initializer_list<uint32_t> operands, std::string_view text)
{
   std::vector<uint32_t> characters(text.size() / 4 + 1);
   std::memcpy(characters.data(), text.data(), text.size());
   words.push_back(uint32_t(1 + operands.size() + characters.size()) << 16 | op);
   words.insert(words.end(), operands);
   words.insert(words.end(), characters.begin(), characters.end());
}

std::string_view FindKey(const Words& words)
{
   return DxvkKey::Find({reinterpret_cast<const uint8_t*>(words.data()), words.size() * sizeof(uint32_t)});
}

void TestDxvk(std::span<const std::filesystem::path> dumps)
{
   constexpr std::string_view NEW_KEY = "fs.c8460938b673e68bdc420afd1905ea8f", OLD_KEY = "FS_13b19511031ffb87bf475bcfe44e7d96ce34d3a9",
                              FIXED_KEY = "FF_FS_2e8fc7bdc00f8d96d6a8adfb3aa880d4b6bc559e";
   std::printf("DXVK's keys\n");
   const auto make = [](std::string_view text, uint32_t source_file) {
      Words words = {0x07230203, 0x00010600, 0, 10, 0};
      AddText(words, 7, {2}, text);
      words.insert(words.end(), {4u << 16 | 3, 0, 0, source_file});
      return words;
   };
   const Words with_new = make(NEW_KEY, 2);
   CHECK(FindKey(with_new) == NEW_KEY);
   CHECK(FindKey(make(OLD_KEY, 2)) == OLD_KEY);
   CHECK(FindKey(make(FIXED_KEY, 2)) == FIXED_KEY);
   CHECK(FindKey(make(NEW_KEY, 3)).empty()); // Another string is the source
   CHECK(FindKey(make("C:/game/tonemap.frag", 2)).empty());
   CHECK(FindKey(make(std::string(NEW_KEY) + "0", 2)).empty());
   CHECK(FindKey(make(NEW_KEY.substr(0, 34), 2)).empty());
   int read = 0;
   for (size_t size = 0; size < with_new.size(); size++)
      read += !FindKey(Words(with_new.begin(), with_new.begin() + size)).empty();
   CHECK(read == 0); // Cut short
   CHECK(DxvkKey::Match("tcs.c8460938b673e68bdc420afd1905ea8f.hs_5_0") == 36);

   std::printf("Replacement files\n");
   const auto one = Files::Parse(std::format("Tonemap_{}.ps_5_0.hlsl", NEW_KEY), {});
   CHECK(one && one->kind == Files::Kind::Replacement && one->target == "ps_5_0" && one->label == "Tonemap" && one->hashes.size() == 1 && one->hashes[0].value == DxvkKey::GetHash(NEW_KEY) &&
      one->hashes[0].text == "fs_c8460938b673e68bdc420afd1905ea8f");
   const auto several = Files::Parse(std::format("Tone_map_{}_{}_0x12ABCDEF.ps_5_0.hlsl", OLD_KEY, NEW_KEY), {});
   CHECK(several && several->label == "Tone_map" && several->hashes.size() == 3 && several->hashes[0].text == OLD_KEY && several->hashes[1].value == DxvkKey::GetHash(NEW_KEY) &&
      several->hashes[2].value == 0x12ABCDEF);
   const auto fixed = Files::Parse(std::format("Sky_{}_{}.ps_5_0.hlsl", FIXED_KEY, NEW_KEY), {});
   CHECK(fixed && fixed->hashes.size() == 2 && fixed->hashes[0].text == FIXED_KEY);
   const uint32_t redirected[] = {0x11111111, 0x22222222};
   const Files::Redirect redirect = {"Output_HDR", redirected};
   const auto plain = Files::Parse("Output_HDR_0x########.ps_5_0.hlsl", {&redirect, 1});
   CHECK(plain && plain->label == "Output_HDR" && plain->hashes.size() == 2);
   CHECK(!Files::Parse("Tonemap_fs.c8460938.ps_5_0.hlsl", {}));

   for (const std::filesystem::path& folder : dumps)
   {
      std::set<std::string> keys;
      int files = 0, found = 0;
      for (const auto& entry : std::filesystem::directory_iterator(folder))
      {
         if (entry.path().extension() != ".spv")
            continue;
         std::ifstream stream(entry.path(), std::ios::binary);
         const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
         const std::string_view key = DxvkKey::Find(bytes);
         files++;
         found += !key.empty();
         if (!key.empty())
            keys.emplace(key);
      }
      std::printf("       %s: %d of %d shaders have a key, %zu keys\n", folder.string().c_str(), found, files, keys.size());
      CHECK(!keys.empty());
   }
}
} // namespace

int main(int argc, char** argv)
{
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   const std::string_view mode = argc > 1 ? argv[1] : "";
   root = GetExecutable().parent_path() / "Luma";
   shader_roots = {root / "Game", root / "Shaders", std::filesystem::path(LUMA_GLOBAL_SHADERS)};
#ifdef _WIN64
   // The in-process compiler's cache, for the 32 bit build to compare with
   (void)mode;
   WriteShaders();
   for (const Shader& shader : GetShaders())
      failures += Build(shader).failed;
   std::filesystem::remove_all(root / "Native");
   std::filesystem::rename(root / "Shaders" / "Cache", root / "Native");
   std::printf("%zu shaders from the 64 bit build\n", GetShaders().size());
   (void)&TestDxvk;
   return failures;
#else
   if (mode == "game")
      return RunGame();
   if (mode == "dead")
   {
      const Compiler::Bridge::Batch batch;
      Build(GetSlowShader(1000));
      Sleep(30000);
      return 0;
   }
   Compiler::Bridge::request_timeout = 10 * PATIENCE; // The slow shaders beside other programs
   WriteShaders();
   TestProtocol();
   TestCompile();
   std::printf("The 64 bit build's cache\n");
   const auto cache = ReadCache();
   std::map<std::wstring, std::string> native;
   for (const auto& entry : std::filesystem::directory_iterator(root / "Native"))
   {
      if (!entry.is_regular_file())
         continue;
      std::ifstream stream(entry.path(), std::ios::binary);
      native.emplace(entry.path().filename().wstring(), std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()));
   }
   CHECK(!native.empty() && cache == native); // Keys and bytecode
   TestCache();
   TestBadHelpers();
   TestLostHelper();
   TestManyThreads();
   TestGames();
   std::vector<std::filesystem::path> dumps(argv + 1, argv + argc);
   TestDxvk(dumps);
   std::printf(failures ? "%d failed\n" : "All passed\n", failures);
   return failures;
#endif
}
