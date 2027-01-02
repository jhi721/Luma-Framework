@echo off
rem Builds the test for x64 in %TEMP% (or OUT) and runs it on WARP. Exit code: the failures.
rem Only what changed is compiled again (..\VulkanCaptureTest\Builds.py). Needs Python.
python "%~dp0Run.py" %*
exit /b %ERRORLEVEL%
