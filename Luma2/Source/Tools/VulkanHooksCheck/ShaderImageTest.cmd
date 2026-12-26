@echo off
rem Whether the Vulkan detours of the shaders and the images, with their handlers, do what they should with a driver that fails, null handles and Luma's own calls. The driver and
rem the features are fakes. Builds it for x64, Win32 and Publishing in %TEMP% (or OUT) and runs them at once. No GPU. Exit code: the variants that failed. Needs Python.
python "%~dp0ShaderImageTest.py" %*
exit /b %ERRORLEVEL%
