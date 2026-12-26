@echo off
rem Builds the test for x64 in %TEMP% (or OUT), next to AMD's libraries, and runs it. LUMA_TEST_GPU is nvidia (as without it) or amd. Exit code: the failures.
rem Only what changed is compiled again (..\VulkanCaptureTest\Builds.py). Needs Python, and a card: nothing is drawn without one.
python "%~dp0..\VulkanCaptureTest\GpuLock.py" python "%~dp0Run.py" %*
exit /b %ERRORLEVEL%
