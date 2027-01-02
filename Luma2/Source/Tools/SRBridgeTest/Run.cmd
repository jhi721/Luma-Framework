@echo off
rem Builds the D3D11 and the D3D12 client for Win32 in %TEMP% (or OUT, one for each of the runs at the same time), next to a copy of the built
rem Luma-Upscaler.exe (build "Tools\SRBridgeHelper" of Luma2.slnx in Development-Release first), and runs them, on WARP
rem or, with LUMA_TEST_GPU=nvidia or amd, on that card. Exit code: the clients that failed.
rem With "measure" the D3D11 one times the frames of each upscaler instead, which only a card is good for.
rem Only what changed is compiled again (..\VulkanCaptureTest\Builds.py). Needs Python.
python "%~dp0Run.py" %*
exit /b %ERRORLEVEL%
