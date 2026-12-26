@echo off
rem Builds the client for Win32 (and its x64 twin) in %TEMP% (or OUT), next to a copy of the built Luma-Upscaler.exe (build "Tools\SRBridgeHelper" of Luma2.slnx in
rem Development-Release first, and "Tools\VulkanDrawTest" for Win32), and runs it. No GPU. Arguments: folders of DXVK's .spv dumps. Exit code: the failures.
rem Only what changed is compiled again (..\VulkanCaptureTest\Builds.py). Needs Python.
python "%~dp0Run.py" %*
exit /b %ERRORLEVEL%
