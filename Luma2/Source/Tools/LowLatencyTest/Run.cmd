@echo off
rem Builds the test for x64 and Win32 in %TEMP% and runs it. No GPU or driver. Exit code: the failures.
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
set OUT=%TEMP%\LumaLowLatencyTest\%1
if not exist "%OUT%" mkdir "%OUT%"
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" %1 >nul 2>&1
pushd "%OUT%"
cl /nologo /std:c++latest /EHsc /O2 /MD /W4 /MP /Zc:preprocessor /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN ^
 /FIPch.hpp /I "%CORE%" "%SOURCE%LowLatencyTest.cpp" "%CORE%\Effects\LowLatency\FramePacer.cpp" "%CORE%\Effects\LowLatency\ReflexSession.cpp" ^
 /Fe:LowLatencyTest.exe > build.log
set BUILT=%errorlevel%
popd
if not %BUILT%==0 (type "%OUT%\build.log" & endlocal & set /a FAILED+=1 & exit /b)
echo %1:
"%OUT%\LowLatencyTest.exe"
rem A crash is negative
if not !errorlevel!==0 set /a FAILED+=1
endlocal & set FAILED=%FAILED%
exit /b
