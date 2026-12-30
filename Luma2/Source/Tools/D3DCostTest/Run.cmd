@echo off
rem Builds the app and measures what Luma's hooks cost the CPU on D3D11 and D3D12, a GPU and an API at a time: Run.cmd [nvidia-d3d11 nvidia-d3d12 amd-d3d11 amd-d3d12].
rem First build Tools\D3DCostTest, Development-Release and Publishing-Release. Keep the PC quiet meanwhile. Options: see Run.py. Exit code: 0 when all ran.
python "%~dp0..\VulkanCaptureTest\GpuLock.py" python "%~dp0Run.py" %*
exit /b %ERRORLEVEL%
