"""What the Run.py of VulkanDrawTest and VulkanSrTest share: building what changed of a test, and doing its runs, NVIDIA's at once and AMD's one after another, each in a folder of its own.

To import before anything else: it starts the script again under the lock of the GPU tests.
"""
import os
import shutil
import subprocess
import sys
import threading
import traceback
from concurrent.futures import ThreadPoolExecutor

import Builds
import DriverErrors
import RunTools
from Runs import CHECK_SECONDS, stop

SOURCE = os.path.dirname(os.path.abspath(sys.argv[0]))
CAPTURE_TEST = os.path.dirname(os.path.abspath(__file__))
# One GPU test at a time on this PC, and none while they're off
if "LUMA_GPU_LOCK" not in os.environ:
    sys.exit(subprocess.run([sys.executable, os.path.join(CAPTURE_TEST, "GpuLock.py"), sys.executable, *sys.argv]).returncode)
TEST = os.path.basename(SOURCE)
LUMA2 = RunTools.LUMA2
# A 32 bit app and Luma, whose shaders the x64 helper compiles. The SDK has no 32 bit validation layer: only what the apps check themselves.
X86 = os.environ.get("LUMA_TEST_ARCH") == "x86"
PLATFORM = "x86" if X86 else "x64"
BUILDS = {name: os.path.join(LUMA2, "Binaries", name + "-Release", "Win32" if X86 else "", TEST) for name in ("Development", "Publishing")}
# Never one folder for both: the paths of the apps tell the display drivers which device they make
OUT = os.path.join(os.environ["OUT"], "x86") if X86 and os.environ.get("OUT") else Builds.get_out("Luma" + TEST + ("X86" if X86 else ""))
BIN = os.path.join(os.environ.get("VULKAN_SDK", ""), "Bin")
APP = ("/external:W0", "user32.lib")
LAYER = ("/external:W0", "/LD")

if not os.path.exists(os.path.join(BIN, "dxc.exe")):
    sys.exit("Set VULKAN_SDK")
if missing := [build for build in BUILDS.values() if not os.path.exists(os.path.join(build, "vulkan-1.dll"))]:
    sys.exit(f"Build Tools\\{TEST} of Luma2.slnx first, Development-Release and Publishing-Release {"Win32" if X86 else "x64"}: {missing} are missing")
os.makedirs(OUT, exist_ok=True)
SINCE = DriverErrors.get_time()
NOT_RUN = 1, "  FAIL not run: a display driver logged an error"
stopped = threading.Event()  # By such an error: nothing starts anymore
running, running_lock = set(), threading.Lock()  # The check scripts
# More apps than that at once only wait for the CPU. In 32 bit each has a helper with D3D11 and D3D12 devices of its own: 4 at most, as a precaution
# after NVIDIA's driver logged an error while 12 of them ran, some on DXVK. What caused it isn't known.
APPS_AT_ONCE = min(int(os.environ.get("LUMA_TEST_APPS", 12)), 4 if X86 else 12)
# One of them is AMD's, whose runs go one after another and would be the last to end: they never wait for NVIDIA's
SLOTS, AMD_SLOT = threading.BoundedSemaphore(max(APPS_AT_ONCE - 1, 1)), threading.BoundedSemaphore(1)


def compile_test_shader(shader):
    name, stage, source, *options = shader
    if stage in ("frag", "vert"):
        command = [os.path.join(BIN, "glslang.exe"), "-V", "--target-env", "vulkan1.0"]
    else:
        # A library has several entry points: those of its name's define
        target = ["-fspv-target-env=vulkan1.2", "-T", "lib_6_3", "-D", "LIBRARY_" + name] if stage == "lib" else ["-fspv-target-env=vulkan1.3", "-T", stage + "_6_5", "-E", name] if stage in ("as", "ms") else ["-fspv-target-env=vulkan1.0", "-T", stage + "_6_0", "-E", name]
        command = [os.path.join(BIN, "dxc.exe"), "-nologo", "-spirv", *target, *options]
    Builds.compile_shader(command, os.path.join(SOURCE, source), os.path.join(OUT, name + ".spv"))


def compile_cpp(files):
    """`files`: the source, and APP or LAYER with more options"""
    programs = []
    for source, options in files:
        name = os.path.splitext(os.path.basename(source))[0] + (".dll" if "/LD" in options else ".exe")
        libraries = tuple(option for option in options if option.endswith(".lib") or option == "/DEBUG")
        programs.append(Builds.Program(name, (source,), ("/O2", "/external:I", os.path.join(LUMA2, "External", "Vulkan"), "/I", Builds.CORE, *(option for option in options if option not in libraries)), libraries))
    Builds.build_programs(programs, {PLATFORM: OUT}, {PLATFORM: (PLATFORM, ())})


def build(shaders, files):
    with ThreadPoolExecutor(len(shaders) + 1) as pool:
        apps = pool.submit(compile_cpp, [*files, (os.path.join(CAPTURE_TEST, "HangDump.cpp"), ("dbghelp.lib",))])
        list(pool.map(compile_test_shader, shaders))
        apps.result()


