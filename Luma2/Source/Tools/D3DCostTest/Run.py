"""What Luma's hooks cost the CPU on D3D11 and D3D12 (see Run.cmd): CostTest.exe in each build, in turns of a random order and each time in a new process, so that what
changes with the time, or with where a process has its memory, is in all of them.

LUMA_COST_BASE: a folder with the "Development" and "Publishing" dxgi.dll of an older build of Tools\\D3DCostTest, to compare the current ones with.
LUMA_COST_ROUNDS: 5 without it. LUMA_COST_BUILDS: "publishing" without it, "publishing development" for both. Only the Publishing build's times are a player's.
"""
import json
import os
import random
import shutil
import statistics
import subprocess
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
import ctypes

from Builds import LUMA2, Program, build_programs, get_out

SOURCE = os.path.dirname(os.path.abspath(__file__))
RUNS = [f"{gpu}-{api}" for gpu in ("nvidia", "amd") for api in ("d3d11", "d3d12")]
ROUNDS = int(os.environ.get("LUMA_COST_ROUNDS", 5))
BUILDS = os.environ.get("LUMA_COST_BUILDS", "publishing").split()
BASE = os.environ.get("LUMA_COST_BASE")
OUT = get_out("LumaD3DCostTest")
APP = Program("CostTest.exe", tuple(os.path.join(SOURCE, name) for name in ("CostTest.cpp", "D3D11Cost.cpp", "D3D12Cost.cpp")),
              ("/O2", '/DSOURCE_DIR=L"{}/"'.format(SOURCE.replace("\\", "/"))), ("d3dcompiler.lib", "dxguid.lib", "user32.lib"))


def get_library(build, base=False):
    if base:
        return os.path.join(BASE, build.capitalize(), "dxgi.dll")
    return os.path.join(LUMA2, "Binaries", f"{build.capitalize()}-Release", "D3DCostTest", "dxgi.dll")


def prepare(name, library):
    """A folder with the app, and Luma as in a released mod. A driver can keep what it knows of an app by its path: one for each run."""
    folder = os.path.join(OUT, name)
    os.makedirs(folder, exist_ok=True)
    shutil.copy2(os.path.join(OUT, "CostTest.exe"), folder)
    if library:
        shutil.copy2(library, folder)
        for resources in ("Shaders", "Textures"):
            shutil.copytree(os.path.join(LUMA2, "Resources", "Global", resources), os.path.join(folder, "Luma", resources), dirs_exist_ok=True)
    return folder


