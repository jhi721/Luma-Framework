@echo off
rem Builds RequirementsTest.cpp and PatchCheckTest.cpp with the source of Luma that they check, in %TEMP% (or OUT), and runs them. They make no Vulkan device, so they need no
rem GPU lock.
rem Exit code: the failures.
rem Only what changed is compiled again (..\VulkanCaptureTest\Builds.py). Needs Python.
python "%~dp0Requirements.py" %*
exit /b %ERRORLEVEL%
