@echo off
rem Builds the client for Win32 in %TEMP%, next to a copy of the built Luma-Upscaler.exe (build "Tools\SRBridgeHelper" of Luma2.slnx in
rem Development-Release first), and runs it. WARP only. Exit code: the failures.
setlocal
set SOURCE=%~dp0
set CORE=%SOURCE%..\..\Core
set HELPER=%SOURCE%..\..\..\Binaries\Development-Release\SRBridgeHelper
set OUT=%TEMP%\LumaSRBridgeTest
if not exist "%HELPER%\Luma-Upscaler.exe" (echo Build Tools\SRBridgeHelper first & exit /b 1)
if not exist "%OUT%" mkdir "%OUT%"
copy /y "%HELPER%\Luma-Upscaler.exe" "%OUT%" >nul
xcopy /e /i /y /q "%HELPER%\Luma\Bin" "%OUT%\Luma\Bin" >nul
set VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set VS=%%i
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" x86 >nul 2>&1
pushd "%OUT%"
cl /nologo /std:c++latest /EHsc /O2 /MD /W4 /bigobj /Zc:preprocessor /DUNICODE /D_UNICODE /DNOMINMAX /DDEVELOPMENT=1 /DTEST=0 /DLUMA_USE_SR_BRIDGE=1 ^
 /FIPch.hpp /I "%CORE%" /I "%SOURCE%..\..\..\..\Source\Shared" /I "%SOURCE%..\..\..\Resources\Global\Shaders" /external:anglebrackets /external:W0 /I "%SOURCE%..\..\..\..\Source\External\WDK\includes" ^
 "%SOURCE%SRBridgeTest.cpp" "%CORE%\Utils\DXGI\DXGIFormat.cpp" /Fe:SRBridgeTest.exe /link d3d11.lib dxgi.lib d3dcompiler.lib dxguid.lib > build.log
set BUILT=%errorlevel%
popd
if not %BUILT%==0 (type "%OUT%\build.log" & exit /b 1)
"%OUT%\SRBridgeTest.exe"
exit /b %errorlevel%
