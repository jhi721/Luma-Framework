"""All that is checked of the Vulkan hooks and their handlers without a GPU (see Run.cmd)"""
import os
import sys
import time

FOLDER = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.dirname(FOLDER)
sys.path.append(os.path.join(TOOLS, "VulkanCaptureTest"))  # After this folder: it has a Check.py too
import Check
import CheckArguments
import Sides
from Builds import CORE, LUMA2, SHADERS, Program
from SourceTest import run_tests

CHECKS = {"Check": Check, "CheckArguments": CheckArguments, "Sides": Sides}
RECORDED = ("Check", "Sides")
OPTIONS = ("/O2", "/Zc:preprocessor", "/FIPch.hpp", "/I", CORE, "/I", SHADERS, "/external:W0", "/external:I", os.path.join(LUMA2, "External", "Vulkan"))
# Both of Luma's builds on both platforms
VARIANTS = {f"{platform} {build}": (platform, (define,)) for platform in ("x64", "x86") for build, define in Check.BUILDS.items()}


def in_core(*areas):
    """The hooks and the handlers of the areas, and Luma's scope"""
    return [os.path.join(CORE, "Hooks", "HookScope.cpp"), *(os.path.join(CORE, folder, "Vulkan", f"Vulkan{area}{folder}.cpp") for folder in ("Hooks", "Handlers") for area in areas)]


TESTS = {name: Program(f"{name}.exe", (os.path.join(TOOLS, *source), *sources), OPTIONS) for name, source, sources in (
    ("HookedTest", ("VulkanHooksCheck", "HookedTest.cpp"), ()),
    ("VulkanPassTest", ("VulkanHooksCheck", "VulkanPassTest.cpp"), in_core("Pass")),
    ("ShaderImageTest", ("VulkanHooksCheck", "ShaderImageTest.cpp"), in_core("Shader", "Image")),
    ("VulkanStateHooksTest", ("VulkanStateHooksTest", "VulkanStateHooksTest.cpp"), in_core("State")))}


def get_core(options):
    return next((option.split("=", 1)[1] for option in options if option.startswith("--core=")), CORE)


def main():
    options = [argument for argument in sys.argv[1:] if argument.startswith("--")]
    names = [argument for argument in sys.argv[1:] if argument not in options]
    records, core = "--record" in options, get_core(options)
    known = RECORDED if records else (*CHECKS, *TESTS)
    if unknown := set(names) - set(known):
        sys.exit(f"Not one of {', '.join(known)}: {', '.join(sorted(unknown))}")
    # The tests are of this checkout's sources
    names = names or (known if records or core == CORE else CHECKS)
    failed, start = 0, time.perf_counter()
    if checks := [name for name in CHECKS if name in names]:
        codes = Check.read_codes(core)
        for name in checks:
            if records:
                CHECKS[name].record(core, codes)
            else:
                print(f"{name}:")
                failed += CHECKS[name].check(core, codes, options)
    if tests := [name for name in TESTS if name in names]:
        failed += run_tests("LumaVulkanHooksCheck", [TESTS[name] for name in tests], [(name, f"{name}.exe") for name in tests], VARIANTS)
    print(f"{failed} errors in all, {time.perf_counter() - start:.1f} s")
    sys.exit(min(failed, 100))


if __name__ == "__main__":
    main()
