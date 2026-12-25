@echo off
rem Builds the test for Win32 and x64 in %TEMP% and runs both as the game, each with a D3D11 and a D3D12 helper in x64. On the NVIDIA gpu, or the one of
rem LUMA_TEST_GPU=amd. Run it through VulkanCaptureTest\GpuLock.py: python GpuLock.py cmd /c Run.cmd. VULKAN_SDK has the validation layer, for x64 only.
rem Exit code: the runs that failed.
setlocal enabledelayedexpansion
set FAILED=0
set SOURCE=%~dp0
set OUT=%TEMP%\LumaVulkanInteropTest
if not defined LUMA_TEST_GPU set LUMA_TEST_GPU=nvidia
if not defined VULKAN_SDK (echo Set VULKAN_SDK & exit /b 1)
set VK_LAYER_PATH=%VULKAN_SDK%\Bin
set VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set VS=%%i
call :build x64 || exit /b 1
call :build x86 || exit /b 1
for %%a in (x86 x64) do for %%d in (11 12) do (
   "%OUT%\%%a\VulkanInteropTest.exe" "%OUT%\x64\VulkanInteropTest.exe" %%d %LUMA_TEST_GPU%
   if not !errorlevel!==0 set /a FAILED+=1
)
if %FAILED%==0 (echo All passed) else (echo %FAILED% failed)
exit /b %FAILED%

:build
setlocal
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" %1 >nul 2>&1
if not exist "%OUT%\%1" mkdir "%OUT%\%1"
pushd "%OUT%\%1"
cl /nologo /std:c++latest /EHsc /O2 /MD /W4 /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN /DDEVELOPMENT=1 /DTEST=0 /I "%SOURCE%..\VulkanCaptureTest" ^
 /I "%SOURCE%..\..\Core" /external:W0 /external:I "%SOURCE%..\..\..\External\Vulkan" "%SOURCE%VulkanInteropTest.cpp" "%SOURCE%..\..\Core\Resources\Vulkan\VulkanImports.cpp" /Fe:VulkanInteropTest.exe /link d3d11.lib d3d12.lib dxgi.lib user32.lib > build.log
set BUILT=%errorlevel%
if not %BUILT%==0 type build.log
popd
exit /b %BUILT%
