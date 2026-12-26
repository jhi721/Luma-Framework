@echo off
rem Builds the tests with the source of Luma that they check, in %TEMP% (or OUT, for a checkout next to others), and runs them. They need no GPU, so no GPU lock. Exit code: the failures.
rem Only what changed is compiled again (..\VulkanCaptureTest\Builds.py). Needs Python.
python "%~dp0Run.py" %*
exit /b %ERRORLEVEL%
