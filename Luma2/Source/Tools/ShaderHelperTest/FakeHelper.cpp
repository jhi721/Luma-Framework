// A Luma-Upscaler.exe that misbehaves, for ShaderHelperTest.cpp: LUMA_FAKE_HELPER says how

#include <cstdlib>
#include <string>
#include <string_view>

#include <Windows.h>

int wmain(int argc, wchar_t** argv)
{
   const wchar_t* set = _wgetenv(L"LUMA_FAKE_HELPER");
   const std::wstring_view mode = set ? set : L"";
   if (mode == L"old") // From before the protocol: it knows no such argument
      return 1;
   if (mode == L"broken")
      return 7;
   if (mode == L"silent" || argc < 6)
   {
      Sleep(20000);
      return 0;
   }
   const HANDLE game = OpenProcess(PROCESS_DUP_HANDLE, FALSE, wcstoul(argv[3], nullptr, 10));
   HANDLE ready = nullptr;
   DuplicateHandle(game, reinterpret_cast<HANDLE>(wcstoull(argv[4], nullptr, 10)), GetCurrentProcess(), &ready, 0, FALSE, DUPLICATE_SAME_ACCESS);
   const HANDLE pipe = CreateNamedPipeW(argv[5], PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_WAIT, 1, 65536, 65536, 0, nullptr);
   SetEvent(ready);
   ConnectNamedPipe(pipe, nullptr);
   if (mode == L"crash")
      return 9;
   if (mode == L"garbage")
   {
      const std::string reply(68, '\xEE');
      const unsigned size = 64;
      DWORD done = 0;
      WriteFile(pipe, &size, sizeof(size), &done, nullptr);
      WriteFile(pipe, reply.data(), 64, &done, nullptr);
      FlushFileBuffers(pipe);
      return 0;
   }
   Sleep(20000); // "hang"
   return 0;
}