def make_folder(name, app, files, decides=(), bins=()):
    """The folder of a run, with Luma, its shaders, `app` (the exe and the dlls it brings) and `files`: Luma finds them next to the app, as in a released mod. `bins`: the folders in Luma/Bin.

    AMD's has a digest of what decides the device in its name (make_run_folder in RunTools.py says why): the app, Luma, `decides`, and the scripts, which choose the settings."""
    publishing = name.endswith("publishing")
    app = [os.path.join(BUILDS["Publishing" if publishing else "Development"], "vulkan-1.dll"), *app]
    folder = os.path.join(OUT, name)
    if name.startswith("amd-"):
        options = [RunTools.get_digest(file).hexdigest() for file in (os.path.join(SOURCE, "Run.py"), os.path.join(SOURCE, "Check.py"), *decides)]
        folder = RunTools.make_run_folder(folder, app, " ".join(options))
    if X86:
        app.append(os.path.join(BUILDS["Development"], "Luma-Upscaler.exe"))
    libraries = os.path.join(folder, "Luma", "Bin")
    if os.path.isdir(libraries):
        for entry in os.scandir(libraries):  # Another run's
            if entry.name not in map(os.path.basename, bins):
                shutil.rmtree(entry.path)
    for source in bins:
        RunTools.copy_changes(source, os.path.join(libraries, os.path.basename(source)))
    RunTools.copy_resources("Shaders", folder)
    for file in (*app, *files):
        shutil.copy2(file, folder)
    if publishing:  # Its own compiler, as a released mod
        compiler = os.path.join(folder, "Luma", "Bin", "DXC-SPIRV")
        os.makedirs(compiler)
        shutil.copy2(os.path.join(BIN, "dxcompiler.dll"), compiler)
    log = os.path.join(folder, "Luma", "Luma.log")
    if os.path.exists(log):
        os.remove(log)
    return folder


def check(folder, gpu, *arguments, slots=None):
    """Check.py's exit code and output"""
    with slots or (AMD_SLOT if gpu == "amd" else SLOTS):
        return do_check(folder, gpu, *arguments)


def do_check(folder, *arguments):
    environment = dict(os.environ, VK_LAYER_PATH=BIN + ";" + OUT, PYTHONDONTWRITEBYTECODE="1", LUMA_TEST_RUNNER="1", LUMA_TEST_HANG_DUMP=os.path.join(OUT, "HangDump.exe"))
    with running_lock:
        if stopped.is_set():
            return NOT_RUN
        process = subprocess.Popen([sys.executable, os.path.join(SOURCE, "Check.py"), os.path.join(os.path.dirname(LUMA2), "Scripts", "luma_mcp.py"), folder, *arguments],
                                   stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace", env=environment)
        running.add(process)
    output = process.stdout.read()
    code = process.wait()
    with running_lock:
        running.discard(process)
    return code, output


def check_builds(runs):
    development, publishing = (os.path.join(BUILDS[name], "vulkan-1.dll") for name in ("Development", "Publishing"))
    if any(run.endswith("publishing") for run in runs) and RunTools.lacks_changes(publishing, development):
        sys.exit(f"The Publishing-Release build of {TEST} is older than the Development-Release one: build it again, or leave out its runs")


def stop_at_driver_error():
    """The first one ends the checks: see Runs.py"""
    if not stopped.is_set() and DriverErrors.read(SINCE)[0]:
        stopped.set()
        with running_lock:
            checks = list(running)
        stop(checks)
    return stopped.is_set()


def do_runs(runs, do_run, alone=(), skipped=(), dxvk=()):
    """Ends the script. `do_run` gives a run's exit code and output, those of `alone` go one after another, and in 32 bit those of `dxvk` too, once all others ended (see SLOTS). `skipped`: what the last line names beside the runs' own."""
    # So do AMD's, and none after one that failed: a driver in trouble takes the whole PC down
    last = [run for run in runs if X86 and run in dxvk]
    first = [run for run in runs if run not in last]
    lanes = [[run] for run in first if not run.startswith("amd-") and run not in alone]
    lanes += [[run for run in first if run.startswith("amd-")], [run for run in first if run in alone]]
    ended = threading.Event()

    def watch():
        while not ended.wait(CHECK_SECONDS) and not stop_at_driver_error():
            pass

    def do_lane(lane):
        done = {}
        for run in lane:
            is_amd = run.startswith("amd-")
            if is_amd and any(code for code, _ in done.values()):
                done[run] = 1, "  FAIL not run: the one before it failed"
            elif stop_at_driver_error() if is_amd or run in last else stopped.is_set():
                done[run] = NOT_RUN
            else:
                try:
                    done[run] = do_run(run)
                except Exception:  # The others' results are still told
                    done[run] = 1, "  FAIL " + traceback.format_exc()
        return done

    watcher = threading.Thread(target=watch)
    watcher.start()
    with ThreadPoolExecutor(len(lanes)) as pool:
        done = {run: result for lane in pool.map(do_lane, lanes) for run, result in lane.items()}
    done |= do_lane(last)
    ended.set()
    watcher.join()
    sys.exit(RunTools.report({run: done[run] for run in runs}, SINCE, skipped))
