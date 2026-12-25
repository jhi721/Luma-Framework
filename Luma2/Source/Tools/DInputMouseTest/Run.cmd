@echo off
rem Builds the test for x64 and Win32 in %TEMP% (or OUT, for a checkout next to others) and runs both at once. No GPU, window or real mouse. Exit code: the failures.
rem Only what changed is compiled again (..\VulkanCaptureTest\Builds.py). Needs Python.
python "%~dp0Run.py" %*
exit /b %ERRORLEVEL%
