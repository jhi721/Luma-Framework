@echo off
rem Builds the client for Win32 in %TEMP% (or OUT), next to a copy of the built Luma-Upscaler.exe (build "Tools\SRBridgeHelper" of Luma2.slnx in
rem Development-Release first), and runs it, on WARP
rem or, with LUMA_TEST_GPU=nvidia or amd, on that card. Exit code: the failures.
rem With "measure" it times the frames of each upscaler instead, which only a card is good for.
rem Only what changed is compiled again (..\VulkanCaptureTest\Builds.py). Needs Python.
python "%~dp0Run.py" %*
exit /b %ERRORLEVEL%
