@echo off
rem Builds the test in %TEMP% (or OUT) as x64 and x86 and runs both. No GPU. Exit code: the builds that failed.
rem Only what changed is compiled again (..\VulkanCaptureTest\Builds.py). Needs Python.
python "%~dp0Run.py" %*
exit /b %ERRORLEVEL%
