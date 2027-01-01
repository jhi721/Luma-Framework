@echo off
rem Luma's draw events, passes, managed textures and sampler upgrades on Vulkan: builds the test in %TEMP% and runs it on both gpus.
rem Needs the x64 Development and Publishing builds of Luma2.slnx's "Tools\VulkanDrawTest", the Vulkan SDK (VULKAN_SDK) and Python with numpy.
rem The effects runs compare RCAS, SMAA, bloom and XeGTAO with their D3D11 output on the same gpu.
rem The uploads runs check how the contents of Luma's textures get to the GPU: past work that waits, on two queues, and without memory.
rem The variants runs check the replaced shaders of pipelines that games make and bind in rarer ways, and what may replace a shader.
rem The readback runs check what a game's mod and the dev MCP read of the app's buffers, and which ones they can't.
rem The tracking runs check how Luma's passes fit between the game's commands.
rem The ways runs, only when named, tell how a driver gets from a pipeline back to shader objects without Luma.
rem The cost run, only when named and alone, measures what following a game's calls costs the CPU, against the driver without Luma, in Publishing and Development. It needs a quiet PC.
rem With LUMA_COST_BASE, a folder with Development\vulkan-1.dll and Publishing\vulkan-1.dll of an older build, it compares with that one. LUMA_COST_ROUNDS: 5 without it. LUMA_COST_BUILDS=publishing: that build alone.
rem The passescopied and passesplain runs are only made when named: they tell whether a failed passes run is Luma's error, the app's or the driver's.
rem The split runs check what is left of a command buffer after it goes on in another one. splitclassic, splitmodern...: those runs with a split before each draw.
rem The latency runs check who lowers the latency: Reflex, Luma's frame pacer, or an app's own Reflex.
rem With RESHADE set to a ReShade64.dll with add-on support, the reshadereal runs check what the reshade ones do with the test's own.
rem The recipes runs check what DXP's recipes change. They need LumaDxpDir, the folder of DXP's SDK, set here and for the builds of Tools\VulkanDrawTest.
rem The fgmeasure run, only when named and alone, prints what frame generation costs the GPU and the latency.
rem LUMA_TEST_FG_COMPARE=1: it's the fgcompare one instead, DLSS-G as the build is, measured twice, beside a run without generated frames.
rem LUMA_TEST_FG_VARIANTS: fgcompare of these settings, twice each in a mirrored order. "name|Section.Key=value|Section.Key=value;other name": TOML's values, and none for the build as it is.
rem   set "LUMA_TEST_FG_VARIANTS=as it is;Reflex Boost|Luma.FrameGeneration.LowLatency="On + Boost""
rem LUMA_TEST_SUBMITS=6: the apps of frame generation draw a frame in 6 submissions, the last one with the inputs. LUMA_TEST_TAIL=0.2: that part of the GPU's load comes after them. LUMA_TEST_SPREAD=1: the CPU's is spread over the submissions. LUMA_TEST_FG_SETTINGS: more of Luma.toml for them, sections with their keys, which must be in Luma's settings then.
rem LUMA_TEST_UI_INPUTS: what DLSS-G gets of the UI in them, 1 the image without it, 2 its color and alpha, 4 its alpha alone, summed: 3 without it.
rem LUMA_TEST_UI_IMAGES=1: the UI part of nvidia-dlssg also compares other alphas, and leaves the worst image of each in its folder (layers_*.ppm).
rem nofocus: all the runs but those of frame generation that take the focus, which fail while someone uses the PC. When one loses it, the others end too.
rem OUT: another folder than %TEMP%\LumaVulkanDrawTest_<the checkout's folder>. Arguments: the runs, all of them without any (nvidia-classic amd-modern...).
rem Exit code: the failed runs.
python "%~dp0Run.py" %*
exit /b %ERRORLEVEL%
