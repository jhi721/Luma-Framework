"""Builds and runs a test of Luma's own sources, made of nothing but them and fakes: what the Run.py of such a test calls"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

from Builds import CORE, LUMA2, SHADERS, build_programs, get_out

X64 = {"x64": ("x64", ())}
PLATFORMS = X64 | {"x86": ("x86", ())}
# Of a test with sources of Core that use Vulkan
CORE_OPTIONS = ("/O2", "/Zc:preprocessor", "/FIPch.hpp", "/I", CORE, "/I", SHADERS, "/external:W0", "/external:I", os.path.join(LUMA2, "External", "Vulkan"))


def run_tests(name, programs, runs, variants=PLATFORMS, at_once=True):
    """The count of failed runs. `runs`: (what its output is headed with, the program's name, its arguments), done for each variant (see build_programs).
    `at_once`: not for what measures time. Everything is in %TEMP%\\<name>_<the checkout's folder>, or OUT, a folder per variant."""
    sys.stdout.reconfigure(errors="replace")
    out = get_out(name)
    folders = {variant: os.path.join(out, variant) for variant in variants}
    build_programs(programs, folders, variants)

    def do(run):
        variant, (_, program, *arguments) = run
        return subprocess.run([os.path.join(folders[variant], program), *arguments], cwd=folders[variant], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              text=True, errors="replace")

    failed, all_runs = 0, [(variant, run) for variant in variants for run in runs]
    with ThreadPoolExecutor(len(all_runs) if at_once and all_runs else 1) as pool:
        for (variant, (what, *_)), result in zip(all_runs, pool.map(do, all_runs)):
            print(f"{variant}{', ' + what if what else ''}:\n{result.stdout}")
            if result.returncode:
                print(f"exit code {result.returncode:#x}")  # A crash has one of Windows'
                failed += 1
    print(f"{failed} failed" if failed else "All passed")
    return failed


def main(*arguments, **options):
    """Ends the script with what run_tests returns"""
    sys.exit(run_tests(*arguments, **options))
