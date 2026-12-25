@echo off
rem Builds the test in %TEMP% and runs it on both gpus: Luma's dev MCP must see the frames of a Vulkan 1.0 app
rem the way DOOM (2016) makes them, and of a 1.3 one.
rem Needs the x64 Development build of "DOOM 2016", the Vulkan SDK (VULKAN_SDK: dxc with SPIR-V and the validation layer) and Python with numpy.
rem With DXVK set to the folder of a DXVK release (3.2.1 was tested), a D3D11 app runs on it too, in each way DXVK has to bind descriptors.
rem OUT: another folder than %TEMP%\LumaVulkanCaptureTest_<the checkout's folder>. Not one of two checkouts: each would run what the other one built.
rem Arguments: the runs, all of them without any (nvidia-classic amd-tools...).
rem Exit code: the failures, one more when a display driver logged an error, which ends the runs. The last line names what was skipped. The upgrades run also takes its Publishing build and both of "Tools\VulkanDrawTest", when they were made after the Development one.
setlocal enabledelayedexpansion
rem One GPU test at a time on this PC, and none while they're off
if not defined LUMA_GPU_LOCK (python "%~dp0GpuLock.py" cmd /c "%~f0" %* & exit /b !errorlevel!)
set SOURCE=%~dp0
for %%i in ("%SOURCE%..\..\..") do set LUMA2=%%~fi
for %%i in ("%LUMA2%\..") do set ROOT=%%~fi
if not exist "%VULKAN_SDK%\Bin\dxc.exe" (echo Set VULKAN_SDK & exit /b 1)
if not defined OUT for %%i in ("%ROOT%") do set OUT=%TEMP%\LumaVulkanCaptureTest_%%~nxi
if not exist "%OUT%\Luma2" mkdir "%OUT%\Luma2"
rem A copy: Luma writes its settings and log next to its dll
copy /y "%LUMA2%\Binaries\Development-Release\DOOM 2016\vulkan-1.dll" "%OUT%\Luma2" >nul || exit /b 1
if not exist "%OUT%\Luma2\publishing" mkdir "%OUT%\Luma2\publishing"
copy /y "%LUMA2%\Binaries\Publishing-Release\DOOM 2016\vulkan-1.dll" "%OUT%\Luma2\publishing" >nul 2>&1
rem The ones whose module has options the tests need: shaders to upgrade the outputs of, resolution scaling
for %%c in (Development Publishing) do (
   if not exist "%OUT%\Luma2\module-%%c" mkdir "%OUT%\Luma2\module-%%c"
   copy /y "%LUMA2%\Binaries\%%c-Release\VulkanDrawTest\vulkan-1.dll" "%OUT%\Luma2\module-%%c" >nul 2>&1
)
pushd "%OUT%"
set TEST_OUT=%OUT%
set OUT=%TEST_OUT%\requirements
call "%SOURCE%Requirements.cmd"
if errorlevel 1 goto failed
set OUT=%TEST_OUT%
rem The shaders, the apps, and the layer that refuses what Luma creates, for UpgradeTest and LateTest
python "%SOURCE%Build.py" || goto failed
copy /y "%SOURCE%RefuseLayer.json" layer >nul
set VK_LAYER_PATH=%VULKAN_SDK%\Bin;%OUT%\layer
set VK_KHRONOS_VALIDATION_VALIDATE_SYNC=1
rem Each has a process, a pipe, a log and a folder of its own, which also tells the device's configuration (make_run_folder in RunTools.py): NVIDIA's go at once, AMD's one after another (Runs.py)
set RUNS=nvidia-classic nvidia-modern amd-classic amd-modern nvidia-tools amd-tools nvidia-layer amd-layer nvidia-debug amd-debug nvidia-queues amd-queues nvidia-upgrades amd-upgrades nvidia-late amd-late
rem AMD's driver has no descriptor heaps yet
if defined DXVK set RUNS=%RUNS% nvidia-heap nvidia-buffer nvidia-sets nvidia-scaling amd-buffer amd-sets amd-scaling
if not "%~1"=="" (set RUNS=%*) else if not defined DXVK set LUMA_TEST_SKIPPED=the DXVK runs, DXVK isn't set
set STARTS=
for %%r in (%RUNS%) do for /f "tokens=1,2 delims=-" %%g in ("%%r") do (
   set CHECK=
   for %%t in (heap buffer sets) do if %%h==%%t set CHECK=DxvkCheck.py
   if %%h==classic set CHECK=Check.py
   if %%h==modern set CHECK=Check.py
   for %%t in (tools layer debug queues) do if %%h==%%t set CHECK=ToolsCheck.py
   if %%h==upgrades set CHECK=UpgradeCheck.py
   if %%h==late set CHECK=LateCheck.py
   if %%h==scaling set CHECK=DxvkScalingCheck.py
   if not defined CHECK (echo %%r isn't a run & goto failed)
   if !CHECK:~0^,4!==Dxvk if not defined DXVK (echo %%r needs DXVK & goto failed)
   set STARTS=!STARTS! "%%r=!CHECK!=%OUT%"
)
python "%SOURCE%Runs.py" "%ROOT%\Scripts\luma_mcp.py" %STARTS%
set FAILED=%errorlevel%
popd
exit /b %FAILED%

rem An exit /b in the blocks above would return 0
:failed
popd
exit /b 1
