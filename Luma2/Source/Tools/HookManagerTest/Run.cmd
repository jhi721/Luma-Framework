@echo off
rem Builds the test for x64 and Win32 in %TEMP% (or OUT) and runs both at once, without a gpu. Exit code: the failures.
rem Only what changed is compiled again (..\VulkanCaptureTest\Builds.py). Needs Python.
python "%~dp0Run.py" %*
exit /b %ERRORLEVEL%
