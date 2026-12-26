@echo off
rem Whether moving the Vulkan hooks' logic to Handlers\Vulkan kept what every hooked function does. Reads the sources, a few seconds, no GPU, no build of Luma.
rem Compares with Baseline.json: the hooked functions, and of each its detour, the driver's functions, the game's events and the calls into the features it gets to, in
rem Development and in Publishing. Lists the hook files that still know the features.
rem Arguments: the groups that are done (A to F, see Check.py), whose hook files may know no feature. all: every group. Exit code: the errors.
rem Needs Visual Studio's compiler, for its preprocessor, and Python.
python "%~dp0Check.py" %*
exit /b %ERRORLEVEL%
