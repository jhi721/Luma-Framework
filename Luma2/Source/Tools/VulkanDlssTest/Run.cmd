@echo off
rem Builds the test in %TEMP% and runs it: DLSS must fail on the game's Vulkan 1.0 device and work with Luma's hooks. Needs an NVIDIA RTX
rem gpu, the x64 Development build of "DOOM 2016" and the DLSS headers with the Vulkan helpers (github.com/NVIDIA/DLSS) in LUMA_DLSS_SDK.
rem VULKAN_SDK, if set, adds the validation layer and the runs with a game that uses VK_EXT_buffer_device_address. Exit code: the failures.
rem LUMA_DLSSD, if set, is the nvngx_dlssd.dll of the same SDK, and adds Ray Reconstruction through Luma's own draw. It builds its module
rem first, "Tools\VulkanDlssTest" of Luma2.slnx.
rem Needs Python.
rem One GPU test at a time on this PC
if defined LUMA_GPU_LOCK goto locked
python "%~dp0..\VulkanCaptureTest\GpuLock.py" cmd /c "%~f0"
exit /b %ERRORLEVEL%
:locked
setlocal enabledelayedexpansion
set FAILED=0
set SOURCE=%~dp0
for %%i in ("%SOURCE%..\..\..") do set LUMA2=%%~fi
for %%i in ("%LUMA2%\..") do set ROOT=%%~fi
if not exist "%LUMA_DLSS_SDK%\include\nvsdk_ngx_helpers_vk.h" (echo Set LUMA_DLSS_SDK & exit /b 1)
set VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set VS=%%i
for %%i in ("%ROOT%") do set OUT=%TEMP%\LumaVulkanDlssTest_%%~nxi
if not exist "%OUT%\Luma2" mkdir "%OUT%\Luma2"
rem ..\VulkanCaptureTest\Builds.py removes the folder once the checkout is gone
>"%OUT%\Checkout.txt" echo %ROOT%
rem A copy: Luma writes its settings and log next to its dll
copy /y "%LUMA2%\Binaries\Development-Release\DOOM 2016\vulkan-1.dll" "%OUT%\Luma2" >nul || exit /b 1
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul 2>&1
pushd "%OUT%"
cl /nologo /std:c++latest /EHsc /O2 /MD /W4 /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN /external:W0 ^
 /external:I "%LUMA_DLSS_SDK%\include" /external:I "%LUMA2%\External\Vulkan" "%SOURCE%VulkanDlssTest.cpp" ^
 "%ROOT%\Source\External\NGX\libs\nvsdk_ngx_d.lib" advapi32.lib user32.lib shell32.lib version.lib /Fe:VulkanDlssTest.exe > build.log
if errorlevel 1 (type build.log & popd & exit /b 1)
set DLSS=%ROOT%\Source\External\NGX\bin\rel
set LUMA=%OUT%\Luma2\vulkan-1.dll
set VALIDATE=
set MODES=augmented hooked hooked-amd
if defined VULKAN_SDK (
   set VK_LAYER_PATH=%VULKAN_SDK%\Bin
   set VALIDATE=validate Address.spv
   set MODES=augmented hooked hooked-ext hooked-ext-kept hooked-amd
   "%VULKAN_SDK%\Bin\spirv-as.exe" --target-env vulkan1.1 "%SOURCE%Address.spvasm" -o Address.spv || (popd & exit /b 1)
)
echo game, must fail:
.\VulkanDlssTest.exe game "%DLSS%" - | findstr /c:"FAILED: NGX init"
if errorlevel 1 set /a FAILED+=1
for %%m in (%MODES%) do (
   echo %%m:
   .\VulkanDlssTest.exe %%m "%DLSS%" "%LUMA%" %VALIDATE%
   if not !errorlevel!==0 set /a FAILED+=1
)
if defined LUMA_DLSSD call :ray_reconstruction
popd
if %FAILED%==0 (echo All passed) else (echo %FAILED% failed)
exit /b %FAILED%

:ray_reconstruction
set MODULE=%LUMA2%\Binaries\Development-Release\VulkanDlssTest\vulkan-1.dll
rem Nothing goes to a game's folder
for /f "delims==" %%v in ('set LUMA_ 2^>nul ^| findstr /r "^LUMA_.*_BIN_PATH="') do set "%%v="
msbuild "%LUMA2%\Luma2.slnx" /m /nologo /nr:false /v:m /t:Tools\VulkanDlssTest /p:Configuration=Development-Release /p:Platform=x64 > module.log
if errorlevel 1 (type module.log & set /a FAILED+=1 & exit /b)
cl /nologo /std:c++latest /EHsc /O2 /MD /W4 /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN /external:W0 ^
 /external:I "%LUMA2%\External\Vulkan" "%SOURCE%RayReconstructionTest.cpp" user32.lib /Fe:RayReconstructionTest.exe > build.log
if errorlevel 1 (type build.log & set /a FAILED+=1 & exit /b)
for %%m in (present missing) do (
   if exist "RayReconstruction\%%m" rmdir /s /q "RayReconstruction\%%m"
   mkdir "RayReconstruction\%%m\Luma\Bin\DLSS"
   xcopy /q /e /i "%LUMA2%\Resources\Global\Shaders" "RayReconstruction\%%m\Luma\Shaders" >nul
   copy /y RayReconstructionTest.exe "RayReconstruction\%%m" >nul
   copy /y "%MODULE%" "RayReconstruction\%%m" >nul
   copy /y "%DLSS%\nvngx_dlss.dll" "RayReconstruction\%%m\Luma\Bin\DLSS" >nul
   if %%m==present copy /y "%LUMA_DLSSD%" "RayReconstruction\%%m\Luma\Bin\DLSS\nvngx_dlssd.dll" >nul
   echo Ray Reconstruction, its library %%m:
   pushd "RayReconstruction\%%m"
   .\RayReconstructionTest.exe "!CD!\vulkan-1.dll" %%m %VALIDATE%
   if not !errorlevel!==0 set /a FAILED+=1
   popd
)
exit /b
