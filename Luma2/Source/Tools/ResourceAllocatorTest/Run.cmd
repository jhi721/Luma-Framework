@echo off
rem Builds the test for x64 and Win32 in %TEMP% (or OUT) and runs it on each GPU. Needs Windows' Graphics Tools (the debug layers).
rem Arguments: the GPUs' vendor ids (10DE: NVIDIA, 1002: AMD), both without any; "build" only builds. Exit code: the failures.
rem Only what changed is compiled again (..\VulkanCaptureTest\Builds.py). Needs Python.
python "%~dp0Run.py" %*
exit /b %ERRORLEVEL%
