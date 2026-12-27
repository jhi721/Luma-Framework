@echo off
rem Builds the exports of Luma's vulkan-1.dll with fakes of the system's one, for x64 and Win32 in %TEMP% (or OUT), and runs the test without a gpu. Exit code: the failures.
rem Arguments: built Luma dlls (vulkan-1.dll), whose exports are checked too.
rem Only what changed is compiled again (..\VulkanCaptureTest\Builds.py). Needs Python.
python "%~dp0Run.py" %*
exit /b %ERRORLEVEL%
