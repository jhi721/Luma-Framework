@echo off
rem Builds the tests for x64 and Win32 in %TEMP% (or OUT, for a checkout next to others) and runs them one after another, as they measure time. No GPU or driver. Exit code: the failures.
rem Only what changed is compiled again (..\VulkanCaptureTest\Builds.py). Needs Python.
python "%~dp0Run.py" %*
exit /b %ERRORLEVEL%
