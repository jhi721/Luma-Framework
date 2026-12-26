@echo off
rem Builds the client for Win32 in %TEMP% (or OUT), next to a copy of the built Luma-Upscaler.exe (build "Tools\SRBridgeHelper" of Luma2.slnx in
rem Development-Release first), and runs it with FSR, and with DLSS on NVIDIA. LUMA_TEST_GPU is nvidia or amd. Exit code: the failures.
rem Only what changed is compiled again (..\VulkanCaptureTest\Builds.py). Needs Python, and a card: nothing is drawn without one.
python "%~dp0Run.py" %*
exit /b %ERRORLEVEL%
