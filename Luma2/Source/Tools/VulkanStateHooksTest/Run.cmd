@echo off
rem Whether the viewports and scissors that a game's events change reach the driver, Luma's record of them and what sets them again. Through the real detours and handlers
rem of VulkanState*.cpp: VulkanHooksCheck can't see a handler that takes the pointer by value.
rem Builds the test for x64 (Development) and Win32 (Publishing) in %TEMP% (or OUT, for a checkout next to others) and runs both. No GPU or driver. Exit code: the failed runs.
rem Only what changed is compiled again (..\VulkanCaptureTest\Builds.py). Needs Python.
python "%~dp0Run.py" %*
exit /b %ERRORLEVEL%
