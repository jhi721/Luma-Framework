@echo off
rem Builds the test for x64 and Win32 in %TEMP% and runs every case. Exit code: the failures.
setlocal enabledelayedexpansion
set FAILED=0
set SOURCE=%~dp0
set CORE=%SOURCE%..\..\Core
set VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set VS=%%i
for %%p in (x64 x86) do call :platform %%p
if %FAILED%==0 (echo All passed) else (echo %FAILED% failed)
exit /b %FAILED%

:platform
setlocal
set OUT=%TEMP%\LumaMotionVectorsTest\%1
if not exist "%OUT%" mkdir "%OUT%"
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" %1 >nul 2>&1
pushd "%OUT%"
cl /nologo /std:c++latest /EHsc /O2 /MD /W4 /bigobj /MP /Zc:preprocessor /DUNICODE /D_UNICODE /DNOMINMAX /DDEVELOPMENT=1 /DTEST=0 /DSOURCE_DIR="L\"%SOURCE:\=/%\"" ^
 /FIPch.hpp /I "%CORE%" /I "%SOURCE%..\..\..\Resources\Global\Shaders" /external:anglebrackets /external:W0 /I "%SOURCE%..\..\..\..\Source\External\WDK\includes" ^
 "%SOURCE%MotionVectorsTest.cpp" "%CORE%\Effects\MotionVectors\*.cpp" "%CORE%\Effects\MotionVectors\D3D11\*.cpp" "%CORE%\Shaders\ShaderContainer.cpp" ^
 /Fe:MotionVectorsTest.exe /link d3d11.lib d3dcompiler.lib dxguid.lib > build.log
set BUILT=%errorlevel%
popd
if not %BUILT%==0 (type "%OUT%\build.log" & endlocal & set /a FAILED+=1 & exit /b)
for %%c in (0 1 2 3 4 5) do (
   echo %1:
   "%OUT%\MotionVectorsTest.exe" %%c
   rem A crash is negative
   if not !errorlevel!==0 set /a FAILED+=1
)
endlocal & set FAILED=%FAILED%
exit /b
