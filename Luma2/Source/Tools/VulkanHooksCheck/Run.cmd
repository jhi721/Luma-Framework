@echo off
rem Whether Luma's Vulkan hooks and their handlers do what they should, without a GPU, a driver or a build of Luma. All of these, or those that are named:
rem Check: each hooked function's detour gets to the driver's functions, the game's events and the calls into the features that Baseline.json has, and no hook file knows a feature.
rem CheckArguments: a call's arguments keep their order on the way to the driver.
rem Sides: each step is on its side of the driver's call, as in Sides.json.
rem HookedTest: which functions the features have hooked.
rem VulkanPassTest: what the driver gets of render passes and dynamic rendering, in which order the features get them.
rem ShaderImageTest: the shaders and the images with a driver that fails, null handles and Luma's own calls.
rem VulkanStateHooksTest: the viewports and scissors that a game's events change reach the driver, Luma's record of them and what sets them again.
rem The checks read the sources, in Development and in Publishing. The tests are built of them for x64 and Win32 too, in %TEMP% (or OUT, for a checkout next to others), with fakes
rem for the driver and the features. Only what changed is compiled again (..\VulkanCaptureTest\Builds.py).
rem --core=<another checkout's Luma2/Source/Core>: the checks of that one's sources. --record: writes Baseline.json and Sides.json from the sources. --order, --unknown: see Check.py
rem and Sides.py. Exit code: the errors. Needs Visual Studio's compiler and Python.
python "%~dp0Run.py" %*
exit /b %ERRORLEVEL%
