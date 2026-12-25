@echo off
rem Builds RequirementsTest.cpp with the source of Luma that it checks, in %TEMP% (or OUT), and runs it. It makes no Vulkan device, so it needs no GPU lock.
rem Exit code: the failures.
rem Only what changed is compiled again (..\VulkanCaptureTest\Builds.py). Needs Python.
python "%~dp0Requirements.py" %*
exit /b %ERRORLEVEL%