def start(name, folder, *options):
    """Its results {(motion vectors, threads, phase): [ns, allocations, bytes, locks, waits, ns waited]}, and the other values by name"""
    gpu, api = name.split("-")
    library = os.path.join(folder, "dxgi.dll")
    command = [os.path.join(folder, "CostTest.exe"), api, gpu, library if os.path.exists(library) else "none", *options]
    result = subprocess.run(command, cwd=folder, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace", timeout=180)
    if result.returncode:
        sys.exit(f"{command}\n{result.stdout}\nexit code {result.returncode:#x}")
    results, values = {}, {}
    for line in result.stdout.splitlines():
        kind, *words = line.split() or [""]
        if kind == "result":
            results[words[0], words[1], words[2]] = [float(word) for word in words[3:]]
        elif kind == "value":
            values[words[0]] = float(words[1])
    return results, values


def get_load():
    """The part of the CPU's time that the PC uses, for a second"""
    def read_times():
        times = [ctypes.c_uint64() for _ in range(3)]
        ctypes.windll.kernel32.GetSystemTimes(*map(ctypes.byref, times))
        return [value.value for value in times]
    before = read_times()
    time.sleep(1)
    idle, kernel, user = (end - first for first, end in zip(before, read_times()))
    return 1 - idle / (kernel + user)  # The kernel's has the idle one


def print_cost(build, runs, plain):
    """Medians of the rounds. A difference counts when it's in every round outside of what two runs of the same build differ by."""
    has_base = "current" in runs
    other = runs["current" if has_base else "again"]
    print(f"  {build}, per operation" + (", before -> after" if has_base else ""))
    print(f"  {'mv':>2} {'thr':>3} {'phase':<15}{'driver ns':>10}{'ns':>10}" + (f"{'after':>10}{'change':>9}" if has_base else "") + f"{'noise':>17}{'allocs':>9}{'bytes':>9}{'locks':>8}{'waits':>8}{'ns waited':>10}")
    for key in runs["base"][0][0]:
        base, again = ([results[key][0] for results, _ in runs[name]] for name in ("base", "again"))
        noise = [second / first - 1 for first, second in zip(base, again)]
        driver = [results["0", *key[1:]][0] for results, _ in plain]
        line = f"  {key[0]:>2} {key[1]:>3} {key[2]:<15}{statistics.median(driver):10.1f}{statistics.median(base):10.1f}"
        if has_base:
            changes = [results[key][0] / first - 1 for (results, _), first in zip(other, base)]
            is_clear = min(changes) > max(noise) or max(changes) < min(noise)
            line += f"{statistics.median(results[key][0] for results, _ in other):10.1f}{statistics.median(changes):+8.1%}{'*' if is_clear else ' '}"
        line += f"{min(noise):+8.1%}..{max(noise):+7.1%}"
        counts = [statistics.median(results[key][i] for results, _ in other) for i in range(1, 6)]
        print(line + "{:9.2f}{:9.0f}{:8.2f}{:8.3f}{:10.1f}".format(*counts))
    for name in runs["base"][0][1]:
        before, after = (statistics.median(values[name] for _, values in runs[which]) for which in ("base", "current" if has_base else "again"))
        print(f"  {name}: {before:.1f}" + (f" -> {after:.1f}" if has_base else "") + f", without Luma {statistics.median(values[name] for _, values in plain):.1f}")


def measure(name):
    folders = {"none": prepare(f"{name}-none", None)} | {build: prepare(f"{name}-{build}", get_library(build)) for build in BUILDS}
    if BASE:
        folders |= {f"base{build}": prepare(f"{name}-base{build}", get_library(build, True)) for build in BUILDS}
    # The app's calls, then with Luma's. The debug layer is another device: it has folders of its own.
    start(name, prepare(f"{name}-none-validate", None), "validate")
    start(name, prepare(f"{name}-{BUILDS[0]}-validate", get_library(BUILDS[0])), "validate")
    # "again" is the base's second start in each round
    turns = [("none", "none", folders["none"])]
    for build in BUILDS:
        base = folders.get(f"base{build}", folders[build])
        turns += [(build, "base", base), (build, "again", base)]
        if BASE:
            turns.append((build, "current", folders[build]))
    for folder in folders.values():  # The first start of a build compiles its shaders
        start(name, folder)
    load = get_load()
    print(f"{name}: the PC uses {load:.0%} of its CPU" + ("" if load < 0.1 else ": THE TIMES AREN'T RELIABLE, only the allocations, bytes and locks are"))
    done = {}
    for _ in range(ROUNDS):
        for build, turn, folder in random.sample(turns, len(turns)):
            done.setdefault(build, {}).setdefault(turn, []).append(start(name, folder))
    for build in BUILDS:
        print_cost(build, done[build], done["none"]["none"])
    path = os.path.join(OUT, f"{name}.json")
    with open(path, "w") as file:
        json.dump({"load": load, "runs": {build: {turn: [{"results": {" ".join(key): value for key, value in results.items()}, "values": values} for results, values in rounds]
                                                  for turn, rounds in names.items()} for build, names in done.items()}}, file, indent=1)
    print(f"  all of the rounds: {path}", flush=True)


sys.stdout.reconfigure(errors="replace")
runs = sys.argv[1:] or RUNS
if unknown := set(runs) - set(RUNS):
    sys.exit(f"{unknown} aren't among {RUNS}")
for library in (get_library(build, base) for build in BUILDS for base in ((False, True) if BASE else (False,))):
    if not os.path.exists(library):
        sys.exit(f"{library} isn't there: build Tools\\D3DCostTest")
build_programs([APP], {"x64": OUT}, {"x64": ("x64", ())})
for run in runs:
    measure(run)
