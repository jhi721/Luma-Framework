@echo off
rem Luma's super resolution on Vulkan: builds the test in %TEMP% and runs it on both gpus.
rem Needs the x64 Development and Publishing builds of Luma2.slnx's "Tools\VulkanSrTest", the Vulkan SDK (VULKAN_SDK) and Python with numpy.
rem OUT: another folder than %TEMP%\LumaVulkanSrTest_<the checkout's folder>. Arguments: the runs, all of them without any (nvidia-classic amd-classic...).
rem The compatibility run is Compatibility.cmd: the parts that need no device.
rem LUMA_TEST_ARCH=x86: a 32 bit app and Luma (their Win32 builds), whose upscalers run in Luma-Upscaler.exe, with runs about its failures.
rem The bridge runs are that helper in a 64 bit app, under the validation layer: they need the x64 Development build of "Tools\VulkanSrBridgeTest" and the Win32 ones.
rem DXVK (its folder) and DXVK_OLD (that of a 32 bit d3d9.dll of 2.x), with x86: also a D3D9 app on them, as VulkanDrawTest's.
rem Exit code: the failed runs.
python "%~dp0Run.py" %*
exit /b %ERRORLEVEL%
