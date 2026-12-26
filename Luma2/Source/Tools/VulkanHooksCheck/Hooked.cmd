@echo off
rem Builds HookedTest.cpp with the source of Luma that it checks, as in Development and in Publishing, in %TEMP% (or OUT), and runs both. No GPU or driver. Exit code: the failures.
rem Only what changed is compiled again (..\VulkanCaptureTest\Builds.py). Needs Python.
python "%~dp0Hooked.py" %*
exit /b %ERRORLEVEL%
