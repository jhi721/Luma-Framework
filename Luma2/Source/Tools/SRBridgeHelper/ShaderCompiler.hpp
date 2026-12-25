#pragma once

#include <Windows.h>

// The x64 side of Shaders/ShaderCompilerProtocol.hpp. Returns the process' exit code once the game is gone.
int RunShaderCompiler(HANDLE parent, DWORD parent_id, HANDLE ready, const wchar_t* pipe_name);
