@echo off
rem Builds CompatibilityTest.cpp, ProvidersTest.cpp, SpoofingTest.cpp and ReleaseTest.cpp with the source of Luma that they check, in %TEMP% (or OUT), and runs them. They make no Vulkan device, so they need no GPU lock.
rem Exit code: the failures.
rem Only what changed is compiled again (..\VulkanCaptureTest\Builds.py). Needs Python.
python "%~dp0Compatibility.py" %*
exit /b %ERRORLEVEL%
